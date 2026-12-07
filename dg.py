#!/usr/bin/env python3
"""dg – Build- und Entwicklungswerkzeug der Daybun-Engine (dgcore).

  python dg.py setup            Compiler + Abhängigkeiten laden (gepinnt, mit Prüfsumme)
  python dg.py dev [spiel] [--sd] Desktop-Build in HD (doppelte Auflösung) + Start (Standard: stella); --sd = 320×240
  python dg.py build [ziel]     desktop (320×240, Tests) | desktop-hd (PC, doppelte Auflösung) | miyoo | rg35xx | all
  python dg.py package miyoo    Onion-App bauen: dist/miyoo/App/Daybun
  python dg.py package rg35xx   muOS-App bauen:  dist/rg35xx/Daybun (Beta)
  python dg.py package rocknix  ROCKNIX-Port bauen: dist/rocknix/Daybun + Daybun.sh (RG35XX Pro, GPU-Gelände)
  python dg.py deploy rocknix [HOST]  per SSH (USB-Netz 169.254.170.2 oder WLAN-IP) nach /storage/roms/ports
  python dg.py native           Linux-Build mit System-SDL2 (cc + sdl2-config) -> build/native/dgrun
  python dg.py check            Miyoo/RG35XX-Binaries prüfen (Architektur, glibc-Versionen, Bibliotheken) + alle Levels prüfen
  python dg.py check levels [spiel …]   nur Levels prüfen (Schema, Erreichbarkeit, Schlüssel vor Tür, Sprungweiten)
  python dg.py check modules [spiel …]  nur Lua-Module prüfen (dg.include/require -> Datei da, dg.lib -> Bibliothek/Version)
  python dg.py embed            eingebettete Lua-Bibliotheken neu erzeugen (src/dg_feel.lua, lib/*.lua -> src/*_lua.h)
  python dg.py pack <spiel>|all Animationen, Levels, Themes -> art/*.anim.lua, *.level.lua, _theme.lua  [--check] [--inferred]
                                [--theme <id> | --all-themes]  (Standard: Themes aus game.json "theme" + "themes")
  python dg.py deploy miyoo HOST [--sd LAUFWERK]   per SCP (Onion-SSH) oder direkt auf die SD-Karte kopieren

Compiler: Zig (zig cc) aus tools/ – kein Docker, keine separaten Toolchains.
"""
import glob
import hashlib
import os
import re
import shutil
import struct
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent
TOOLS = ROOT / "tools"
SDL_DIR = ROOT / "third_party" / "SDL2-2.32.10" / "x86_64-w64-mingw32"
LUA_SRC = ROOT / "third_party" / "lua-5.4.9" / "src"
BUILD = ROOT / "build"
DIST = ROOT / "dist"

# Ziele: Zig-Target, CPU, Ausgabe, Linker-Argumente
TARGETS = {
    "desktop": dict(triple="x86_64-windows-gnu", cpu=None, exe="dgrun.exe"),
    # PC in doppelter Auflösung (HD-Modus, docs/engine/HD-MODUS.md): Module rendern 640×480, Spiele zeichnen in 320×240
    "desktop-hd": dict(triple="x86_64-windows-gnu", cpu=None, exe="dgrun.exe", hd=2),
    # glibc 2.27 = das, was Onions SDL2 (steward-fu, mmiyoo) selbst verlangt
    "miyoo": dict(triple="arm-linux-gnueabihf.2.27", cpu="cortex_a7", exe="dgrun", sysroot="miyoo"),
    # glibc 2.28 als konservative Untergrenze für muOS (aarch64); SDL2 kommt vom System
    "rg35xx": dict(triple="aarch64-linux-gnu.2.28", cpu="cortex_a53", exe="dgrun", sysroot="rg35xx"),
    # dasselbe in doppelter Auflösung: so laufen alle Spiele auf dem Anbernic (640×480 nativ, package rg35xx/rocknix)
    "rg35xx-hd": dict(triple="aarch64-linux-gnu.2.28", cpu="cortex_a53", exe="dgrun", sysroot="rg35xx", hd=2),
}

CFLAGS = [
    "-std=c11", "-O2", "-Wall", "-Wno-unused-function",
    # Determinismus: keine FMA-Kontraktion, kein fast-math (siehe ARCHITEKTUR.md §2.5)
    "-ffp-contract=off", "-fno-fast-math",
    "-DLUA_COMPAT_5_3=0",
]


# Zig für den Host (Windows oder Linux x86_64/aarch64), gepinnt mit SHA-256 aus ziglang.org/download/index.json
_ZIG = {
    ("nt", "amd64"): ("x86_64-windows", ".zip", "zig.exe", "68659eb5f1e4eb1437a722f1dd889c5a322c9954607f5edcf337bc3684a75a7e"),
    ("posix", "x86_64"): ("x86_64-linux", ".tar.xz", "zig", "70e49664a74374b48b51e6f3fdfbf437f6395d42509050588bd49abe52ba3d00"),
    ("posix", "aarch64"): ("aarch64-linux", ".tar.xz", "zig", "ea4b09bfb22ec6f6c6ceac57ab63efb6b46e17ab08d21f69f3a48b38e1534f17"),
}
import platform as _platform
_zk = (os.name, _platform.machine().lower())
if _zk not in _ZIG:
    _zk = ("nt", "amd64") if os.name == "nt" else ("posix", "x86_64")
_zt, _zext, _zexe, _zsha = _ZIG[_zk]
ZIG_DEP = dict(name=f"Zig 0.16.0 {_zt} (Compiler/Cross-Compiler)", dest=TOOLS, check=TOOLS / f"zig-{_zt}-0.16.0" / _zexe,
               url=f"https://ziglang.org/download/0.16.0/zig-{_zt}-0.16.0{_zext}", sha=_zsha)

# Alle externen Abhängigkeiten, fest gepinnt (URL + SHA-256). `python dg.py setup` lädt sie.
DEPS = [
    ZIG_DEP,
    dict(name="Lua 5.4.9", dest=ROOT / "third_party", check=LUA_SRC / "lua.h",
         url="https://www.lua.org/ftp/lua-5.4.9.tar.gz",
         sha="2335b6c582a52654f94612bf10d2f4672805d05329aa6568b1d8cd9e5c6fb8e6"),
    dict(name="SDL 2.32.10 (Header + Windows-DLL)", dest=ROOT / "third_party", check=SDL_DIR / "bin" / "SDL2.dll",
         url="https://github.com/libsdl-org/SDL/releases/download/release-2.32.10/SDL2-devel-2.32.10-mingw.zip",
         sha="f15cff5fca62ec9381a016ef1d42a95c638cd72d2f226ba5781c76fe43dbd1ac"),
    dict(name="stb_image.h", dest=ROOT / "third_party" / "stb", check=ROOT / "third_party" / "stb" / "stb_image.h", raw=True,
         url="https://raw.githubusercontent.com/nothings/stb/2c980bb59875b0d32144a71867fbdebb2f77cd20/stb_image.h",
         sha="594c2fe35d49488b4382dbfaec8f98366defca819d916ac95becf3e75f4200b3"),
    dict(name="Onion-SDL2 für den Miyoo (steward-fu, mmiyoo)", dest=ROOT / "sysroot" / "miyoo" / "lib", raw=True,
         check=ROOT / "sysroot" / "miyoo" / "lib" / "libSDL2-2.0.so.0",
         url="https://raw.githubusercontent.com/OnionUI/Onion/2bed8027e10e2df700982438e3cda737ba289f89/"
             "static/build/.tmp_update/lib/parasyte/libSDL2-2.0.so.0",
         sha="efa6358cadee87f24388c1732ca2e79a07aa362dc13f7e4655cb80c722731d1c"),
]


def setup():
    import hashlib
    import tarfile
    import urllib.request
    import zipfile
    for d in DEPS:
        if d["check"].exists():
            print(f"ok  {d['name']}"); continue
        print(f"lade {d['name']} ...")
        data = urllib.request.urlopen(d["url"]).read()
        got = hashlib.sha256(data).hexdigest()
        if got != d["sha"]:
            sys.exit(f"Prüfsumme falsch für {d['url']}\n  erwartet {d['sha']}\n  erhalten {got}")
        d["dest"].mkdir(parents=True, exist_ok=True)
        fname = d["url"].rsplit("/", 1)[1]
        if d.get("raw"):
            (d["dest"] / fname).write_bytes(data)
        elif fname.endswith(".zip"):
            import io
            zipfile.ZipFile(io.BytesIO(data)).extractall(d["dest"])
        else:
            import io
            tarfile.open(fileobj=io.BytesIO(data)).extractall(d["dest"])
        print(f"ok  {d['name']}")


def zig() -> str:
    exe = "zig.exe" if os.name == "nt" else "zig"
    cands = sorted(glob.glob(str(TOOLS / "zig*" / exe)))
    if not cands:
        sys.exit("Zig nicht gefunden in tools/: python dg.py setup")
    return cands[0]


def lua_sources():
    skip = {"lua.c", "luac.c", "onelua.c"}
    return [str(p) for p in sorted(LUA_SRC.glob("*.c")) if p.name not in skip]


def engine_sources():
    return [str(p) for p in sorted((ROOT / "src").glob("*.c"))]


def elf_exports(path: Path) -> list:
    """Exportierte SDL-Funktionen einer ELF-Bibliothek (.dynsym) – ohne readelf."""
    b = path.read_bytes()
    is64 = b[4] == 2
    e = "<" if b[5] == 1 else ">"
    if is64:
        (shoff,) = struct.unpack_from(e + "Q", b, 0x28)
        shentsize, shnum = struct.unpack_from(e + "HH", b, 0x3A)
    else:
        (shoff,) = struct.unpack_from(e + "I", b, 0x20)
        shentsize, shnum = struct.unpack_from(e + "HH", b, 0x2E)
    secs = []
    for i in range(shnum):
        fmt = e + ("IIQQQQIIQQ" if is64 else "IIIIIIIIII")
        _, typ, _, _, off, size, link, _, _, entsize = struct.unpack_from(fmt, b, shoff + i * shentsize)
        secs.append((typ, off, size, link, entsize))
    names = set()
    for typ, off, size, link, entsize in secs:
        if typ != 11:  # SHT_DYNSYM
            continue
        stroff = secs[link][1]
        for k in range(size // entsize):
            o = off + k * entsize
            if is64:
                name, info, _, shndx = struct.unpack_from(e + "IBBH", b, o)
            else:
                name, _, _, info, _, shndx = struct.unpack_from(e + "IIIBBH", b, o)
            if shndx == 0 or (info & 0xF) != 2:  # nur definierte Funktionen (STT_FUNC)
                continue
            n = b[stroff + name: b.index(b"\0", stroff + name)].decode()
            if n.startswith("SDL_"):
                names.add(n)
    return sorted(names)


def ensure_sysroot(target: str, tinfo: dict) -> Path:
    """Linux-Ziele brauchen libSDL2-2.0.so.0 zum Linken.

    Miyoo: echte Onion-SDL2 (prüft, dass wir nur Funktionen aus SDL 2.0.18 nutzen).
    RG35XX: Stub-Bibliothek mit der Exportliste der Miyoo-SDL2 (API-Referenz);
            zur Laufzeit liefert muOS die echte SDL2. Was auf dem Miyoo linkt, linkt auch hier.
    """
    sysroot = ROOT / "sysroot" / tinfo["sysroot"] / "lib"
    sysroot.mkdir(parents=True, exist_ok=True)
    so = sysroot / "libSDL2-2.0.so.0"
    if target.startswith("rg35xx"):
        stub_c = BUILD / "rg35xx" / "sdl_stub.c"
        stub_c.parent.mkdir(parents=True, exist_ok=True)
        ref = ROOT / "sysroot" / "miyoo" / "lib" / "libSDL2-2.0.so.0"
        stub_c.write_text("".join(f"void {n}(void) {{}}\n" for n in elf_exports(ref)))
        run([zig(), "cc", "-target", tinfo["triple"], "-shared", "-fPIC", "-Wl,-soname,libSDL2-2.0.so.0",
             "-o", str(so), str(stub_c)])
    if not so.exists():
        sys.exit(f"{so} fehlt (Miyoo: aus Onion .tmp_update/lib/parasyte übernehmen)")
    shutil.copyfile(so, sysroot / "libSDL2.so")  # Linker-Name (-lSDL2), immer aktuell halten
    return sysroot


def run(cmd, **kw):
    print("  $", " ".join(os.path.relpath(c, ROOT) if os.path.isabs(c) and c.startswith(str(ROOT)) else c for c in cmd))
    if os.name == "nt":
        kw.setdefault("creationflags", subprocess.CREATE_NO_WINDOW)
        env = os.environ.copy()
        env.setdefault("ZIG_GLOBAL_CACHE_DIR", str(TOOLS / ".zig-cache"))
        kw.setdefault("env", env)
    subprocess.run(cmd, check=True, **kw)


# Eingebettete Lua-Bibliotheken: src/<name>.lua -> src/<name>_lua.h (ein C-String). Läuft vor jedem Build und
# schreibt nur bei Änderungen; der Header bleibt eingecheckt (web/build.py und fremde Toolchains brauchen kein Python-Vorspiel).
# dg_anim.lua hat seinen eigenen Test mit Einbettung: python tests/anim/run.py --embed
EMBED = {"dg_feel.lua": ("dg_feel_lua.h", "dg_feel_lua")}


def c_string_lines(text: str) -> str:
    out = []
    for line in text.replace("\r\n", "\n").split("\n")[:-1] if text.endswith("\n") else text.split("\n"):
        s = ""
        for b in (line + "\n").encode("utf-8"):
            c = chr(b)
            if c == "\\": s += "\\\\"
            elif c == '"': s += '\\"'
            elif c == "?": s += "\\?"            # keine Trigraphen
            elif c == "\n": s += "\\n"
            elif 32 <= b < 127: s += c
            else: s += "\\%03o" % b               # UTF-8 (Umlaute) oktal, eindeutig begrenzt
        out.append('    "%s"' % s)
    return "\n".join(out)


# Gemeinsame Engine-Bibliotheken: lib/<name>.lua -> src/dg_lib_lua.h (Tabelle dg_libs, für dg.lib("<name>")).
# Jede Datei nennt ihre Version in einer Kopfzeile "-- @version N" (Versionen nur additiv, docs/ARCHITEKTUR.md §3.4).
LIB_DIR = ROOT / "lib"
LIB_NAME_RE = re.compile(r"^[a-z][a-z0-9_]{0,31}$")
LIB_VERSION_RE = re.compile(r"^--\s*@version\s+(\d+)\s*$", re.M)


def lib_sources() -> list:
    """[(name, version, text)] aller lib/*.lua, sortiert; bricht bei ungültigem Namen oder fehlender Version ab."""
    out = []
    for p in sorted(LIB_DIR.glob("*.lua")):
        text = p.read_text(encoding="utf-8")
        if not LIB_NAME_RE.match(p.stem):
            sys.exit(f"lib/{p.name}: Name muss [a-z][a-z0-9_]* sein")
        m = LIB_VERSION_RE.search("\n".join(text.splitlines()[:12]))
        if not m:
            sys.exit(f"lib/{p.name}: Kopfzeile '-- @version N' fehlt (in den ersten 12 Zeilen)")
        out.append((p.stem, int(m.group(1)), text))
    return out


def embed_libs(verbose=False) -> None:
    dst = ROOT / "src" / "dg_lib_lua.h"
    parts = ["// Automatisch erzeugt aus engine/lib/*.lua (python dg.py embed) – nicht von Hand ändern.\n#pragma once\n"
             "#include <stddef.h>\n\n"
             "typedef struct { const char *name; int version; const char *src; size_t len; } dg_lib_src;\n"]
    rows = []
    for name, ver, text in lib_sources():
        parts.append(f"\nstatic const char dg_lib_{name}[] =\n" + c_string_lines(text) + ";\n")
        rows.append(f'    {{"{name}", {ver}, dg_lib_{name}, sizeof dg_lib_{name} - 1}},\n')
    parts.append("\nstatic const dg_lib_src dg_libs[] = {\n" + "".join(rows) + "    {NULL, 0, NULL, 0},\n};\n")
    text = "".join(parts)
    if not dst.exists() or dst.read_text(encoding="utf-8") != text:
        dst.write_text(text, encoding="utf-8", newline="\n")
        print(f"   eingebettet: lib/*.lua -> src/dg_lib_lua.h ({len(rows)} Bibliothek(en))")
    elif verbose:
        print("   aktuell: src/dg_lib_lua.h")


def embed_lua(verbose=False) -> None:
    embed_libs(verbose)
    for name, (header, var) in EMBED.items():
        src, dst = ROOT / "src" / name, ROOT / "src" / header
        text = (f"// Automatisch erzeugt aus {name} (python dg.py embed) – nicht von Hand ändern.\n#pragma once\n\n"
                f"static const char {var}[] =\n" + c_string_lines(src.read_text(encoding="utf-8")) + ";\n")
        if not dst.exists() or dst.read_text(encoding="utf-8") != text:
            dst.write_text(text, encoding="utf-8", newline="\n")
            print(f"   eingebettet: src/{name} -> src/{header}")
        elif verbose:
            print(f"   aktuell: src/{header}")


def build_native() -> Path:
    """Linux-Desktop/Headless mit System-Compiler und System-SDL2 (Tests, CI, KI-Agenten).
    Voraussetzung: libsdl2-dev; Lua und stb aus `dg.py setup`."""
    out_dir = BUILD / "native"
    out_dir.mkdir(parents=True, exist_ok=True)
    out = out_dir / "dgrun"
    embed_lua()
    sdl_cflags = subprocess.run(["sdl2-config", "--cflags"], capture_output=True, text=True, check=True).stdout.split()
    sdl_libs = subprocess.run(["sdl2-config", "--libs"], capture_output=True, text=True, check=True).stdout.split()
    cc = os.environ.get("CC", "cc")
    cmd = [cc] + CFLAGS + ["-DLUA_USE_LINUX", "-D_GNU_SOURCE", f"-I{LUA_SRC}"] + sdl_cflags
    cmd += engine_sources() + lua_sources() + sdl_libs + ["-lm", "-ldl", "-lpthread", "-o", str(out)]
    print("== Build native (Linux)")
    run(cmd)
    print(f"   -> {out.relative_to(ROOT)} ({out.stat().st_size // 1024} KB)")
    return out


def build(target: str) -> Path:
    t = TARGETS[target]
    # DG_BUILD_DIR: eigener Ausgabeordner (parallele Agenten/Builds überschreiben sich nicht die laufende dgrun.exe)
    out_dir = Path(os.environ["DG_BUILD_DIR"]) / target if os.environ.get("DG_BUILD_DIR") else BUILD / target
    out_dir.mkdir(parents=True, exist_ok=True)
    out = out_dir / t["exe"]
    embed_lua()
    cmd = [zig(), "cc", "-target", t["triple"]]
    if t["cpu"]:
        cmd += [f"-mcpu={t['cpu']}"]
    cmd += CFLAGS + [f"-I{SDL_DIR / 'include'}", f"-I{LUA_SRC}"]
    if t.get("hd"):
        cmd += [f"-DDG_HD={t['hd']}"]
    if target.startswith("desktop"):
        cmd += engine_sources() + lua_sources()
        cmd += [str(SDL_DIR / "lib" / "libSDL2.dll.a"), "-o", str(out)]  # dynamisch gegen SDL2.dll
    else:
        sysroot = ensure_sysroot(target, t)
        cmd += ["-DLUA_USE_LINUX", "-D_GNU_SOURCE"]
        cmd += engine_sources() + lua_sources()
        cmd += [f"-L{sysroot}", "-lSDL2", "-lm", "-ldl",
                "-Wl,--allow-shlib-undefined",       # Abhängigkeiten der Geräte-SDL2 (libmi_*) gibt es erst auf dem Gerät
                "-Wl,-rpath,$ORIGIN/lib", "-s",       # ohne Debug-Symbole (kleiner fürs Gerät)
                "-o", str(out)]
    print(f"== Build {target} ({t['triple']})")
    run(cmd)
    if target.startswith("desktop"):
        shutil.copyfile(SDL_DIR / "bin" / "SDL2.dll", out_dir / "SDL2.dll")
    print(f"   -> {out.relative_to(ROOT)} ({out.stat().st_size // 1024} KB)")
    return out


# --- Prüfung der Linux-Binaries (ohne readelf) ------------------------------------
def elf_info(path: Path) -> dict:
    b = path.read_bytes()
    assert b[:4] == b"\x7fELF", "keine ELF-Datei"
    is64 = b[4] == 2
    machine = struct.unpack_from("<H", b, 18)[0]
    interp = re.search(rb"/lib[^\x00]*ld-linux[^\x00]*", b)
    glibc = sorted(set(re.findall(rb"GLIBC_2\.\d+(?:\.\d+)?", b)), key=lambda v: [int(x) for x in v[6:].split(b".")])
    needed = sorted(set(m.decode() for m in re.findall(rb"lib[A-Za-z0-9_\-+.]*\.so(?:\.\d+)*", b)))
    arch = {40: "ARM (32 Bit)", 183: "AArch64 (64 Bit)", 62: "x86-64"}.get(machine, str(machine))
    return dict(bits=64 if is64 else 32, arch=arch, interp=interp.group().decode() if interp else "-",
                glibc_max=glibc[-1].decode() if glibc else "-", needed=needed)


def check():
    ok = True
    for target, limit in (("miyoo", (2, 27)), ("rg35xx", (2, 28))):
        p = BUILD / target / "dgrun"
        if not p.exists():
            print(f"{target}: nicht gebaut"); continue
        i = elf_info(p)
        v = tuple(int(x) for x in i["glibc_max"][6:].split(".")) if i["glibc_max"] != "-" else (0, 0)
        good = v <= limit
        ok &= good
        print(f"{target}: {i['arch']}, Loader {i['interp']}, höchste glibc {i['glibc_max']} "
              f"({'OK' if good else 'ZU NEU'} , Limit {limit[0]}.{limit[1]}), benötigt: {', '.join(i['needed'])}")
    return ok


MOD_SEG_RE = re.compile(r"^[A-Za-z0-9_-]+$")
WIN_DEVICES = re.compile(r"^(con|prn|aux|nul|com[0-9]|lpt[0-9])$", re.I)
MOD_CALL_RE = re.compile(r"""(?<![\w.:])(dg\.include|require|dg\.lib)\s*\(?\s*(["'])([^"'\n]*)\2(?:\s*,\s*(\d+))?""")


def module_key(name: str):
    """Wie module_key in src/dg_lua.c: "src.gegner" / "src/gegner.lua" -> "src/gegner", None = ungültig."""
    if not name or "\0" in name:
        return None
    if len(name) > 4 and name.endswith(".lua"):
        name = name[:-4]
    if len(name) >= 64:
        return None
    segs = re.split(r"[./]", name)
    if len(segs) > 4 or any(not MOD_SEG_RE.match(s) or WIN_DEVICES.match(s) for s in segs):
        return None
    return "/".join(segs)


def check_modules(games: list) -> int:
    """Lua-Module prüfen: jedes dg.include/require mit festem Namen zeigt auf eine vorhandene Datei im eigenen
    Spielordner, jedes dg.lib auf eine Engine-Bibliothek in passender Version; src/dg_lib_lua.h ist aktuell. -> Fehler."""
    libs = {name: ver for name, ver, _ in lib_sources()}
    bad = 0
    games = games or [p.name for p in sorted((ROOT / "games").iterdir()) if (p / "main.lua").is_file()]
    n_files = n_inc = 0
    for g in games:
        d = ROOT / "games" / g
        for f in sorted(d.rglob("*.lua")):
            rel = f.relative_to(d).as_posix()
            if rel.startswith(("art/", "lang/")):   # erzeugte Datendateien
                continue
            n_files += 1
            text = f.read_text(encoding="utf-8", errors="replace")
            for m in MOD_CALL_RE.finditer(text):
                line = text.count("\n", 0, m.start()) + 1
                fn, name, need = m.group(1), m.group(3), m.group(4)
                if text[text.rfind("\n", 0, m.start()) + 1:m.start()].lstrip().startswith("--"):
                    continue   # Kommentarzeile
                n_inc += 1
                where = f"games/{g}/{rel}:{line}"
                if fn == "dg.lib":
                    if name not in libs:
                        print(f"FEHLER {where}: dg.lib(\"{name}\") – keine Engine-Bibliothek (vorhanden: {', '.join(libs) or '-'})"); bad += 1
                    elif need and int(need) > libs[name]:
                        print(f"FEHLER {where}: dg.lib(\"{name}\", {need}) – Engine hat Version {libs[name]}"); bad += 1
                    continue
                key = module_key(name)
                if key is None or key == "main":
                    print(f"FEHLER {where}: {fn}(\"{name}\") – ungültiger Modulname"); bad += 1
                elif not (d / f"{key}.lua").is_file():
                    print(f"FEHLER {where}: {fn}(\"{name}\") – {key}.lua fehlt im Spielordner"); bad += 1
    hdr = ROOT / "src" / "dg_lib_lua.h"
    before = hdr.read_text(encoding="utf-8") if hdr.exists() else ""
    embed_libs()
    if hdr.read_text(encoding="utf-8") != before:
        print("Hinweis: src/dg_lib_lua.h war veraltet und wurde neu erzeugt – neu bauen (python dg.py build all)"); bad += 1
    print(f"Module: {len(games)} Spiel(e), {n_files} Lua-Dateien, {n_inc} Einbindungen, "
          f"{'alles ok' if not bad else str(bad) + ' Fehler'}")
    return bad


def check_levels(games: list) -> int:
    """Levels prüfen (tools/levels/levels.py): Schema, Kachelwerte, Entity-Typen, Erreichbarkeit. -> Anzahl Fehler."""
    sys.path.insert(0, str(ROOT / "tools" / "levels"))
    import levels
    for stream in (sys.stdout, sys.stderr):
        try:
            stream.reconfigure(encoding="utf-8")
        except Exception:  # noqa: BLE001
            pass
    games = games or [p.name for p in sorted((ROOT / "games").iterdir()) if any((p / "levels").glob("*.level.json"))]
    bad = sum(levels.check_game(g) for g in games)
    print(f"Levels: {len(games)} Spiel(e), {'alles ok' if not bad else str(bad) + ' fehlerhafte Level'}")
    return bad


# --- Pakete --------------------------------------------------------------------------
def write_text(path: Path, text: str, exe=False):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(text.replace("\r\n", "\n").encode("utf-8"))  # Shell-Skripte brauchen LF


DEFAULT_GAME = "stella"   # für "dg.py dev" ohne Spielnamen
SHELL = "daybun"          # Systemoberfläche: startet die Spiele
APP = "Daybun"            # Name unter Apps


def copy_game_and_devices(dst: Path, hd: bool = True):
    if (dst / "games").exists():
        shutil.rmtree(dst / "games")
    # Spielstände (save.txt, resume.txt, blk_*.bin) und Test-Szenen (enginetest, posttest, skytest*) gehören nicht aufs Gerät
    shutil.copytree(ROOT / "games", dst / "games",
                    ignore=shutil.ignore_patterns("save.txt", "resume.txt", "resume.txt.tmp", "blk_*.bin", "enginetest", "posttest", "skytest*", "zz_*"))
    # Paket schlank (tools/pkgslim.py): Miyoo (hd=False) ohne @2x-Bilder; HD-Geräte mit Platzhaltern statt 1×-Bildern,
    # die ein @2x-Geschwister haben; PNGs neu komprimiert. DG_NO_SLIM=1 kopiert alles unverändert.
    import importlib.util
    spec = importlib.util.spec_from_file_location("pkgslim", ROOT / "tools" / "pkgslim.py")
    pkgslim = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(pkgslim)
    before, after = pkgslim.slim_tree(dst / "games", hd)
    if before:
        print(f"   Spiele: {before / 1e6:.1f} MB -> {after / 1e6:.1f} MB (pkgslim, {'HD' if hd else 'SD'})")
    (dst / "device").mkdir(parents=True, exist_ok=True)
    for ini in (ROOT / "device").glob("*.ini"):
        shutil.copyfile(ini, dst / "device" / ini.name)


def make_icon(dst: Path):
    try:
        from PIL import Image
        im = Image.open(ROOT / "games" / "daybun" / "art" / "logo_head.png").convert("RGBA")
        im = im.crop(im.getbbox())
        s = max(1, 60 // max(im.size))
        im = im.resize((im.width * s, im.height * s), Image.NEAREST)
        canvas = Image.new("RGBA", (64, 64), (0, 0, 0, 0))
        canvas.alpha_composite(im, ((64 - im.width) // 2, (64 - im.height) // 2))
        canvas.save(dst)
    except Exception as e:  # Icon ist optional
        print("   (Icon übersprungen:", e, ")")


def launch_loop(device_ini: str, device_name: str, cloud_dir: str) -> str:
    """Shell-Schleife: Daybun-Oberfläche -> gewähltes Spiel -> zurück zur Oberfläche.
    MENU in der Oberfläche beendet die App (kein /tmp/dg_next).
    Daneben läuft der Cloud-Sync (dgsync.sh): Connect-Key koppeln, Projekte des Kontos nach $CLOUD/games holen.
    /tmp/dg_next: Zeile 1 Spiel-ID, Zeile 2 "cloud" | "local", Zeile 3 optional "level=<name>" (siehe dg.launch)."""
    return f"""NEXT=/tmp/dg_next
CLOUD="{cloud_dir}"
rm -f "$NEXT"
[ -f log.txt ] && mv -f log.txt log.prev.txt  # letzter Lauf bleibt zur Fehlersuche erhalten
[ -f sync.log ] && mv -f sync.log sync.prev.log
mkdir -p "$CLOUD"
DAYBUN_DEVICE="{device_name}" sh ./dgsync.sh "$CLOUD" "$PWD" >> sync.log 2>&1 &
SYNC=$!
while true; do
  ${{DGRUN:-./dgrun}} games/{SHELL} --device {device_ini} --system --next "$NEXT" --cloud "$CLOUD" >> log.txt 2>&1
  [ -f "$NEXT" ] || break
  GAME=$(sed -n 1p "$NEXT"); WHERE=$(sed -n 2p "$NEXT"); LEVEL=$(sed -n 3p "$NEXT"); rm -f "$NEXT"
  case "$GAME" in ''|*[!A-Za-z0-9_]*) continue ;; esac
  sh ./dgplay.sh "$CLOUD" "$GAME" "$WHERE" "$LEVEL" "{device_ini}" >> log.txt 2>&1
done
touch "$CLOUD/stop"; kill $SYNC 2>/dev/null
"""


def copy_sync(app: Path):
    """Cloud-Sync: Skript + CA-Bündel (Onion bringt curl mit OpenSSL, aber keine Wurzelzertifikate mit)."""
    for n in ("dgsync.sh", "dgplay.sh", "dgupdate.sh", "cacert.pem"):
        shutil.copyfile(ROOT / "platform" / "sync" / n, app / n)


def app_release_id(app: Path) -> str:
    """Stable identity of the complete Onion app before release.txt is written."""
    digest = hashlib.sha256()
    for path in sorted(p for p in app.rglob("*") if p.is_file() and p.name != "release.txt"):
        digest.update(path.relative_to(app).as_posix().encode("utf-8") + b"\0")
        with path.open("rb") as src:
            for chunk in iter(lambda: src.read(1024 * 1024), b""):
                digest.update(chunk)
    return digest.hexdigest()[:16]


def package(target: str):
    # Anbernic (H700, GPU) zeigt alle Spiele nativ in 640×480 (HD-Build); nur der Miyoo bleibt bei 320×240
    exe = build("rg35xx-hd" if target == "rg35xx" else target)
    if target == "miyoo":
        app = DIST / "miyoo" / "App" / APP
        if app.exists():
            shutil.rmtree(app)
        app.mkdir(parents=True)
        shutil.copyfile(exe, app / "dgrun")
        (app / "lib").mkdir()
        shutil.copyfile(ROOT / "sysroot" / "miyoo" / "lib" / "libSDL2-2.0.so.0", app / "lib" / "libSDL2-2.0.so.0")
        copy_game_and_devices(app, hd=False)   # Miyoo: 320×240, lädt nie @2x-Bilder
        copy_sync(app)
        make_icon(app / "icon.png")
        write_text(app / "config.json", '{\n  "label": "%s",\n  "icon": "/mnt/SDCARD/App/%s/icon.png",\n'
                   '  "launch": "launch.sh",\n  "description": "Daybun - jeden Tag ein neues Spiel"\n}\n' % (APP, APP))
        write_text(app / "launch.sh", """#!/bin/sh
# Daybun unter Onion. Log: /mnt/SDCARD/App/%s/log.txt
cd "$(dirname "$0")"
export LD_LIBRARY_PATH="$PWD/lib:/lib:/config/lib:/mnt/SDCARD/miyoo/lib:/mnt/SDCARD/.tmp_update/lib:/mnt/SDCARD/.tmp_update/lib/parasyte"
# Bei jedem Start nach einem neuen, geprüften Paket auf daybun.com schauen.
mkdir -p /mnt/SDCARD/Daybun/updates
sh ./dgupdate.sh >> /mnt/SDCARD/Daybun/updates/update.log 2>&1
if [ "$?" -eq 10 ]; then exec sh /mnt/SDCARD/App/Daybun/launch.sh; fi
# Volle CPU-Leistung (wie der PICO-8-Wrapper), danach zurück
echo performance > /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor
""" % APP + launch_loop("device/miyoo-mini-plus.ini", "Miyoo Mini Plus", "/mnt/SDCARD/Daybun/cloud") + """echo ondemand > /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor
""")
        write_text(app / "release.txt", app_release_id(app) + "\n")
        print(f"== Onion-App: {app.relative_to(ROOT)}  (Ordner '{APP}' nach SD:/App/ kopieren)")
        print(f"   release: {(app / 'release.txt').read_text().strip()}")
    elif target == "rg35xx":
        app = DIST / "rg35xx" / APP
        if app.exists():
            shutil.rmtree(app)
        app.mkdir(parents=True)
        shutil.copyfile(exe, app / "dgrun")
        copy_game_and_devices(app)
        copy_sync(app)
        make_icon(app / "icon.png")
        write_text(app / "mux_launch.sh", """#!/bin/sh
# HELP: Daybun (Beta)
# ICON: daybun
# GRID: Daybun
# Daybun unter muOS (Beta, ungetestet). SDL2 und Gamepad-Datenbank kommen vom System.
cd "$(dirname "$0")"
""" + launch_loop("device/rg35xx-pro.ini", "RG35XX Pro", "$PWD/cloud"))
        print(f"== muOS-App (Beta): {app.relative_to(ROOT)}")


ROCKNIX_PORTS = "/storage/roms/ports"


def package_rocknix() -> Path:
    """ROCKNIX-Port für den RG35XX Pro: Ordner Daybun/ (beide Binaries, Spiele, Geräteprofile) + Startskript Daybun.sh.
    EmulationStation listet ihn unter PORTS. Alle Spiele nativ in 640×480 (HD-Build, wie am PC); nur der Miyoo hat 320×240."""
    hd = build("rg35xx-hd")
    root = DIST / "rocknix"
    app = root / APP
    if app.exists():
        shutil.rmtree(app)
    app.mkdir(parents=True)
    shutil.copyfile(hd, app / "dgrun")
    copy_game_and_devices(app)
    copy_sync(app)
    make_icon(app / "icon.png")
    # Daybun.sh bleibt klein und stabil: Updates (dgupdate.sh) ersetzen nur den Ordner Daybun/, nie dieses Skript.
    write_text(root / f"{APP}.sh", f"""#!/bin/bash
# Daybun unter ROCKNIX (Ports). Startet {APP}/launch.sh; Log: {APP}/log.txt
cd "$(dirname "$(readlink -f "$0")")/{APP}" || exit 1
exec bash ./launch.sh
""")
    # Konto-Kopplung, Cloud-Spiele und Update-Downloads liegen ausserhalb des App-Ordners (/storage/daybun), damit ein
    # Update sie nicht mitnimmt; die Vorfassung liegt in roms/ports/.daybun-update/previous. Ältere Pakete hatten cloud/ im App-Ordner: einmal umziehen.
    write_text(app / "launch.sh", """#!/bin/bash
# Daybun unter ROCKNIX: Update prüfen, dann Oberfläche + Spiele. Aufruf über ../Daybun.sh (EmulationStation > PORTS).
cd "$(dirname "$(readlink -f "$0")")" || exit 1
[ -f /etc/profile ] && . /etc/profile
DATA=${DAYBUN_DATA:-/storage/daybun}
mkdir -p "$DATA/updates"
# /storage/roms ist unter ROCKNIX ein eigener Mount: mv scheitert dort, also kopieren und erst danach entfernen
if [ -d cloud ] && [ ! -e "$DATA/cloud" ]; then
  rm -rf "$DATA/cloud.part"
  cp -a cloud "$DATA/cloud.part" && mv "$DATA/cloud.part" "$DATA/cloud" && rm -rf cloud
fi
# Über Netzwerkfreigabe oder exFAT kopiert fehlt oft das Ausführrecht
[ -x dgrun ] || chmod +x dgrun 2>/dev/null
# Bei jedem Start nach einem neuen, geprüften Paket auf daybun.com schauen (ohne Netz: sofort weiter).
if ip route 2>/dev/null | grep -q '^default'; then
  DAYBUN_UPDATE_KIND=anbernic DAYBUN_APP_DIR="$PWD" DAYBUN_UPDATE_STORE="$DATA/updates" sh ./dgupdate.sh >> "$DATA/updates/update.log" 2>&1
  if [ "$?" -eq 10 ]; then exec bash "$PWD/launch.sh"; fi
fi
GOV=/sys/devices/system/cpu/cpufreq/policy0/scaling_governor
OLD=$(cat $GOV 2>/dev/null)
echo performance > $GOV 2>/dev/null
""" + launch_loop("device/rg35xx-pro-rocknix.ini", "RG35XX Pro", "$DATA/cloud") + """[ -n "$OLD" ] && echo "$OLD" > $GOV 2>/dev/null
""")
    for exe in [app / "dgrun", root / f"{APP}.sh", *app.glob("*.sh")]:
        exe.chmod(0o755)   # für Kopien mit Rechten (rsync, tar); launch.sh setzt dgrun notfalls selbst
    write_text(app / "release.txt", app_release_id(app) + "\n")
    print(f"== ROCKNIX-Port: {root.relative_to(ROOT)}  ({APP}/ und {APP}.sh nach {ROCKNIX_PORTS}/)")
    return root


def deploy(target: str, host: str | None, sd: str | None):
    if target == "rocknix":
        root = package_rocknix()
        host = host or "169.254.170.2"   # USB-Netz (ROCKNIX: USB-Modus „Netzwerk“), sonst WLAN-IP angeben
        os.environ.setdefault("MIYOO_USER", "root")
        os.environ.setdefault("MIYOO_PASS", "rocknix")
        tool = [sys.executable, str(ROOT / "tools" / "miyoo_ssh.py"), host]
        run(tool + ["push", str(root / APP), f"{ROCKNIX_PORTS}/{APP}"])
        run(tool + ["push", str(root / f"{APP}.sh"), f"{ROCKNIX_PORTS}/{APP}.sh"])
        run(tool + ["run", f"chmod +x {ROCKNIX_PORTS}/{APP}.sh {ROCKNIX_PORTS}/{APP}/dgrun {ROCKNIX_PORTS}/{APP}/*.sh"])
        print(f"== Deploy fertig. Auf dem Gerät: PORTS > {APP} (ggf. Spieleliste aktualisieren)")
        return
    assert target == "miyoo", "Deploy ist für miyoo und rocknix eingerichtet"
    package("miyoo")
    src = DIST / "miyoo" / "App" / APP
    if sd:
        dst = Path(sd) / "App" / APP
        if dst.exists():
            shutil.rmtree(dst)
        shutil.copytree(src, dst)
        print(f"== Kopiert nach {dst}")
        return
    if not host:
        sys.exit("HOST (IP des Miyoo) oder --sd LAUFWERK angeben")
    # Onion: SSH im Entwicklermodus aktivieren; Upload inkrementell über tools/miyoo_ssh.py
    run([sys.executable, str(ROOT / "tools" / "miyoo_ssh.py"), host, "push", str(src), f"/mnt/SDCARD/App/{APP}"])
    print(f"== Deploy fertig. Auf dem Miyoo: Apps > {APP}")


def main(argv):
    if len(argv) < 2 or argv[1] in ("-h", "--help", "help"):
        print(__doc__); return
    cmd = argv[1]
    if cmd == "setup":
        setup()
    elif cmd == "dev":  # am PC in doppelter Auflösung (HD-Modus); --sd = Geräte-Auflösung 320×240
        exe = build("desktop" if "--sd" in argv else "desktop-hd")
        game = argv[2] if len(argv) > 2 and not argv[2].startswith("--") else DEFAULT_GAME
        extra = [a for a in argv[2:] if a not in (game, "--sd")]
        run([str(exe), f"games/{game}", "--device", "device/desktop.ini"] + extra, cwd=ROOT)
    elif cmd == "native":
        build_native()
    elif cmd == "embed":
        embed_lua(verbose=True)
    elif cmd == "build":
        targets = list(TARGETS) if len(argv) < 3 or argv[2] == "all" else [argv[2]]
        for t in targets:
            build(t)
        if any(not t.startswith("desktop") for t in targets):
            check()
    elif cmd == "package":
        if argv[2] == "rocknix":
            package_rocknix()
        else:
            package(argv[2])
        check()
    elif cmd == "pack":  # Animations-Manifeste -> Lua-Datendateien (tools/assetdb/pack.py)
        if len(argv) < 3:
            sys.exit("python dg.py pack <spiel>|all [--check] [--inferred] [--theme <id> | --all-themes]")
        sys.path.insert(0, str(ROOT / "tools" / "assetdb"))
        import pack
        sys.exit(pack.main(["pack"] + argv[2:]))
    elif cmd == "check":
        if len(argv) > 2 and argv[2] == "levels":
            sys.exit(1 if check_levels(argv[3:]) else 0)
        if len(argv) > 2 and argv[2] == "modules":
            sys.exit(1 if check_modules(argv[3:]) else 0)
        ok = check()
        if not (ROOT / "games").is_dir():   # Engine-Repo ohne Spiele: nur die Geräte-Binaries prüfen
            sys.exit(0 if ok else 1)
        mods = check_modules([])
        sys.exit(0 if check_levels([]) == 0 and ok and mods == 0 else 1)
    elif cmd == "deploy":
        sd = argv[argv.index("--sd") + 1] if "--sd" in argv else None
        host = next((a for a in argv[3:] if not a.startswith("--") and a != sd), None)
        deploy(argv[2], host, sd)
    else:
        print(__doc__)


if __name__ == "__main__":
    main(sys.argv)

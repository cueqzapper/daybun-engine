#!/usr/bin/env python3
"""Test dgupdate.sh against a local server that drops the connection like a weak WLAN.

  python3 platform/sync/test_dgupdate.py

Checks: the package arrives over several broken transfers (HTTP Range, no restart at 0), an unfinished download
continues on the next start, a broken partial file is thrown away, and a wrong checksum never installs.
"""
import hashlib, http.server, io, os, socketserver, subprocess, sys, tarfile, tempfile, threading

HERE = os.path.dirname(os.path.abspath(__file__))
SCRIPT = os.path.join(HERE, "dgupdate.sh")
VERSION = "c87ec49dff52a473"
FILE = f"daybun-anbernic-{VERSION}.tar.gz"


def package():
    buf = io.BytesIO()
    with tarfile.open(fileobj=buf, mode="w:gz") as tar:
        def add(name, data):
            info = tarfile.TarInfo(name)
            info.size = len(data)
            tar.addfile(info, io.BytesIO(data))
        add("Daybun/dgrun", b"bin")
        add("Daybun/launch.sh", b"#!/bin/sh\n")
        add("Daybun/release.txt", VERSION.encode())
        add("Daybun/big.bin", os.urandom(600_000))  # random: gzip cannot shrink it, so the download needs several tries
    return buf.getvalue()


class Server:
    """Serves latest.txt and the package; each package request sends at most `chunk` bytes, then cuts the line."""

    def __init__(self, data, sha):
        self.data, self.sha, self.chunk, self.ranges = data, sha, None, []
        outer = self

        class H(http.server.BaseHTTPRequestHandler):
            def log_message(self, *a):
                pass

            def do_GET(self):
                if self.path.endswith("/latest.txt"):
                    body = f"version\t{VERSION}\nsha256\t{outer.sha}\nfile\t{FILE}\nend\n".encode()
                    self.send_response(200)
                    self.send_header("Content-Length", str(len(body)))
                    self.end_headers()
                    self.wfile.write(body)
                    return
                if not self.path.endswith("/" + FILE):
                    self.send_error(404)
                    return
                start = 0
                rng = self.headers.get("Range")
                if rng:
                    start = int(rng.split("=")[1].split("-")[0])
                outer.ranges.append(start)
                if start >= len(outer.data):
                    self.send_response(416)
                    self.send_header("Content-Range", f"bytes */{len(outer.data)}")
                    self.send_header("Content-Length", "0")
                    self.end_headers()
                    return
                part = outer.data[start:]
                self.send_response(206 if rng else 200)
                if rng:
                    self.send_header("Content-Range", f"bytes {start}-{len(outer.data) - 1}/{len(outer.data)}")
                self.send_header("Content-Length", str(len(part)))
                self.end_headers()
                if outer.chunk is not None:
                    self.wfile.write(part[:outer.chunk])
                    self.wfile.flush()
                    self.connection.shutdown(2)  # line drops mid transfer
                    return
                self.wfile.write(part)

        socketserver.TCPServer.allow_reuse_address = True
        self.httpd = http.server.ThreadingHTTPServer(("127.0.0.1", 0), H)
        self.port = self.httpd.server_address[1]
        threading.Thread(target=self.httpd.serve_forever, daemon=True).start()


def make_app(root, release="9a27df54b13e0b42"):
    app = os.path.join(root, "ports", "Daybun")
    os.makedirs(os.path.join(app, "games", "x"), exist_ok=True)
    open(os.path.join(app, "release.txt"), "w").write(release)
    open(os.path.join(app, "cacert.pem"), "w").write("")
    open(os.path.join(app, "games", "x", "save.txt"), "w").write("punkte 7")
    return app


def run(root, app, port, budget=60):
    env = dict(os.environ, DAYBUN_UPDATE_KIND="anbernic", DAYBUN_APP_DIR=app,
               DAYBUN_UPDATE_STORE=os.path.join(root, "updates"), DAYBUN_UPDATE_BASE=f"http://127.0.0.1:{port}",
               DAYBUN_UPDATE_BUDGET=str(budget), DAYBUN_UPDATE_PAUSE="0")
    p = subprocess.run(["sh", SCRIPT], env=env, capture_output=True, text=True, timeout=budget + 60)
    return p.returncode, p.stdout + p.stderr


def check(cond, msg):
    print(("ok   " if cond else "FAIL ") + msg)
    if not cond:
        sys.exit(1)


def main():
    data = package()
    sha = hashlib.sha256(data).hexdigest()

    # 1. Line drops every 150 kB: the package still arrives in one start, every try continues where the last ended.
    with tempfile.TemporaryDirectory() as root:
        srv = Server(data, sha)
        srv.chunk = 150_000
        app = make_app(root)
        rc, out = run(root, app, srv.port)
        check(rc == 10, f"weak line: installed (exit {rc})\n{out}")
        check(open(os.path.join(app, "release.txt")).read() == VERSION, "weak line: release.txt is new version")
        check(open(os.path.join(app, "games", "x", "save.txt")).read() == "punkte 7", "weak line: save kept")
        check(len(srv.ranges) >= 4 and srv.ranges == sorted(srv.ranges) and srv.ranges[1] > 0,
              f"weak line: resumed with Range, never from 0 again ({srv.ranges})")
        srv.httpd.shutdown()

    # 2. Budget runs out: the partial file stays, the next start continues and finishes.
    with tempfile.TemporaryDirectory() as root:
        srv = Server(data, sha)
        app = make_app(root)
        part = os.path.join(root, "updates", FILE + ".part")
        os.makedirs(os.path.dirname(part))
        open(part, "wb").write(data[:400_000])  # left over from an earlier, interrupted start
        srv.chunk = None
        rc, out = run(root, app, srv.port)
        check(rc == 10, f"next start: finished the old partial file (exit {rc})\n{out}")
        check(srv.ranges[0] == 400_000, f"next start: continued at byte 400000 ({srv.ranges})")
        srv.httpd.shutdown()

    # 3. Budget too short for the whole file: no install, partial file kept for later.
    with tempfile.TemporaryDirectory() as root:
        srv = Server(data, sha)
        srv.chunk = 50_000
        app = make_app(root)
        rc, out = run(root, app, srv.port, budget=6)
        part = os.path.join(root, "updates", FILE + ".part")
        check(rc == 0 and open(os.path.join(app, "release.txt")).read() == "9a27df54b13e0b42",
              f"short budget: old app stays (exit {rc})")
        check(os.path.exists(part) and os.path.getsize(part) > 0, "short budget: partial file kept")
        srv.httpd.shutdown()

    # 4. Broken partial file (full length, wrong bytes): thrown away, fresh download, install.
    with tempfile.TemporaryDirectory() as root:
        srv = Server(data, sha)
        app = make_app(root)
        part = os.path.join(root, "updates", FILE + ".part")
        os.makedirs(os.path.dirname(part))
        open(part, "wb").write(b"x" * len(data))
        rc, out = run(root, app, srv.port)
        check(rc == 10, f"broken partial: replaced and installed (exit {rc})\n{out}")
        srv.httpd.shutdown()

    # 5. Wrong checksum in the manifest: never installs, does not loop forever.
    with tempfile.TemporaryDirectory() as root:
        srv = Server(data, "0" * 64)
        app = make_app(root)
        rc, out = run(root, app, srv.port, budget=15)
        check(rc == 0 and open(os.path.join(app, "release.txt")).read() == "9a27df54b13e0b42",
              f"wrong checksum: nothing installed (exit {rc})")
        srv.httpd.shutdown()

    # 6. Old packages of other versions are removed.
    with tempfile.TemporaryDirectory() as root:
        srv = Server(data, sha)
        app = make_app(root)
        store = os.path.join(root, "updates")
        os.makedirs(store)
        old = os.path.join(store, "daybun-anbernic-0000000000000000.tar.gz.part")
        open(old, "wb").write(b"alt")
        rc, out = run(root, app, srv.port)
        check(rc == 10 and not os.path.exists(old), "old partial of another version removed")
        srv.httpd.shutdown()
    print("alle Tests ok")


if __name__ == "__main__":
    main()

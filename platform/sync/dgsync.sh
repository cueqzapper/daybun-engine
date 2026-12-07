#!/bin/sh
# dgsync – hält den Cloud-Ordner des Handhelds synchron mit dem daybun-Konto (docs/CLOUD-SYNC.md).
#
#   dgsync.sh CLOUD_DIR [APP_DIR]        läuft im Hintergrund, solange die Daybun-App läuft (launch.sh)
#
# Eingaben (legt die Shell über dg.cloud_pair / dg.cloud_forget ab):
#   CLOUD_DIR/pair.req      Connect-Key → koppeln          CLOUD_DIR/unpair.req   Gerät abmelden
#   CLOUD_DIR/server        optional: andere Server-URL (Standard https://daybun.com)
#   CLOUD_DIR/stop          Dienst beenden
# Ausgaben (liest die Shell über dg.cloud):
#   CLOUD_DIR/status        state/user/rev/msg/done/total, je Zeile "schlüssel<TAB>wert"
#   CLOUD_DIR/index.txt     user, rev, game- und level-Zeilen des Kontos (erst, wenn alle Dateien da sind),
#                           community-Levels und newgame-Zeilen (veröffentlichte Spiele, Pakete schon installiert)
#   CLOUD_DIR/games/<id>/   die Projekte des Kontos (save.txt bleibt immer liegen; bei neuer Version eines
#                           veröffentlichten Spiels wandern die Spielstände mit, Kennungen in CLOUD_DIR/newgame-keys)
# Intern: token, state (installierte Dateien: id<TAB>sha<TAB>pfad), rev, tmp/
# Basis-Spiel (game-Zeile Feld 4, z. B. Kopie von knuddel): im Konto liegen nur die geänderten Dateien; link_base
# ergänzt den Rest als Verweise auf das installierte Spiel APP_DIR/games/<basis> (FAT32 ohne Symlinks: einmal kopieren).
#
# Nur POSIX-sh + curl + sha256sum + awk (busybox 1.20 auf Onion, muOS, Git Bash). Lua sieht nie das Netz.

CLOUD=${1:?CLOUD_DIR fehlt}
APP=${2:-$(cd "$(dirname "$0")" && pwd)}
TAB=$(printf '\t')
mkdir -p "$CLOUD/games" "$CLOUD/tmp" "$CLOUD/outbox" "$CLOUD/blobs" || exit 1
CLOUD=$(cd "$CLOUD" && pwd)
SERVER=https://daybun.com
[ -s "$CLOUD/server" ] && SERVER=$(head -n 1 "$CLOUD/server" | tr -d '\r\n ')
SERVER=${SERVER%/}
NAME=${DAYBUN_DEVICE:-Handheld}
CA=
[ -f "$APP/cacert.pem" ] && CA="$APP/cacert.pem"
# Onion legt curl/ntpdate unter .tmp_update/bin ab
[ -d /mnt/SDCARD/.tmp_update/bin ] && PATH="$PATH:/mnt/SDCARD/.tmp_update/bin"

USER_NAME=; REV=-1; DONE=0; TOTAL=0
# Always fetch one full manifest after a client update/restart; hashes avoid re-downloading.
[ -s "$CLOUD/index.txt" ] && USER_NAME=$(awk -F"$TAB" '$1=="user"{print $2; exit}' "$CLOUD/index.txt")

echo $$ > "$CLOUD/dgsync.pid"
rm -f "$CLOUD/stop"
dl_pid=
trap '[ -n "$dl_pid" ] && kill "$dl_pid" 2>/dev/null; rm -f "$CLOUD/dgsync.pid"; exit 0' INT TERM

log() { echo "dgsync: $*" >&2; }

status() {  # status STATE MELDUNG [FEHLERCODE: HTTP-Code des Servers, 000 = kein Netz, removed, clock]
  printf 'state\t%s\nuser\t%s\nrev\t%s\nmsg\t%s\nerr\t%s\ndone\t%s\ntotal\t%s\n' "$1" "$USER_NAME" "$REV" "$2" "${3:-}" "$DONE" "$TOTAL" > "$CLOUD/status.tmp" &&
    mv -f "$CLOUD/status.tmp" "$CLOUD/status"
}

# curl mit festen Grenzen; https nur mit mitgeliefertem CA-Bündel (Onion hat keins)
fetch() {
  case "$SERVER" in
    https:*) if [ -n "$CA" ]; then curl -sS --connect-timeout 10 --cacert "$CA" "$@"; else curl -sS --connect-timeout 10 "$@"; fi ;;
    *) curl -sS --connect-timeout 10 "$@" ;;
  esac
}

# TLS braucht eine richtige Uhr. Onion startet nach Akkuwechsel im Jahr 1970.
clock_ok() { [ "$(date +%Y)" -ge 2025 ] 2>/dev/null; }
fix_clock() {
  clock_ok && return 0
  command -v ntpdate >/dev/null 2>&1 && ntpdate -u pool.ntp.org >/dev/null 2>&1
  clock_ok
}

valid_id() { case "$1" in ''|*[!a-z0-9_]*) return 1 ;; *) return 0 ;; esac; }
valid_path() {
  case "$1" in ''|/*|*/|*..*|*'\'*) return 1 ;; esac
  case "/$1" in */.*) return 1 ;; esac
  case "$1" in save.txt|*/save.txt) return 1 ;; esac
  return 0
}

pair() {
  key=$(head -n 1 "$CLOUD/pair.req" | tr -d '\r\n -' | tr 'a-z' 'A-Z'); rm -f "$CLOUD/pair.req"
  status pairing "Verbinde mit $key ..."
  if [ "${SERVER#https:}" != "$SERVER" ] && ! fix_clock; then status pair_error "Uhrzeit falsch - Internet da?" clock; return; fi
  out=$(fetch -m 25 -X POST --data-urlencode "key=$key" --data-urlencode "name=$NAME" -w "\n%{http_code}" "$SERVER/api/device/pair" 2>&1)
  code=$(printf '%s\n' "$out" | tail -n 1)
  body=$(printf '%s\n' "$out" | sed '$d')
  if [ "$code" = 200 ]; then
    tok=$(printf '%s\n' "$body" | awk -F"$TAB" '$1=="token"{print $2}')
    USER_NAME=$(printf '%s\n' "$body" | awk -F"$TAB" '$1=="user"{print $2}')
    if [ -n "$tok" ]; then
      printf '%s\n' "$tok" > "$CLOUD/token.tmp" && mv -f "$CLOUD/token.tmp" "$CLOUD/token"
      REV=-1; rm -f "$CLOUD/rev"
      status syncing "Verbunden! Hole deine Sachen ..."
      log "gekoppelt mit $USER_NAME"
      return
    fi
  fi
  msg=$(printf '%s\n' "$body" | awk -F"$TAB" '$1=="error"{print $2; exit}')
  [ -z "$msg" ] && msg="Keine Verbindung zu daybun.com"
  status pair_error "$msg" "${code:-000}"
  log "koppeln fehlgeschlagen ($code): $msg"
}

unpair() {
  rm -f "$CLOUD/unpair.req"
  if [ -s "$CLOUD/token" ]; then
    fetch -m 10 -X POST -H "Authorization: Bearer $(cat "$CLOUD/token")" "$SERVER/api/device/unpair" >/dev/null 2>&1
  fi
  forget "Getrennt"
}

forget() {  # Kopplung und Cloud-Spiele löschen: forget MELDUNG [FEHLERCODE]
  rm -f "$CLOUD/token" "$CLOUD/rev" "$CLOUD/state" "$CLOUD/index.txt" "$CLOUD/package-state" "$CLOUD/newgame-keys"
  rm -rf "$CLOUD/games" "$CLOUD/tmp" "$CLOUD/blobs"; mkdir -p "$CLOUD/games" "$CLOUD/tmp" "$CLOUD/blobs"
  # Never attribute a previous account's offline sessions to the next account.
  rm -f "$CLOUD/rating.pending" "$CLOUD/outbox/"*.req
  USER_NAME=; REV=-1; DONE=0; TOTAL=0
  status unpaired "$1" "${2:-}"
}

# Spielstände (save.txt, resume.txt, blk_*.bin wie dgupdate.sh) von ALT nach NEU kopieren; im Ziel vorhandene bleiben.
carry_saves() {  # carry_saves ALT NEU
  ( cd "$1" 2>/dev/null && find . -type f \( -name save.txt -o -name resume.txt -o -name 'blk_*.bin' \) ) | while IFS= read -r cf; do
    cf=${cf#./}
    [ -e "$2/$cf" ] && continue
    case "$cf" in */*) mkdir -p "$2/${cf%/*}" || continue ;; esac
    cp -p "$1/$cf" "$2/$cf.dgsync" && mv -f "$2/$cf.dgsync" "$2/$cf" && log "Spielstand übernommen: ${1##*/}/$cf -> ${2##*/}"
  done
}

# One checked archive per immutable publication. Install the directory before exposing its index row.
apply_packages() {
  touch "$CLOUD/package-state"
  : > "$CLOUD/tmp/package-state"
  while IFS="$TAB" read -r type gid sha size publication; do
    [ "$type" = package ] || continue
    valid_id "$gid" && valid_id "$publication" || return 1
    [ "$gid" = "community_$publication" ] && [ "${#publication}" = 24 ] || return 1
    if grep -q "^$gid$TAB$sha$" "$CLOUD/package-state" && [ -d "$CLOUD/games/$gid" ]; then
      printf '%s\t%s\n' "$gid" "$sha" >> "$CLOUD/tmp/package-state"
      continue
    fi
    [ "$gid" = "$(cat "$CLOUD/playing" 2>/dev/null)" ] && return 1
    status syncing "Lade Community-Level ..."
    pack="$CLOUD/tmp/$publication.tgz"
    if [ ! -f "$pack" ]; then
      fetch -m 120 --speed-time 20 --speed-limit 1 -f -H "Authorization: Bearer $TOKEN" -o "$pack.part" "$SERVER/api/device/package/$publication" || return 1
      actual=$(sha256sum "$pack.part" | awk '{print $1}')
      [ "$actual" = "$sha" ] || { rm -f "$pack.part"; return 1; }
      mv -f "$pack.part" "$pack" || return 1
    fi
    stage="$CLOUD/tmp/stage_$publication"
    rm -rf "$stage"; mkdir -p "$stage" || return 1
    tar -xzf "$pack" -C "$stage" || return 1
    # Files are from server-validated publication paths, never game saves. Saves of the old package stay.
    [ -d "$CLOUD/games/$gid" ] && { carry_saves "$CLOUD/games/$gid" "$stage"; rm -rf "$CLOUD/games/$gid"; }
    mv "$stage" "$CLOUD/games/$gid" || return 1
    printf '%s\t%s\n' "$gid" "$sha" >> "$CLOUD/tmp/package-state"
    rm -f "$pack"
  done < "$CLOUD/tmp/manifest"
  mv -f "$CLOUD/tmp/package-state" "$CLOUD/package-state"
}

# Basis-Spiel ergänzen: CLOUD/games/<id> = Verweise auf APP/games/<basis> + die eigenen Dateien aus dem Konto darüber.
# Neu aufgebaut nur, wenn sich Basis/App-Version geändert hat oder eine eigene Datei gelöscht wurde (.dgbase-Marke).
link_base() {  # link_base SPIEL BASIS
  lgid=$1; lbase=$2; lsrc="$APP/games/$2"; ldst="$CLOUD/games/$1"
  valid_id "$lbase" && [ -f "$lsrc/main.lua" ] || return 1
  [ "$lgid" = "$(cat "$CLOUD/playing" 2>/dev/null)" ] && return 0
  lstamp="$lbase $(cat "$APP/release.txt" 2>/dev/null)"
  [ -f "$ldst/main.lua" ] && [ "$(cat "$ldst/.dgbase" 2>/dev/null)" = "$lstamp" ] && return 0
  ltmp="$CLOUD/tmp/link_$lgid"
  rm -rf "$ltmp"
  cp -rs "$lsrc/." "$ltmp" 2>/dev/null || { rm -rf "$ltmp"; cp -r "$lsrc/." "$ltmp" || { rm -rf "$ltmp"; return 1; }; }
  # Spielstände des installierten Spiels gehören nicht zur Kopie
  rm -f "$ltmp/save.txt" "$ltmp/resume.txt"
  # eigene Dateien (Konto) und Spielstände der Kopie darüberlegen – echte Dateien, keine Verweise
  if [ -d "$ldst" ]; then
    ( cd "$ldst" && find . -type f ! -name .dgbase ) | while IFS= read -r lf; do
      lf=${lf#./}
      case "$lf" in */*) mkdir -p "$ltmp/${lf%/*}" ;; esac
      rm -f "$ltmp/$lf"; mv -f "$ldst/$lf" "$ltmp/$lf"
    done
    rm -rf "$ldst"
  fi
  printf '%s\n' "$lstamp" > "$ltmp/.dgbase"
  mv "$ltmp" "$ldst"
}

# Anzahl fertig geladener Teile in tmp (für die Fortschrittsanzeige)
parts_in_tmp() { ( cd "$CLOUD/tmp" 2>/dev/null && for f in ./*.part; do [ -f "$f" ] && echo x; done ) | wc -l | tr -d ' '; }

# Ein Manifest anwenden: fehlende/geänderte Dateien laden (sha256 geprüft), entfernte löschen, dann index.txt.
apply() {
  m="$CLOUD/tmp/manifest"
  [ "$(head -n 1 "$m")" = "daybun-sync 1" ] && [ "$(tail -n 1 "$m")" = end ] || { log "Manifest unvollständig"; return 1; }
  new_rev=$(awk -F"$TAB" '$1=="rev"{print $2; exit}' "$m")
  USER_NAME=$(awk -F"$TAB" '$1=="user"{print $2; exit}' "$m")
  apply_packages || return 1
  touch "$CLOUD/state"
  # Benötigt: Dateien, deren sha sich von der installierten unterscheidet
  awk -F"$TAB" 'FILENAME==ARGV[1]{have[$1 FS $3]=$2; next} $1=="file" && have[$2 FS $5]!=$3 {print $2 FS $3 FS $5}' \
    "$CLOUD/state" "$m" > "$CLOUD/tmp/need"
  TOTAL=$(wc -l < "$CLOUD/tmp/need" | tr -d ' '); DONE=0
  [ "$TOTAL" -gt 0 ] && status syncing "Lade $TOTAL Dateien ..."
  failed=0
  if [ "$TOTAL" -gt 0 ]; then
    # Alle fehlenden Inhalte mit EINEM curl über eine Verbindung laden (ein TLS-Handshake statt einer pro Datei –
    # auf dem Miyoo der teuerste Schritt). Schon geladene, geprüfte Teile (*.part) bleiben nach einem Abbruch liegen;
    # der nächste Versuch holt nur den Rest. Stockt das WLAN 20 s lang, bricht curl ab statt ewig zu warten.
    ( cd "$CLOUD/tmp" && ls 2>/dev/null; cd "$CLOUD/blobs" && ls 2>/dev/null | sed 's/$/.part/' ) > "$CLOUD/tmp/have"
    awk -F"$TAB" -v s="$SERVER" 'FILENAME==ARGV[1]{have[$0]=1; next} !seen[$2]++ && !have[$2 ".part"] {print "url = \"" s "/api/device/blob/" $2 "\""; print "output = \"" $2 ".part\""}' \
      "$CLOUD/tmp/have" "$CLOUD/tmp/need" > "$CLOUD/tmp/curl.cfg"
    status syncing "Lade $TOTAL Dateien ..."
    if [ -s "$CLOUD/tmp/curl.cfg" ]; then  # relative Namen: auch für curl.exe unter Windows
      # Im Hintergrund laden und jede Sekunde den Fortschritt melden: Die erste Synchronisierung kann über WLAN
      # Minuten dauern (1600+ Dateien), ohne Zahl sah das am Gerät wie endloses Laden aus.
      dl_total=$(grep -c '^output = ' "$CLOUD/tmp/curl.cfg"); dl_before=$(parts_in_tmp)
      # exec: die PID ist curl selbst, damit der Trap (dgsync beendet) ihn mitbeenden kann – sonst schreibt ein
      # verwaister curl bis zu 900 s weiter in tmp/. Argumente wie fetch().
      ( cd "$CLOUD/tmp" || exit 1; set --; case "$SERVER" in https:*) [ -n "$CA" ] && set -- --cacert "$CA" ;; esac
        exec curl -sS --connect-timeout 10 "$@" -m 900 --speed-time 20 --speed-limit 1 --retry 2 -f \
          -H "Authorization: Bearer $TOKEN" -K curl.cfg </dev/null ) &
      dl_pid=$!
      while kill -0 "$dl_pid" 2>/dev/null; do
        DONE=$(( $(parts_in_tmp) - dl_before )); TOTAL=$dl_total
        status syncing "Lade $DONE von $TOTAL Dateien ..."
        sleep 1
      done
      wait "$dl_pid" || failed=1
      dl_pid=
      # curl mit mehreren URLs meldet nur den Fehler der LETZTEN Übertragung: Eine Datei, die mittendrin hängen
      # blieb (WLAN stockt 20 s), fehlt dann ohne Fehlercode. Darum jede erwartete Datei selbst nachzählen.
      missing=$(awk -F'"' '/^output = /{print $2}' "$CLOUD/tmp/curl.cfg" | while IFS= read -r f; do
        [ -f "$CLOUD/tmp/$f" ] || echo "$f"; done | wc -l | tr -d ' ')
      if [ "$missing" -gt 0 ]; then failed=1; log "$missing von $dl_total Dateien nicht geladen (Netz stockt?) - neuer Versuch"; fi
      DONE=0; TOTAL=$(wc -l < "$CLOUD/tmp/need" | tr -d ' ')
    fi
    # Prüfsummen aller Teile auf einmal; kaputte/halbe Teile löschen
    bad=$( cd "$CLOUD/tmp" && for f in ./*.part; do [ -f "$f" ] && echo "$f"; done | sed 's|^\./||' | xargs sha256sum 2>/dev/null |
      awk '{n=$2; sub(/^\*/, "", n); sub(/^.*\//, "", n); sub(/\.part$/, "", n); if (n != $1) print n ".part"}' )
    if [ -n "$bad" ]; then failed=1; for f in $bad; do log "verworfen: $f"; rm -f "$CLOUD/tmp/$f"; done; fi
  fi
  if [ "$failed" = 0 ]; then
    lastdir=
    while IFS="$TAB" read -r gid sha path; do
      valid_id "$gid" && valid_path "$path" || { log "übersprungen: $gid/$path"; continue; }
      dst="$CLOUD/games/$gid/$path"
      dir=${dst%/*}
      [ "$dir" = "$lastdir" ] || { mkdir -p "$dir" || { failed=1; break; }; lastdir=$dir; }
      src="$CLOUD/blobs/$sha"
      [ -f "$src" ] || src="$CLOUD/tmp/$sha.part"
      cp -f "$src" "$dst.dgsync" && mv -f "$dst.dgsync" "$dst" || { failed=1; break; }
      DONE=$((DONE + 1))
      [ $((DONE % 20)) -eq 0 ] && status syncing "$DONE von $TOTAL"
    done < "$CLOUD/tmp/need"
  fi
  rm -f "$CLOUD/tmp/curl.cfg" "$CLOUD/tmp/have"
  [ "$failed" = 0 ] || return 1   # geprüfte Teile bleiben für den nächsten Versuch
  for part in "$CLOUD/tmp/"*.part; do
    [ -f "$part" ] || continue
    sha=${part##*/}; sha=${sha%.part}
    mv -f "$part" "$CLOUD/blobs/$sha"
  done
  # Neuer Stand; Dateien, die nicht mehr im Konto sind, löschen
  awk -F"$TAB" '$1=="file"{print $2 FS $3 FS $5}' "$m" > "$CLOUD/tmp/state"
  awk -F"$TAB" 'FILENAME==ARGV[1]{keep[$1 FS $3]=1; next} !(($1 FS $3) in keep){print $1 FS $3}' "$CLOUD/tmp/state" "$CLOUD/state" |
    while IFS="$TAB" read -r gid path; do
      [ "$gid" = "$(cat "$CLOUD/playing" 2>/dev/null)" ] && continue
      valid_id "$gid" && valid_path "$path" && rm -f "$CLOUD/games/$gid/$path" && rm -f "$CLOUD/games/$gid/.dgbase"
    done
  # Veröffentlichte Spiele: Jede neue Version hat eine neue Pub-ID (community_<pub>), die alte verschwindet aus dem
  # Manifest. Damit Rekord, Taler und Upgrades bleiben, gehen die Spielstände der alten Version an die neue
  # Version desselben Spiels (gleiche gid und Autor). Kennungen merkt sich newgame-keys über mehrere Läufe (das alte
  # Spiel kann beim Wechsel gerade laufen und wird erst später entfernt); index.txt deckt Geräte ohne die Datei ab.
  { cat "$CLOUD/newgame-keys" 2>/dev/null
    cat "$CLOUD/index.txt" "$m" 2>/dev/null | awk -F"$TAB" '$1=="newgame"{print $2 FS $3 FS $5}'; } |
    awk -F"$TAB" '!seen[$1]++' > "$CLOUD/tmp/newgame-keys"
  for d in "$CLOUD/games"/*; do
    [ -d "$d" ] || continue
    gid=${d##*/}
    [ "$gid" = "$(cat "$CLOUD/playing" 2>/dev/null)" ] && continue
    grep -q "^game$TAB$gid$TAB" "$m" || grep -q "^bundle$TAB$gid$" "$m" && continue
    case "$gid" in community_*)
      nb=$(awk -F"$TAB" -v b="$gid" 'FILENAME==ARGV[1]{if($1==b){g=$2; a=$3; ok=1} next}
        ok && $1=="newgame" && $2!=b && $3==g && $5==a && ($6+0)>=best {best=$6+0; nb=$2} END{print nb}' "$CLOUD/tmp/newgame-keys" "$m")
      if valid_id "$nb" && [ -d "$CLOUD/games/$nb" ]; then
        [ "$nb" = "$(cat "$CLOUD/playing" 2>/dev/null)" ] && continue  # neue Version läuft: alte bleibt bis später
        carry_saves "$d" "$CLOUD/games/$nb"
      fi ;;
    esac
    rm -rf "$d"
  done
  while IFS="$TAB" read -r kb kg ka; do
    [ -d "$CLOUD/games/$kb" ] && printf '%s\t%s\t%s\n' "$kb" "$kg" "$ka"
  done < "$CLOUD/tmp/newgame-keys" > "$CLOUD/newgame-keys.tmp" && mv -f "$CLOUD/newgame-keys.tmp" "$CLOUD/newgame-keys"
  mv -f "$CLOUD/tmp/state" "$CLOUD/state"
  # Basis-Spiele ergänzen; Spiele ohne main.lua (Basis nicht installiert, unvollständig) zeigt die Shell nicht an
  awk -F"$TAB" '$1=="game" && $4!="" {print $2 FS $4}' "$m" | while IFS="$TAB" read -r gid base; do
    valid_id "$gid" && link_base "$gid" "$base" || log "Basis $base für $gid fehlt"
  done
  : > "$CLOUD/tmp/hidden"
  awk -F"$TAB" '$1=="game"{print $2}' "$m" | while read -r gid; do
    [ -f "$CLOUD/games/$gid/main.lua" ] || echo "$gid" >> "$CLOUD/tmp/hidden"
  done
  # Veröffentlichte Spiele (newgame, docs/DEVELOPER-PLATFORM.md §4) nur zeigen, wenn Kennungen gültig sind und das
  # Paket installiert ist (CLOUD/games/community_<pub>/<gid>/main.lua) – sonst würde A ins Leere starten.
  : > "$CLOUD/tmp/hidden_new"
  # Leere Felder als "-" (ungültig): read mit Tab-IFS würde leere Felder sonst zusammenschieben.
  NGKEY='function k(){return ($2==""?"-":$2) FS ($3==""?"-":$3) FS ($7==""?"-":$7)}'
  awk -F"$TAB" "$NGKEY"' $1=="newgame"{print k()}' "$m" | while IFS="$TAB" read -r nbundle ngid npub; do
    if valid_id "$nbundle" && valid_id "$ngid" && valid_id "$npub" && [ "${#npub}" = 24 ] && [ "$nbundle" = "community_$npub" ] &&
       [ -f "$CLOUD/games/$nbundle/$ngid/main.lua" ]; then continue; fi
    printf '%s\t%s\t%s\n' "$nbundle" "$ngid" "$npub" >> "$CLOUD/tmp/hidden_new"; log "newgame übersprungen: $nbundle/$ngid"
  done
  grep -E "^(user|rev|game|level|community|bundle|newgame)$TAB" "$m" |
    awk -F"$TAB" "$NGKEY"' FILENAME==ARGV[1]{hide[$1]=1; next} FILENAME==ARGV[2]{hnew[$0]=1; next}
      !((($1=="game" || $1=="level") && ($2 in hide)) || ($1=="newgame" && (k() in hnew)))' "$CLOUD/tmp/hidden" "$CLOUD/tmp/hidden_new" - > "$CLOUD/index.tmp" &&
    mv -f "$CLOUD/index.tmp" "$CLOUD/index.txt"
  REV=$new_rev; echo "$REV" > "$CLOUD/rev"
  DONE=0; TOTAL=0
  return 0
}

# Durable outbox: only acknowledged sessions are removed. Retries use the same session ID.
send_plays() {
  for entry in "$CLOUD/outbox/"*.req; do
    [ -f "$entry" ] || continue
    code=$(fetch -m 15 -H "Authorization: Bearer $TOKEN" --data-binary "@$entry" -o "$CLOUD/tmp/play-response" -w '%{http_code}' "$SERVER/api/device/play" 2>/dev/null)
    case "$code" in
      200) rm -f "$entry" ;;
      # Spiel zurückgezogen oder entfernt: Sitzung still verwerfen (Updates ordnet der Server selbst der neuen Version zu).
      404) rm -f "$entry"; log "Spielsitzung verworfen: Spiel nicht mehr veröffentlicht" ;;
      400|403|409) mkdir -p "$CLOUD/rejected"; mv "$entry" "$CLOUD/rejected/"; log "Spielsitzung zurückgewiesen: $code" ;;
      *) return ;;
    esac
  done
}

fails=0
backoff() { fails=$((fails + 1)); n=$((fails * 2)); [ $n -gt 30 ] && n=30; i=0; while [ $i -lt $n ] && [ ! -f "$CLOUD/pair.req" ] && [ ! -f "$CLOUD/unpair.req" ] && [ ! -f "$CLOUD/stop" ]; do sleep 1; i=$((i + 1)); done; }

if [ -s "$CLOUD/token" ]; then status online "Bereit"; else status unpaired ""; fi
log "läuft (Server $SERVER, Ordner $CLOUD)"
while [ ! -f "$CLOUD/stop" ]; do
  if [ -f "$CLOUD/unpair.req" ]; then unpair; continue; fi
  if [ -f "$CLOUD/pair.req" ]; then pair; continue; fi
  if [ ! -s "$CLOUD/token" ]; then sleep 1; continue; fi
  TOKEN=$(cat "$CLOUD/token")
  if [ "${SERVER#https:}" != "$SERVER" ] && ! fix_clock; then status offline "Kein Internet" clock; backoff; continue; fi
  send_plays
  # Long-Poll: der Server antwortet sofort bei Änderungen, sonst nach 12 s mit "same" (kurz, damit Aufträge der Shell nicht warten)
  code=$(fetch -m 40 -H "Authorization: Bearer $TOKEN" -o "$CLOUD/tmp/manifest" -w '%{http_code}' \
    "$SERVER/api/device/manifest?since=$REV&have=$REV&wait=12" 2>/dev/null)
  case "$code" in
    200)
      fails=0
      if grep -q "^same$TAB" "$CLOUD/tmp/manifest"; then status online "Alles da"; continue; fi
      if apply; then status online "Alles da"; else status offline "Laden unterbrochen"; backoff; fi ;;
    401) forget "Gerät wurde im Konto entfernt" removed ;;
    *) status offline "Kein Internet" "$code"; backoff ;;
  esac
done
rm -f "$CLOUD/dgsync.pid"
log "beendet"

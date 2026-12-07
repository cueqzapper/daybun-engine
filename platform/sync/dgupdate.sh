#!/bin/sh
# App update (Miyoo/Onion and Anbernic/ROCKNIX). Called once before the Daybun home screen starts.
# Exit 10 means a new app was installed; launch.sh restarts from that directory.
# DAYBUN_UPDATE_KIND: miyoo (default, archive root App/Daybun) | anbernic (archive root Daybun).
KIND=${DAYBUN_UPDATE_KIND:-miyoo}
case "$KIND" in
  miyoo) ROOT=App/Daybun; DEF_APP=/mnt/SDCARD/App/Daybun; DEF_STORE=/mnt/SDCARD/Daybun/updates ;;
  anbernic) ROOT=Daybun; DEF_APP=/storage/roms/ports/Daybun; DEF_STORE=/storage/daybun/updates ;;
  *) exit 0 ;;
esac
APP=${DAYBUN_APP_DIR:-$DEF_APP}
STORE=${DAYBUN_UPDATE_STORE:-$DEF_STORE}
# Unpack and keep the previous app on the same mount as the app, so switching is a rename and never a half copy.
# Miyoo: STORE is on the same SD card. ROCKNIX: /storage/roms is its own mount, so use a hidden folder next to the app.
SWAP=$STORE
[ "$KIND" = anbernic ] && SWAP=${DAYBUN_UPDATE_SWAP:-${APP%/*}/.daybun-update}
BASE=${DAYBUN_UPDATE_BASE:-https://daybun.com/downloads/$KIND}
CA="$APP/cacert.pem"
[ -d /mnt/SDCARD/.tmp_update/bin ] && PATH="$PATH:/mnt/SDCARD/.tmp_update/bin"
for tool in curl sha256sum tar awk; do command -v "$tool" >/dev/null 2>&1 || exit 0; done
[ -f "$CA" ] || exit 0
mkdir -p "$STORE" || exit 0

# Onion may start with a 1970 clock. TLS certificate checks need current time.
if [ "$(date +%Y)" -lt 2025 ] 2>/dev/null; then
  command -v ntpdate >/dev/null 2>&1 && ntpdate -u pool.ntp.org >/dev/null 2>&1
  [ "$(date +%Y)" -ge 2025 ] 2>/dev/null || exit 0
fi

# Weak WLAN drops for a few seconds at a time: retry the small manifest, keep a time budget per start.
BUDGET=${DAYBUN_UPDATE_BUDGET:-300}
PAUSE=${DAYBUN_UPDATE_PAUSE:-3}
start=$(date +%s)
left() { echo $((BUDGET - ($(date +%s) - start))); }
manifest="$STORE/latest.part"
tries=0
until curl --fail --silent --show-error --connect-timeout 4 --max-time 12 --cacert "$CA" \
  -H 'Cache-Control: no-cache' -o "$manifest" "$BASE/latest.txt"; do
  tries=$((tries + 1))
  [ "$tries" -ge 3 ] && exit 0
  sleep "$PAUSE"
done
version=$(awk '$1=="version" {print $2; exit}' "$manifest")
sha=$(awk '$1=="sha256" {print $2; exit}' "$manifest")
file=$(awk '$1=="file" {print $2; exit}' "$manifest")
case "$version" in ''|*[!a-f0-9]*) exit 0 ;; esac
case "$sha" in ''|*[!a-f0-9]*) exit 0 ;; esac
[ "${#version}" -eq 16 ] && [ "${#sha}" -eq 64 ] || exit 0
case "$file" in "daybun-$KIND-"*.tar.gz) ;; *) exit 0 ;; esac
case "$file" in */*|*..*) exit 0 ;; esac
[ -f "$APP/release.txt" ] && [ "$(cat "$APP/release.txt")" = "$version" ] && exit 0

archive="$STORE/$file"
# Older packages and their partial downloads only take space.
for old in "$STORE"/daybun-"$KIND"-*.tar.gz "$STORE"/daybun-"$KIND"-*.tar.gz.part; do
  [ -e "$old" ] || continue
  case "$old" in "$archive"|"$archive.part") ;; *) rm -f "$old" ;; esac
done
if [ -f "$archive" ] && [ "$(sha256sum "$archive" | awk '{print $1}')" != "$sha" ]; then rm -f "$archive"; fi
if [ ! -f "$archive" ]; then
  # Resume the partial file (HTTP Range, curl -C -) instead of starting at 0. It survives aborted tries and restarts,
  # so a weak WLAN finishes over several attempts; the checksum at the end decides.
  ok=0
  while [ "$(left)" -gt 5 ]; do
    have=0; [ -f "$archive.part" ] && have=$(wc -c < "$archive.part")
    curl --fail --silent --show-error --connect-timeout 6 --max-time "$(left)" \
      --speed-time 20 --speed-limit 1 --cacert "$CA" -C - \
      -o "$archive.part" "$BASE/$file"
    rc=$?
    now=0; [ -f "$archive.part" ] && now=$(wc -c < "$archive.part")
    echo "Daybun update $version: curl $rc, $have -> $now bytes"
    if [ "$rc" -eq 0 ] || [ "$rc" -eq 22 ] || [ "$rc" -eq 33 ]; then
      # Done, or the server refused the range (file already complete or not matching): the checksum decides.
      if [ "$(sha256sum "$archive.part" 2>/dev/null | awk '{print $1}')" = "$sha" ]; then ok=1; break; fi
      rm -f "$archive.part"
      [ "$rc" -eq 0 ] || [ "$have" -gt 0 ] || exit 0
    fi
    sleep "$PAUSE"
  done
  [ "$ok" -eq 1 ] || { echo "Daybun update $version: not finished, continues on next start"; exit 0; }
  mv -f "$archive.part" "$archive" || exit 0
fi

# Reject unexpected archive paths before extracting. The tarball is built from $ROOT (App/Daybun or Daybun) only.
tar -tzf "$archive" | awk -v root="$ROOT" '
  (index($0, root "/") == 1 || $0 == root) && !/\.\./ && !/^\// && !/\\/ {next}
  {bad=1} END {exit bad}
' || exit 0
stage="$SWAP/stage"
rm -rf "$stage"
mkdir -p "$stage" || exit 0
tar -xzf "$archive" -C "$stage" || exit 0
next="$stage/$ROOT"
[ -f "$next/dgrun" ] && [ -f "$next/launch.sh" ] && \
  [ "$(cat "$next/release.txt" 2>/dev/null)" = "$version" ] || exit 0

# Saves and resume points live inside game folders. Carry them into the new app before switching.
if [ -d "$APP/games" ]; then
  find "$APP/games" -type f \( -name save.txt -o -name resume.txt -o -name 'blk_*.bin' \) > "$STORE/saves.list" || exit 0
  while IFS= read -r old; do
    rel=${old#"$APP"/}
    dest="$next/$rel"
    mkdir -p "${dest%/*}" && cp -p "$old" "$dest" || exit 0
  done < "$STORE/saves.list"
fi
[ -f "$APP/log.txt" ] && cp -p "$APP/log.txt" "$next/log.prev.txt"

previous="$SWAP/previous"
rm -rf "$previous"
mv "$APP" "$previous" || exit 0
if mv "$next" "$APP"; then
  echo "Daybun updated to $version; previous app: $previous"
  exit 10
fi
rm -rf "$APP"
mv "$previous" "$APP" || echo 'Daybun rollback failed' >&2
exit 0

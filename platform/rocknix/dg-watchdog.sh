#!/bin/sh
# Daybun-Testgerät-Watchdog für ROCKNIX (Anbernic RG35XX Pro). Installiert von `python engine/tools/anbernic.py watchdog-install`.
# Läuft im Hintergrund (Start über /storage/.config/autostart/daybun-watchdog) und sorgt dafür, dass das Gerät nach einem
# Absturz durch Tests von selbst wieder hochkommt, ohne dass jemand die Power-Taste drücken muss:
#  1. Hardware-Watchdog (/dev/watchdog): wird alle 4 s gefüttert. Friert der Kernel ganz ein (kein Netz, kein SSH),
#     setzt die Hardware (sunxi-wdt, 16 s) das Gerät zurück.
#  2. sway-Prüfung: Antwortet der Bildschirm-Dienst 3 Prüfungen lang (≈30 s) nicht, z. B. nach dem panfrost-Fehler
#     (refcount_warn_saturate in panfrost_jm_ctx_release, ROCKNIX-Kernel 7.2.0), wird dmesg gesichert und neu gestartet.
#  3. Absturz-Diagnose: Das Journal (mit Kernel-Meldungen) liegt bei ROCKNIX nur im RAM, pstore ist leer. Darum schreibt
#     der Watchdog es laufend nach live/journal.txt (alle ~3 s auf die SD gesichert). Beim nächsten Start wandert es nach
#     boots/<Startzeit>/; ende.txt sagt, ob der Boot sauber endete oder abgestürzt ist (die letzten 15 Boots bleiben).
# Protokoll und Logs: /storage/daybun/dev/ (watchdog.log, crash-*.txt, boots/). Abschalten: touch /storage/daybun/dev/watchdog.off
DIR=/storage/daybun/dev
LOG=$DIR/watchdog.log
mkdir -p "$DIR"
export XDG_RUNTIME_DIR=/run/0-runtime-dir SWAYSOCK=/run/0-runtime-dir/sway-ipc.0.sock
log() { echo "$(date '+%F %T') $*" >> "$LOG"; }
[ -f "$DIR/watchdog.off" ] && { log "aus (watchdog.off)"; exit 0; }
echo $$ > "$DIR/watchdog.pid"
log "start (pid $$)"
echo 10 > /proc/sys/kernel/panic 2>/dev/null   # Kernel-Panik: nach 10 s neu starten statt stehen bleiben

# Logs des letzten Boots sichern
LIVE=$DIR/live
if [ -d "$LIVE" ]; then
  name=$(cat "$LIVE/start.txt" 2>/dev/null)
  case "$name" in 2[0-9][0-9][0-9][0-9][0-9][0-9][0-9]-[0-9][0-9][0-9][0-9][0-9][0-9]) ;; *) name="unbekannt-$(date +%Y%m%d-%H%M%S)" ;; esac
  b="$DIR/boots/$name"
  mkdir -p "$DIR/boots" && rm -rf "$b" && mv "$LIVE" "$b"
  # nach hartem Reset endet die Datei oft mit Null-Bytes (nicht mehr geschriebene Blöcke)
  for j in "$b"/journal*.txt; do [ -f "$j" ] && tr -d '\000' < "$j" > "$j.tmp" && mv "$j.tmp" "$j"; done
  if grep -qE '^(sauber|Neustart durch dg-watchdog)' "$b/ende.txt" 2>/dev/null; then :; else
    { echo "ABGESTÜRZT oder Strom weg (kein sauberes Ende)"; echo "letzte Journal-Zeile: $(tail -n 1 "$b/journal.txt" 2>/dev/null)"; } > "$b/ende.txt"
  fi
  log "letzter Boot gesichert: $b ($(head -n 1 "$b/ende.txt"))"
  ls -1d "$DIR/boots"/* 2>/dev/null | sort -r | tail -n +16 | while read -r old; do rm -rf "$old"; done
fi
# Platz begrenzen: neueste 10 Absturz-Logs, watchdog.log höchstens ~2000 Zeilen
ls -1 "$DIR"/crash-*.txt 2>/dev/null | sort -r | tail -n +11 | while read -r old; do rm -f "$old"; done
if [ "$(wc -l < "$LOG")" -gt 4000 ]; then tail -n 2000 "$LOG" > "$LOG.tmp" && mv "$LOG.tmp" "$LOG"; fi
rm -rf "$LIVE"; mkdir -p "$LIVE"
date '+%Y%m%d-%H%M%S' > "$LIVE/start.txt"
sync "$LIVE/start.txt" "$LIVE" 2>/dev/null
dmesg > "$LIVE/dmesg-boot.txt" 2>&1
JPID=
journal() {
  [ -n "$JPID" ] && kill -0 "$JPID" 2>/dev/null && return
  journalctl -b -f -o short-precise --no-hostname >> "$LIVE/journal.txt" 2>&1 &
  JPID=$!
}
journal

HW=0
if [ -c /dev/watchdog ] && exec 3>/dev/watchdog; then HW=1; log "Hardware-Watchdog aktiv"; else log "kein Hardware-Watchdog"; fi
feed() { [ "$HW" = 1 ] && printf '.' >&3 2>/dev/null; }
# Sauberes Ende (z. B. watchdog-uninstall): Hardware-Watchdog mit 'V' entschärfen
stop() {
  [ "$HW" = 1 ] && printf 'V' >&3 2>/dev/null
  echo "sauber beendet $(date '+%F %T') (Herunterfahren oder watchdog-uninstall)" > "$LIVE/ende.txt"
  [ -n "$JPID" ] && kill "$JPID" 2>/dev/null
  sync; log "stop"; rm -f "$DIR/watchdog.pid"; exit 0
}
trap stop TERM INT

sway_ok() {
  pidof sway >/dev/null || return 0       # sway läuft nicht (Neustart von ES/sway): nicht unser Fall
  timeout 5 swaymsg -t get_version >/dev/null 2>&1
}

bad=0; n=0
while :; do
  feed
  [ -f "$DIR/watchdog.off" ] && stop
  n=$((n + 1))
  # alle 3 s auf die SD: beim harten Absturz fehlen höchstens ~3 s. Mit Zeitlimit, damit langsame SD-Schreibzugriffe
  # (z. B. Deploy) den Hardware-Watchdog (16 s) nicht verhungern lassen
  timeout 6 sync "$LIVE/journal.txt" "$LOG" 2>/dev/null
  feed
  # erst nach ~45 s prüfen (Bootvorgang), dann alle ~10 s
  if [ "$n" -ge 15 ] && [ $((n % 3)) -eq 0 ]; then
    if sway_ok; then bad=0; else bad=$((bad + 1)); log "sway antwortet nicht ($bad/3)"; fi
    feed
    journal
    if [ "$(wc -c < "$LIVE/journal.txt")" -gt 20000000 ]; then
      kill "$JPID" 2>/dev/null; mv "$LIVE/journal.txt" "$LIVE/journal.1.txt"; JPID=; journal
    fi
    if [ "$bad" -ge 3 ]; then
      f="$DIR/crash-$(date +%Y%m%d-%H%M%S).txt"
      { echo "# sway hängt, Neustart durch dg-watchdog"; ps; echo; dmesg; } > "$f" 2>&1
      log "sway hängt seit ~30 s: Neustart (Kernel-Log: $f)"
      echo "Neustart durch dg-watchdog: sway hing ~30 s (siehe $f)" > "$LIVE/ende.txt"
      sync
      trap '' TERM INT   # beim eigenen Neustart scharf bleiben: hängt das Herunterfahren, setzt die Hardware zurück
      reboot
      sleep 60
      reboot -f
    fi
  fi
  sleep 3
done

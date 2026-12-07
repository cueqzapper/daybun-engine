#!/bin/sh
# Launch an installed game and record a community session. Called by the packaged launch loop.
CLOUD=$1; GAME=$2; WHERE=$3; LEVEL=$4; DEVICE=$5
TAB=$(printf '\t')
case "$GAME" in ''|*[!a-zA-Z0-9_]*) exit 1 ;; esac
DIR="games/$GAME"
[ "$WHERE" = cloud ] && DIR="$CLOUD/games/$GAME"
PUBLICATION=; TITLE=; OWN=0; KIND=level
if [ "$WHERE" = cloud ]; then
  ROW=$(awk -F"$TAB" -v id="$GAME" '$1=="community" && $6==id{print; exit}' "$CLOUD/index.txt")
  if [ -n "$ROW" ]; then
    SOURCE=$(printf '%s\n' "$ROW" | cut -f7)
    case "$SOURCE" in ''|*[!a-zA-Z0-9_]*) exit 1 ;; esac
    DIR="$DIR/$SOURCE"
    PUBLICATION=$(printf '%s\n' "$ROW" | cut -f8)
    TITLE=$(printf '%s\n' "$ROW" | cut -f4)
    OWN=$(printf '%s\n' "$ROW" | cut -f12)
    # An outstanding rating survives restart; never overwrite it with a new session.
    [ -f "$CLOUD/rating.pending" ] && exit 1
  else
    # Published game (docs/DEVELOPER-PLATFORM.md §4): newgame<TAB>bundle<TAB>gid<TAB>title<TAB>author<TAB>created<TAB>pub<TAB>version<TAB>own
    ROW=$(awk -F"$TAB" -v id="$GAME" '$1=="newgame" && $2==id{print; exit}' "$CLOUD/index.txt" 2>/dev/null)
    if [ -n "$ROW" ]; then
      SOURCE=$(printf '%s\n' "$ROW" | cut -f3)
      PUBLICATION=$(printf '%s\n' "$ROW" | cut -f7)
      case "$SOURCE" in ''|*[!a-z0-9_]*) exit 1 ;; esac
      case "$PUBLICATION" in ''|*[!a-z0-9_]*) exit 1 ;; esac
      [ "$GAME" = "community_$PUBLICATION" ] && [ "${#PUBLICATION}" = 24 ] || exit 1
      DIR="$DIR/$SOURCE"
      TITLE=$(printf '%s\n' "$ROW" | cut -f4)
      OWN=$(printf '%s\n' "$ROW" | cut -f9)
      KIND=game
      [ -f "$CLOUD/rating.pending" ] && exit 1
    fi
  fi
fi
[ -f "$DIR/main.lua" ] || exit 1
set --
case "$LEVEL" in level=*[!a-z0-9_-]*) ;; level=?*) set -- --arg "$LEVEL" --arg skip=1 ;; esac
START=$(cut -d. -f1 /proc/uptime)
printf '%s\n' "$GAME" > "$CLOUD/playing"
${DGRUN:-./dgrun} "$DIR" --device "$DEVICE" "$@"
RESULT=$?
rm -f "$CLOUD/playing"
if [ -n "$PUBLICATION" ] && [ "$RESULT" = 0 ]; then
  END=$(cut -d. -f1 /proc/uptime)
  PLAY_SECONDS=$((END - START)); [ "$PLAY_SECONDS" -lt 0 ] && PLAY_SECONDS=0; [ "$PLAY_SECONDS" -gt 86400 ] && PLAY_SECONDS=86400
  SESSION=$(od -An -N16 -tx1 /dev/urandom | tr -d ' \n')
  mkdir -p "$CLOUD/outbox"
  if [ "$OWN" = 1 ]; then
    printf 'session=%s&publication=%s&seconds=%s&score=0' "$SESSION" "$PUBLICATION" "$PLAY_SECONDS" > "$CLOUD/outbox/$SESSION.tmp"
    mv -f "$CLOUD/outbox/$SESSION.tmp" "$CLOUD/outbox/$SESSION.req"
  else
    # Line 5 (level|game) only chooses the question in the shell; dg.cloud_rate reads lines 1-4.
    printf '%s\n%s\n%s\n%s\n%s\n' "$SESSION" "$PUBLICATION" "$PLAY_SECONDS" "$TITLE" "$KIND" > "$CLOUD/rating.pending.tmp"
    mv -f "$CLOUD/rating.pending.tmp" "$CLOUD/rating.pending"
  fi
fi
exit "$RESULT"

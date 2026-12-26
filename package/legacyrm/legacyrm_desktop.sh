#!/bin/bash
# legacyrm_desktop.sh install|remove|status|retry|run|power-limit WATTS|power-limit default|set SETTING on|off
# Draws the macOS desktop on a Maxwell / Pascal card that has no screen of its own (a Tesla in a virtual machine whose
# display NMGopFB drives: boot-args nvaccel=1 nmhybrid=1). NVRMLegacy starts NVIDIA's old resource manager and holds the
# window server back (debug.nvrml_hold=1) while "run" (a LaunchDaemon, at every start) switches NVAccel's display path on,
# so the first login window is already drawn by the card.
# Without that hold (boot-arg nvrmlearly=0) the first login window has started the resource manager itself, and "run"
# restarts it once. It never restarts the login window while somebody is logged in (it waits for the logout then), and stops trying after two starts in a row that did not
# end with a working login window; "retry" (or a new install) clears that.
set -u
PATH=/usr/bin:/bin:/usr/sbin:/sbin; export PATH
R=${NULLMOTH_DESKTOP_ROOT:-}                  # a test points this at a scratch folder that stands for /
DIR=$R/Library/NullMoth/legacyrm
SELF=/Library/NullMoth/legacyrm/legacyrm_desktop.sh   # what the plist names, whatever $R is
TRIES=$DIR/desktop-tries
NOBOOST=$DIR/boost-off                       # there: the card stays at its rated clock, set again at every start
POWER=$DIR/power-limit                       # in W; the card itself forgets its limit at a restart
LABEL=com.nullmoth.legacyrm-desktop
PLIST=$R/Library/LaunchDaemons/$LABEL.plist
WAIT=${NULLMOTH_DESKTOP_WAIT:-150}            # seconds to wait for the card
say() { echo "legacyrm-desktop: $*"; logger -t legacyrm-desktop "$*" 2>/dev/null || :; }
rd() { sysctl -n "debug.$1" 2>/dev/null; }
wr() { sysctl -w "debug.$1" >/dev/null 2>&1; }
logged_in() { [ "$(stat -f %Su "$R/dev/console" 2>/dev/null)" != root ] || pgrep -x Dock >/dev/null; }

release() { [ "$(rd nvrml_hold)" = 1 ] && wr nvrml_hold=0; }

# frames with a picture so far
pictures() { local f b; f=$(rd nvaccel_iop_ok); b=$(rd nvaccel_iop_blank); echo $((${f:-0} - ${b:-0})); }

# the kept power limit, if there is one. The bridge refuses what the card does not allow
keep_power() {
  local w; w=$(cat "$POWER" 2>/dev/null) || return 0
  case $w in ''|*[!0-9]*|??????*) say "$POWER holds no number of watts; ignored"; return 0;; esac
  wr nvrml_power_limit=$((10#$w * 1000)); [ "$(rd nvrml_power_limit)" = $((10#$w * 1000)) ] && say "power limit $w W" || say "the card did not take the power limit of $w W"
}

set_power() {
  local w=$1 def
  def=$(rd nvrml_status | tr ' ' '\n' | sed -n 's/^mwdef=//p')
  [ -n "$def" ] && [ -n "$(rd nvrml_power_limit)" ] || { echo "The power limit of this card cannot be changed." >&2; return 1; }
  [ "$w" = default ] && w=$((def / 1000))
  case $w in ''|*[!0-9]*|??????*) echo "The power limit must be a number of watts." >&2; return 1;; esac
  w=$((10#$w))
  wr nvrml_power_limit=$((w * 1000)); [ "$(rd nvrml_power_limit)" = $((w * 1000)) ] || { echo "The card did not accept a power limit of $w W." >&2; return 1; }
  if [ $((w * 1000)) = "$def" ]; then rm -f "$POWER"
  else echo "$w" > "$POWER.new" && chmod 644 "$POWER.new" && mv -f "$POWER.new" "$POWER" || { echo "The power limit is set, but could not be kept for the next start." >&2; return 1; }; fi
  echo "$w W"
}

set_boost() {
  local v
  case $1 in on) v=1;; off) v=0;; *) echo "A setting is either on or off." >&2; return 1;; esac
  wr nvrml_boost=$v; [ "$(rd nvrml_boost)" = $v ] || { echo "The card did not accept the change." >&2; return 1; }
  if [ $v = 1 ]; then rm -f "$NOBOOST"; else : > "$NOBOOST"; fi || { echo "The change is made, but could not be kept for the next start." >&2; return 1; }
  echo "boost $1"
}

# the switches of the control app. The video codecs read VIDEO in every program that starts; a line there leaves one out
VIDEO=$R/usr/local/etc/nvencvt.conf
KNOBS=$R/Library/GPUBundles/nvmtl/nvrm610.conf
KNOBS_START='# --- my settings, kept on update ---'; KNOBS_END='# --- end my settings ---'

# the automatic frame rate limit: one line in the user's own block of the graphics driver's settings, off without it
set_frame_limit() {
  local from=$KNOBS
  case $1 in on|off) ;; *) echo "A setting is either on or off." >&2; return 1;; esac
  [ -e "$KNOBS" ] || from=/dev/null
  awk -v on="$1" -v a="$KNOBS_START" -v z="$KNOBS_END" '
    /^[ \t]*NVMTL_FPS_ADAPT[ \t]*=/ { next }
    $0 == z && on == "on" && !done { print "NVMTL_FPS_ADAPT=1"; done = 1 }
    { print }
    END { if (on == "on" && !done) { print a; print "NVMTL_FPS_ADAPT=1"; print z } }' "$from" > "$KNOBS.new" && chmod 644 "$KNOBS.new" && mv -f "$KNOBS.new" "$KNOBS" ||
    { echo "The setting could not be saved in $KNOBS." >&2; return 1; }
  [ -n "$R" ] || chown root:wheel "$KNOBS"
  echo "frame_limit $1"
}

set_switch() {
  local name on=$2
  [ "$1" = boost ] && { set_boost "$on"; return; }
  [ "$1" = frame_limit ] && { set_frame_limit "$on"; return; }
  case $1 in h264_encoder) name=NVENCVT_NO_H264;; hevc_encoder) name=NVENCVT_NO_HEVC;; video_decoder) name=NVENCVT_NO_DEC;; *) echo "There is no setting called $1." >&2; return 1;; esac
  case $on in on|off) ;; *) echo "A setting is either on or off." >&2; return 1;; esac
  mkdir -p "$(dirname "$VIDEO")" && { [ ! -e "$VIDEO" ] || grep -v "^$name=" "$VIDEO"; [ "$on" = on ] || echo "$name=1"; } > "$VIDEO.new" && chmod 644 "$VIDEO.new" && mv -f "$VIDEO.new" "$VIDEO" ||
    { echo "The setting could not be saved in $VIDEO." >&2; return 1; }
  [ -n "$R" ] || chown root:wheel "$VIDEO"
  echo "$1 $on"
}

# a sleep that a signal ends at once
nap() { sleep "$1" & wait $!; }

# A restart or shutdown during settle: a start that already showed a picture is a good one, or two quick restarts in a row
# would switch the card off. macOS ends the login window before this script, so it goes by what settle saw last. Without a
# picture the start keeps counting as failed.
seen=0
cut_short() {
  # on a busy start one round of settle takes seconds, so the picture may have come after its last look
  [ "${crashed:-0}" = 0 ] && [ "$(pictures)" -gt 0 ] && seen=1
  if [ "$seen" = 1 ]; then echo 0 > "$TRIES"; sync; say "shut down while checking, after a picture on the screen; counted as working"
  else say "shut down while checking, before a picture; counted as failed"; fi
  exit 0
}

# waits for a login window that keeps its process and shows a picture; then this start counts as good. Frames alone do not
# count: nvaccel_iop_blank has the ones that were a single colour, and a black screen consists of those
settle() {
  local ws='' now frames blank i=0 crashed=0 awake
  trap cut_short TERM
  # A screen that goes to sleep before its first picture shows none, and a working start counted as failed.
  caffeinate -d -u -t 130 2>/dev/null & awake=$!
  # 23 rounds, and up to 120 while the same login window lives without a picture: after a driver update every shader is
  # translated again before the first one, which took longer than 23 s and counted a working start as failed
  while [ $i -lt 23 ] || { [ $i -lt 120 ] && [ $crashed = 0 ] && [ -n "$ws" ] && [ "$(pictures)" -le 0 ] && ! { [ "$1" = restarted ] && logged_in; }; }; do
    nap 1; i=$((i + 1)); now=$(pgrep -x -u _windowserver WindowServer)
    [ -n "$now" ] || continue                   # gone: a crash (another one follows) or the end of a shutdown
    [ -z "$ws" ] || [ "$now" = "$ws" ] || [ $i -le 8 ] || { crashed=1; seen=0; }
    ws=$now
    [ $crashed = 0 ] && [ "$(pictures)" -gt 0 ] && seen=1
  done
  frames=$(pictures); blank=$(rd nvaccel_iop_blank)
  kill "$awake" 2>/dev/null
  if [ $crashed = 0 ] && [ -n "$ws" ] && [ "$(pgrep -x -u _windowserver WindowServer)" = "$ws" ] && [ "$frames" -gt 0 ]; then
    echo 0 > "$TRIES"; say "the card draws the desktop ($frames frames with a picture so far)"
  elif [ "$1" = restarted ] && logged_in; then echo 0 > "$TRIES"; say "somebody logged in while this was checking; counted as working"
  else say "the login window did not settle (process ${ws:-none}, frames with a picture $frames of $((frames + ${blank:-0}))); attempt $((tries + 1)) of 2"; fi
}

run() {
  local tries i fb iop agdc held=0
  trap release EXIT
  tries=$(cat "$TRIES" 2>/dev/null); case $tries in ''|*[!0-9]*) tries=0;; esac
  if [ "$tries" -ge 2 ]; then say "off: the last $tries starts did not end with a working login window (run '$SELF retry' to try again)"
    i=0; while [ "$(rd nvrml_hold)" != 1 ] && [ $i -lt 20 ]; do i=$((i + 1)); sleep 1; done   # let go as soon as it holds
    return 0
  fi
  i=0; while [ "$(rd nmhybrid)" != 1 ]; do      # present once NVAccel runs, which waits for the card itself
    i=$((i + 1)); [ $i -le "$WAIT" ] || { say "NVAccel did not start with nmhybrid=1 within $WAIT s; nothing changed"; return 0; }
    sleep 1
  done
  keep_power
  [ ! -e "$NOBOOST" ] || wr nvrml_boost=0
  [ "$(rd nvrml_hold)" = 1 ] && held=1
  if [ $held = 0 ] && logged_in; then
    say "somebody logged in before the card was ready; the card takes over at the next logout"
    # the pause lets a logout that is part of a shutdown end this script before it does anything
    while logged_in; do sleep 5; logged_in || sleep 15; done
  fi
  # the first write registers the screen and the second opens its memory, so level 1 is written before level 4
  i=0; while :; do wr nvaccelfb=1; fb=$(rd nvaccelfb); [ "$fb" = 1 ] && break
    i=$((i + 1)); [ $i -lt 15 ] || { say "NVAccel did not take the screen; nothing changed"; return 0; }; sleep 1; done
  wr nvaccelfb=4; wr nvrmfb_agdc_k5=1; wr nvrmfb_agdc=1
  agdc=0; for i in 1 2 3 4 5 6 7 8 9 10; do agdc=$(rd nvrmfb_agdc); [ "$agdc" = 1 ] && break; sleep 1; done
  [ "$agdc" = 1 ] || { say "the display control object did not start ($agdc); the login window stays as it is"; return 0; }
  wr nvaccel_iop=1; iop=$(rd nvaccel_iop)
  [ "$iop" = 1 ] || { say "the display path did not open; the login window stays as it is"; return 0; }
  echo $((tries + 1)) > "$TRIES" && sync || { say "cannot write $TRIES; not restarting the login window without it"; return 0; }
  if [ "$(rd nvrml_hold)" = 1 ]; then release; settle first; return 0; fi
  if logged_in; then echo "$tries" > "$TRIES"; say "somebody logged in meanwhile; not touching the desktop"; return 0; fi
  killall -9 WindowServer 2>/dev/null           # a plain TERM is ignored
  settle restarted
}

[ "${1:-}" = status ] || [ -n "$R" ] || [ "$(id -u)" = 0 ] || { echo "run with sudo" >&2; exit 1; }
case ${1:-} in
  run) run;;
  retry) echo 0 > "$TRIES" && say "will try again at the next start";;
  power-limit) set_power "${2:-}";;
  set) set_switch "${2:-}" "${3:-}";;
  status) [ -e "$PLIST" ] && echo "installed" || echo "not installed"
    echo "screen $(rd nvaccelfb) control $(rd nvrmfb_agdc) path $(rd nvaccel_iop) frames $(rd nvaccel_iop_ok) blank $(rd nvaccel_iop_blank)";;
  install)
    mkdir -p "$DIR" && cp "$0" "$DIR/.desktop.new" && chmod 755 "$DIR/.desktop.new" && mv -f "$DIR/.desktop.new" "$DIR/legacyrm_desktop.sh" || exit 1
    [ -n "$R" ] || chown root:wheel "$DIR" "$DIR/legacyrm_desktop.sh" || exit 1
    echo 0 > "$TRIES"
    cat > "$PLIST" <<P || exit 1
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>Label</key><string>$LABEL</string>
<key>ProgramArguments</key><array><string>/bin/bash</string><string>$SELF</string><string>run</string></array>
<key>RunAtLoad</key><true/>
</dict></plist>
P
    chmod 644 "$PLIST"; [ -n "$R" ] || chown root:wheel "$PLIST"
    echo "installed; it runs at the next start";;
  remove) launchctl bootout "system/$LABEL" 2>/dev/null
    rm -f "$PLIST" "$TRIES" "$POWER" "$NOBOOST" "$DIR/legacyrm_desktop.sh"; echo "removed";;
  *) echo "usage: legacyrm_desktop.sh install|remove|status|retry|run|power-limit WATTS|set SETTING on|off" >&2; exit 2;;
esac

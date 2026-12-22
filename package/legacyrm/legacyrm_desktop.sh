#!/bin/bash
# legacyrm_desktop.sh install|remove|status|retry|run
# Draws the macOS desktop on a Maxwell / Pascal card that has no screen of its own (a Tesla in a virtual machine whose
# display NMGopFB drives: boot-args nvaccel=1 nmhybrid=1). NVIDIA's old resource manager starts only when the login window
# opens its framebuffers, so the first login window of a boot is always drawn without the card. "run" (a LaunchDaemon, at
# every start) waits for the card, switches NVAccel's display path on and restarts the login window once.
# It never restarts the login window while somebody is logged in (it waits for the logout then), and stops trying after two starts in a row that did not
# end with a working login window; "retry" (or a new install) clears that.
set -u
PATH=/usr/bin:/bin:/usr/sbin:/sbin; export PATH
R=${NULLMOTH_DESKTOP_ROOT:-}                  # a test points this at a scratch folder that stands for /
DIR=$R/Library/NullMoth/legacyrm
SELF=/Library/NullMoth/legacyrm/legacyrm_desktop.sh   # what the plist names, whatever $R is
TRIES=$DIR/desktop-tries
LABEL=com.nullmoth.legacyrm-desktop
PLIST=$R/Library/LaunchDaemons/$LABEL.plist
WAIT=${NULLMOTH_DESKTOP_WAIT:-150}            # seconds to wait for the card
say() { echo "legacyrm-desktop: $*"; logger -t legacyrm-desktop "$*" 2>/dev/null || :; }
rd() { sysctl -n "debug.$1" 2>/dev/null; }
wr() { sysctl -w "debug.$1" >/dev/null 2>&1; }
logged_in() { [ "$(stat -f %Su "$R/dev/console" 2>/dev/null)" != root ] || pgrep -x Dock >/dev/null; }

run() {
  local tries i fb iop agdc ws frames
  tries=$(cat "$TRIES" 2>/dev/null); case $tries in ''|*[!0-9]*) tries=0;; esac
  if [ "$tries" -ge 2 ]; then say "off: the last $tries starts did not end with a working login window (run '$SELF retry' to try again)"; return 0; fi
  i=0; while [ "$(rd nmhybrid)" != 1 ]; do      # present once NVAccel runs, which waits for the card itself
    i=$((i + 1)); [ $i -le "$WAIT" ] || { say "NVAccel did not start with nmhybrid=1 within $WAIT s; nothing changed"; return 0; }
    sleep 1
  done
  if logged_in; then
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
  if logged_in; then echo "$tries" > "$TRIES"; say "somebody logged in meanwhile; not touching the desktop"; return 0; fi
  killall -9 WindowServer 2>/dev/null           # a plain TERM is ignored
  sleep 8; ws=$(pgrep -x WindowServer)
  sleep 15; frames=$(rd nvaccel_iop_ok_h4)
  if [ -n "$ws" ] && [ "$(pgrep -x WindowServer)" = "$ws" ] && [ "${frames:-0}" -gt 0 ]; then
    echo 0 > "$TRIES"; say "the card draws the desktop ($frames frames so far)"
  elif logged_in; then echo 0 > "$TRIES"; say "somebody logged in while this was checking; counted as working"
  else say "the login window did not settle (process ${ws:-none}, frames ${frames:-0}); attempt $((tries + 1)) of 2"; fi
}

[ "${1:-}" = status ] || [ -n "$R" ] || [ "$(id -u)" = 0 ] || { echo "run with sudo" >&2; exit 1; }
case ${1:-} in
  run) run;;
  retry) echo 0 > "$TRIES" && say "will try again at the next start";;
  status) [ -e "$PLIST" ] && echo "installed" || echo "not installed"
    echo "screen $(rd nvaccelfb) control $(rd nvrmfb_agdc) path $(rd nvaccel_iop) frames $(rd nvaccel_iop_ok_h4)";;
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
    rm -f "$PLIST" "$TRIES" "$DIR/legacyrm_desktop.sh"; echo "removed";;
  *) echo "usage: legacyrm_desktop.sh install|remove|status|retry|run" >&2; exit 2;;
esac

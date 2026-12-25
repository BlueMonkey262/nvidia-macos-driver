#!/bin/bash
# volta_settings.sh install|remove|run|power-limit WATTS|power-limit default|set SETTING on|off
# The settings of the control app for a card on the closed 580 core. The card forgets its power limit and its boost setting when it
# starts, so they are kept here and "run" (a LaunchDaemon, at every start) sets them again.
set -u
PATH=/usr/bin:/bin:/usr/sbin:/sbin; export PATH
R=${NULLMOTH_SETTINGS_ROOT:-}                # a test points this at a scratch folder that stands for /
DIR=$R/Library/NullMoth/volta
SELF=/Library/NullMoth/volta/volta_settings.sh
CARD=${NULLMOTH_SETTINGS_CARD:-$DIR/gpu-status}
POWER=$DIR/power-limit                       # in W
NOBOOST=$DIR/boost-off                       # there: the card stays at its rated clock
VIDEO=$R/usr/local/etc/nvencvt.conf          # the video codecs read it in every program that starts; a line there leaves one out
LABEL=com.nullmoth.volta-settings
PLIST=$R/Library/LaunchDaemons/$LABEL.plist
say() { echo "volta-settings: $*"; logger -t volta-settings "$*" 2>/dev/null || :; }
not_kept() { echo "The change is made, but could not be kept for the next start." >&2; return 1; }

set_power() {
  local is
  is=$("$CARD" --power-limit "${1:-none}") || return 1
  case $is in *default*) rm -f "$POWER";; *) echo "$1" > "$POWER.new" && chmod 644 "$POWER.new" && mv -f "$POWER.new" "$POWER";; esac || { not_kept; return 1; }
  echo "$is"
}

set_switch() {
  local name on=${2:-}
  case $on in on|off) ;; *) echo "A setting is either on or off." >&2; return 1;; esac
  case ${1:-} in
    boost) "$CARD" --boost "$on" || return 1
      if [ "$on" = on ]; then rm -f "$NOBOOST"; else : > "$NOBOOST"; fi || not_kept
      return;;
    h264_encoder) name=NVENCVT_NO_H264;; hevc_encoder) name=NVENCVT_NO_HEVC;; video_decoder) name=NVENCVT_NO_DEC;;
    *) echo "There is no setting called ${1:-}." >&2; return 1;;
  esac
  mkdir -p "$(dirname "$VIDEO")" && { [ ! -e "$VIDEO" ] || grep -v "^$name=" "$VIDEO"; [ "$on" = on ] || echo "$name=1"; } > "$VIDEO.new" && chmod 644 "$VIDEO.new" && mv -f "$VIDEO.new" "$VIDEO" ||
    { echo "The setting could not be saved in $VIDEO." >&2; return 1; }
  [ -n "$R" ] || chown root:wheel "$VIDEO"
  echo "$1 $on"
}

run() {
  local i=0 w
  [ -e "$POWER" ] || [ -e "$NOBOOST" ] || return 0
  until "$CARD" >/dev/null 2>&1; do i=$((i + 1)); [ $i -lt 60 ] || { say "the card did not start; nothing set"; return 0; }; sleep 2; done
  if [ -e "$POWER" ]; then w=$(cat "$POWER"); say "power limit: $("$CARD" --power-limit "$w" 2>&1)"; fi
  [ ! -e "$NOBOOST" ] || say "$("$CARD" --boost off 2>&1)"
}

[ -n "$R" ] || [ "$(id -u)" = 0 ] || { echo "run with sudo" >&2; exit 1; }
case ${1:-} in
  run) run;;
  power-limit) set_power "${2:-}";;
  set) set_switch "${2:-}" "${3:-}";;
  install)
    mkdir -p "$DIR" "$(dirname "$PLIST")" && cp "$0" "$DIR/.settings.new" && chmod 755 "$DIR/.settings.new" && mv -f "$DIR/.settings.new" "$DIR/volta_settings.sh" || exit 1
    cat > "$PLIST" <<P || exit 1
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>Label</key><string>$LABEL</string>
<key>ProgramArguments</key><array><string>/bin/bash</string><string>$SELF</string><string>run</string></array>
<key>RunAtLoad</key><true/>
</dict></plist>
P
    chmod 644 "$PLIST"; [ -n "$R" ] || chown root:wheel "$PLIST" "$DIR/volta_settings.sh"
    echo "installed; it runs at every start";;
  remove) [ -n "$R" ] || launchctl bootout "system/$LABEL" 2>/dev/null
    rm -f "$PLIST" "$POWER" "$NOBOOST" "$DIR/volta_settings.sh"; echo "removed";;
  *) echo "usage: volta_settings.sh install|remove|run|power-limit WATTS|set SETTING on|off" >&2; exit 2;;
esac

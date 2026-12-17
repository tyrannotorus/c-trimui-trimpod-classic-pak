#!/bin/sh
# USB file transfer: share the SD card over MTP (umtprd), beside adb when adbd is
# up.  Trimpod runs "start"/"stop" on the USB power edge (power-target.c), so
# umtprd never runs on battery; launch.sh runs "stop" on exit.  Uses the system's
# gadget (TrimUI, BaseOS) and restores it after, or builds one where there is
# none (stock Anbernic OS).  Any failure puts USB back as it was: MTP either
# works or never shows.  Overlapping edges queue on the lock.
G="$MTP_GADGET"
C="$G/configs/c.1"
BIN="$(dirname "$0")/trimpod"
FFS=/dev/usb-ffs/mtp
S=/tmp/trimpod-mtp                       # pid, config, the gadget to restore
[ -n "$G" ] && [ -x "$BIN/umtprd" ] || exit 0
exec 9> /tmp/trimpod-mtp.lock
flock 9

# Unlinking a function is what unbinds the UDC on tg5040 (an empty UDC write is
# ignored there); h700 also unbinds by itself when USB power goes.
unlink_all() {
  for l in "$C"/*; do [ -L "$l" ] && rm -f "$l"; done
}

# echo, not "head > UDC": BaseOS's BusyBox head leaves the gadget unbound
# without an error, so check that the UDC really took it.
bind() {
  echo "$(ls /sys/class/udc | head -n 1)" > "$G/UDC" 2>/dev/null
  [ -n "$(cat "$G/UDC")" ]
}

# Undo whatever start did (all of it, or the part before a failure).
stop() {
  [ -d "$S" ] || return 0
  unlink_all
  pid=$(cat "$S/pid" 2>/dev/null)
  kill "$pid" 2>/dev/null
  i=0
  while kill -0 "$pid" 2>/dev/null && [ $i -lt 20 ]; do sleep 0.1; i=$((i + 1)); done
  umount "$FFS" 2>/dev/null
  rmdir "$FFS" "$G/functions/ffs.mtp" 2>/dev/null
  if [ -f "$S/made" ]; then
    rmdir "$C/strings/0x409" "$C" "$G/strings/0x409" "$G" 2>/dev/null
  else
    cat "$S/product" > "$G/strings/0x409/product" 2>/dev/null
    while read -r link func; do
      ln -s "$G/functions/$func" "$C/$link"
    done < "$S/links"
    [ -s "$S/links" ] && bind              # the system's adb
  fi
  rm -rf "$S"
}

start() {
  [ -f "$S/pid" ] && kill -0 "$(cat "$S/pid")" 2>/dev/null && return 0
  stop                                    # clear any leftovers of a dead run
  mkdir -p "$S"
  if [ -d "$G" ]; then
    cat "$G/strings/0x409/product" > "$S/product" 2>/dev/null
    for l in "$C"/*; do
      [ -L "$l" ] && echo "${l##*/} $(basename "$(readlink "$l")")"
    done > "$S/links"
    unlink_all
  else
    # Android's configfs patch (android0) handles one gadget: never add a second.
    ls "${G%/*}" 2>/dev/null | grep -q . && { rm -rf "$S"; return 0; }
    [ -d "${G%/*}" ] || mount -t configfs none /sys/kernel/config
    : > "$S/made"
    mkdir -p "$G/strings/0x409" "$C/strings/0x409" 2>/dev/null || { stop; return 0; }
    echo 0x1d6b > "$G/idVendor"           # Linux Foundation composite gadget
    echo 0x0104 > "$G/idProduct"
    echo "$MTP_MANUFACTURER" > "$G/strings/0x409/manufacturer"
    echo Trimpod > "$G/strings/0x409/serialnumber"
    echo MTP > "$C/strings/0x409/configuration"
  fi
  name=$(cat "$BIN/device_name.txt" 2>/dev/null)   # Settings > About > Device Name
  case "$name" in *[!\ ]*) ;; *) name="Trimpod Classic" ;; esac   # none or blank
  echo "$name" > "$G/strings/0x409/product"
  mkdir -p "$G/functions/ffs.mtp" "$FFS"
  mount -t functionfs mtp "$FFS"
  ln -s "$G/functions/ffs.mtp" "$C/ffs.mtp"
  [ -e /dev/usb-ffs/adb/ep1 ] && [ -d "$G/functions/ffs.adb" ] &&
    ln -s "$G/functions/ffs.adb" "$C/ffs.adb"
  { cat "$BIN/umtprd.conf"
    echo "manufacturer \"$MTP_MANUFACTURER\""
    echo "product \"$name\""; } > "$S/umtprd.conf"
  "$BIN/umtprd" -conf "$S/umtprd.conf" > /tmp/umtprd.log 2>&1 9>&- &
  echo $! > "$S/pid"
  # The UDC takes the gadget only once umtprd has written its descriptors.
  i=0
  while [ ! -e "$FFS/ep1" ] && [ $i -lt 20 ]; do sleep 0.1; i=$((i + 1)); done
  [ -e "$FFS/ep1" ] && bind && return 0
  stop                                    # umtprd or the bind failed
}

case "$1" in
  start) start ;;
  stop) stop ;;
esac

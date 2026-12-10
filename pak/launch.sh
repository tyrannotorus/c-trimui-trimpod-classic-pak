#!/bin/sh
# Trimpod — Rockbox-based music player for NextUI (TrimUI Brick, Anbernic H700).
# Launches our independently-built Rockbox SDL app with the 1ST_GEN_REMIX theme.
PAK_DIR="$(dirname "$0")"
RBDIR="$PAK_DIR/trimpod"
RBDIR_BIND="/tmp/trimpod"
cd "$PAK_DIR" || exit 1

# Rockbox stores its config/playlists under HOME; keep it on the SD card.
HOME="$USERDATA_PATH"

# Per-device sysfs paths (battery/backlight); the app sizes itself to the panel.
if [ "$PLATFORM" = "tg5040" ]; then
  if [ "$DEVICE" = "brick" ]; then
    RBDEVICE="TUI-Brick"; . "$RBDIR/systems/tui-brick.sys"
  else
    RBDEVICE="TUI-SmartPro"; . "$RBDIR/systems/tui-spoon.sys"
  fi
elif [ "$PLATFORM" = "h700" ]; then
  RBDEVICE="H700"; . "$RBDIR/systems/h700.sys"
elif [ "$PLATFORM" = "my355" ]; then
  RBDEVICE="Miyoo-Flip"; . "$RBDIR/systems/my355.sys"
else
  RBDEVICE="fallback"; . "$RBDIR/systems/fallback.sys"
fi

# The app's data dir is built as /tmp/trimpod, so bind our pak data there.
if [ ! -f "$RBDIR_BIND/rockbox" ]; then
  mkdir -p "$RBDIR_BIND"
  mount --bind "$RBDIR" "$RBDIR_BIND"
fi

# Rewrite bundled theme cfgs from the canonical /.rockbox to the live bind path.
for theme in "$RBDIR"/themes/*.cfg; do
  [ -f "$theme" ] && sed -i 's#/\.rockbox#/tmp/trimpod#g' "$theme"
done

# --- CPU frequency (runtime-only; restored on exit) --------------------------
# Trimpod owns the CPU Frequency policy IN THE APP (Settings -> Power -> CPU):
# power-target.c is the single source that defines/persists (trimpod/cpu_freq.txt)
# and applies the choice -- at startup and on a live menu change. Here we only
# snapshot the system's original cpufreq state so we can restore it on exit
# (below), so whatever the app sets is never left on the device permanently.
CPUP=/sys/devices/system/cpu/cpufreq/policy0
if [ -d "$CPUP" ]; then
  TRIMPOD_OLD_GOV=$(cat "$CPUP/scaling_governor" 2>/dev/null)
  TRIMPOD_OLD_MIN=$(cat "$CPUP/scaling_min_freq" 2>/dev/null)
  TRIMPOD_OLD_MAX=$(cat "$CPUP/scaling_max_freq" 2>/dev/null)
fi

unset SDL_HQ_SCALER SDL_BLITTER_DISABLED
# h700: NextUI sets SDL_ROTATION for the portrait-panel RG28XX.
[ "$PLATFORM" = "h700" ] || unset SDL_ROTATION

# Input: the app reads the gamepad (and volume rocker) directly through SDL's
# joystick layer and the power key as an SDL keyboard scancode -- the same way
# NextUI does -- so there is no gptokeyb2 shim to start here.

# Side switch = input lock only. Freeze NextUI's keymon (it buzzes/dims/mutes on
# that switch) while we run; thaw on exit. Fallback (tg5040): blank MutedVolume
# @ byte 56 -- on h700 that byte is a display-calibration gain.
KEYMON_PIDS="$(pidof keymon.elf 2>/dev/null)"
SHM=/dev/shm/SharedSettings
if [ -f "$SHM" ] && [ "$PLATFORM" = "tg5040" ]; then
  dd if="$SHM" bs=1 skip=56 count=4 of=/tmp/trimpod_muted_vol 2>/dev/null
  printf '\273\377\377\377' | dd of="$SHM" bs=1 seek=56 count=4 conv=notrunc 2>/dev/null
fi
[ -n "$KEYMON_PIDS" ] && kill -STOP $KEYMON_PIDS 2>/dev/null

# Audio: 'DAC volume' 160/255 is NextUI's own ceiling (libmsettings SetRawVolume
# never exceeds it), so matching it can't over-drive the little speaker.
# 'digital volume' is owned by the app while it runs -- trimpod-alsa.c writes
# it on every volume change, so its loudest end ($DIGITAL_VOLUME_LOUDEST: tg5040
# 0, h700 63) here is just the baseline.  'Soft Volume Master' is the OS softvol
# stage, which attenuates in SOFTWARE and would re-create the quiet-passage
# gating, so pin it wide open.
# h700 has neither; its baseline is 'lineout volume' at NextUI's ceiling (the
# max) with the 'SPK'/'LINEOUT' switches on, which NextUI turns off at volume 0.
# All are snapshotted and restored on exit.
TRIMPOD_DV="$(amixer sget 'digital volume' 2>/dev/null | sed -n 's/.*Mono: \([0-9][0-9]*\).*/\1/p')"
if [ "$PLATFORM" = "h700" ]; then
  TRIMPOD_LO="$(amixer sget 'lineout volume' 2>/dev/null | sed -n 's/.*Mono: \([0-9][0-9]*\).*/\1/p')"
  TRIMPOD_SPK="$(amixer sget 'SPK' 2>/dev/null | sed -n 's/.*Mono: Playback \[\(o[nf]*\)\].*/\1/p')"
  TRIMPOD_LOSW="$(amixer sget 'LINEOUT' 2>/dev/null | sed -n 's/.*Mono: Playback \[\(o[nf]*\)\].*/\1/p')"
fi
TRIMPOD_DAC="$(amixer sget 'DAC volume' 2>/dev/null | sed -n 's/.*Front Left: \([0-9][0-9]*\).*/\1/p')"
TRIMPOD_SV="$(amixer sget 'Soft Volume Master' 2>/dev/null | sed -n 's/.*Front Left: \([0-9][0-9]*\).*/\1/p')"
[ -n "$TRIMPOD_DV" ]  && amixer -q sset 'digital volume' "${DIGITAL_VOLUME_LOUDEST:-0}" 2>/dev/null
[ -n "$TRIMPOD_DAC" ] && amixer -q sset 'DAC volume'     160 2>/dev/null
[ -n "$TRIMPOD_SV" ]  && amixer -q sset 'Soft Volume Master' 255 2>/dev/null
[ -n "$TRIMPOD_LO" ]  && amixer -q sset 'lineout volume' 100% 2>/dev/null
[ -n "$TRIMPOD_SPK" ] && amixer -q sset 'SPK' on 2>/dev/null
[ -n "$TRIMPOD_LOSW" ] && amixer -q sset 'LINEOUT' on 2>/dev/null
# Bluetooth needs nothing here: trimpod-alsa.c drives the device's own A2DP
# volume, so the level the user leaves is the level the system keeps.
# NextUI at volume 0 (or side-switch mute) ALSO latches the speaker driver's
# hard mute (/sys/class/speaker/mute), which survives into our session and
# silences Trimpod regardless of its own volume.  Unmute for the session and
# restore the user's NextUI state on exit.
SPK_MUTE=/sys/class/speaker/mute
TRIMPOD_SPK_MUTE="$(cat "$SPK_MUTE" 2>/dev/null)"
[ -n "$TRIMPOD_SPK_MUTE" ] && echo 0 > "$SPK_MUTE" 2>/dev/null

# USB file transfer: the app runs mtp.sh start/stop as USB power comes and goes,
# so a connected computer sees the SD card over MTP; exit runs stop.
[ -n "$MTP_GADGET" ] && export MTP_SCRIPT="$(pwd)/mtp.sh"

# ALL teardown lives here so it runs on every catchable exit path -- a clean
# binary return, or INT/TERM/HUP (e.g. NextUI stopping the pak) -- not just the
# fall-through after the binary returns.  Idempotent and ordered: stop the app +
# input, restore NextUI's keymon/audio/CPU, then release the bind mount.  The
# bind mount in particular used to never be unmounted -> it leaked, surviving
# exit and stacking on aborted runs.  (SIGKILL is uncatchable; nothing can help
# that, but it's the only gap now.)
cleanup() {
  kill -9 "$(pidof trimpod)"   2>/dev/null
  [ -n "$KEYMON_PIDS" ] && kill -CONT $KEYMON_PIDS 2>/dev/null
  [ -f /tmp/trimpod_muted_vol ] && dd if=/tmp/trimpod_muted_vol of=/dev/shm/SharedSettings bs=1 seek=56 count=4 conv=notrunc 2>/dev/null
  [ -n "$TRIMPOD_DV" ] && amixer -q sset "digital volume" "$TRIMPOD_DV" 2>/dev/null
  [ -n "$TRIMPOD_DAC" ] && amixer -q sset "DAC volume" "$TRIMPOD_DAC" 2>/dev/null
  [ -n "$TRIMPOD_SV" ] && amixer -q sset "Soft Volume Master" "$TRIMPOD_SV" 2>/dev/null
  [ -n "$TRIMPOD_LO" ] && amixer -q sset "lineout volume" "$TRIMPOD_LO" 2>/dev/null
  [ -n "$TRIMPOD_SPK" ] && amixer -q sset "SPK" "$TRIMPOD_SPK" 2>/dev/null
  [ -n "$TRIMPOD_LOSW" ] && amixer -q sset "LINEOUT" "$TRIMPOD_LOSW" 2>/dev/null
  [ -n "$TRIMPOD_SPK_MUTE" ] && echo "$TRIMPOD_SPK_MUTE" > "$SPK_MUTE" 2>/dev/null
  [ -n "$MTP_SCRIPT" ] && sh "$MTP_SCRIPT" stop
  if [ -d "$CPUP" ] && [ -n "$TRIMPOD_OLD_GOV" ]; then
    echo 408000 > "$CPUP/scaling_min_freq"
    echo "$TRIMPOD_OLD_MAX" > "$CPUP/scaling_max_freq"
    echo "$TRIMPOD_OLD_MIN" > "$CPUP/scaling_min_freq"
    echo "$TRIMPOD_OLD_GOV" > "$CPUP/scaling_governor"
  fi
  # Re-enable the battery charger (AXP2202 reg 0x19 bit 1) on exit, in case the
  # in-app Charge Limit had disabled it -- guaranteed even on SIGKILL of the
  # binary, which the in-app code can't catch.  Skipped when the standalone
  # Battery Care daemon is running, since it owns the bit (the two never fight).
  BC_REGS="$PMIC_REGMAP"
  BC_PID=$(cat /tmp/battery-care-daemon.pid 2>/dev/null)
  if [ -f "$BC_REGS" ] && ! { [ -n "$BC_PID" ] && tr -d '\0' < "/proc/$BC_PID/cmdline" 2>/dev/null | grep -q battery-care-daemon; }; then
    bcval=$(grep '^19:' "$BC_REGS" 2>/dev/null | awk '{print $2}')
    [ -n "$bcval" ] && printf '19 %02x\n' "$(( 0x$bcval | 2 ))" > "$BC_REGS" 2>/dev/null
  fi
  # The app powers the panel off while dark; an exit from there must not hand
  # NextUI a dead screen.  "enable" is a no-op on a panel that is already on.
  if [ -n "$LCD_ON_COMMAND" ]; then
    echo "$LCD_ON_COMMAND" > "$SYSFS_BL_COMMAND" 2>/dev/null
    echo "$BL_NAME" > "$SYSFS_BL_NAME" 2>/dev/null
    echo 1 > "$SYSFS_BL_START" 2>/dev/null
  fi
  while mount 2>/dev/null | grep -q "$RBDIR_BIND"; do umount -l "$RBDIR_BIND" 2>/dev/null; done
  rmdir "$RBDIR_BIND" 2>/dev/null   # drop the empty mountpoint dir, not just the mount
  # tg5040: power off here (shutdown.sh); NextUI's poweroff_next reboots instead.
  if [ -f /tmp/poweroff ] && [ "$PLATFORM" = "tg5040" ] && [ -w /sys/class/axp/axp_reg ]; then
    rm -f /tmp/poweroff
    exec sh "$PAK_DIR/shutdown.sh"
  fi
}
trap cleanup EXIT
trap 'exit' INT TERM HUP

"$RBDIR/trimpod" > "$PAK_DIR/trimpod.log" 2>&1

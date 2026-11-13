#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# Does the picture come back after system sleep and after a USB reset? Shows colour bars with the
# fl2000.ko of this tree (or the module given), suspends the laptop and lets the RTC wake it, then
# resets the adapter with usbreset, which unbinds the driver and binds it again. After each step it
# asks what is on the monitor, and logs the DRM node (sleep keeps it), the stream rate and what the
# kernel said.
#
# From a TTY (Ctrl+Alt+F3), with the session saved, as it stops the display manager:
#
#   sudo bash scripts/hw-test/fl2000-pm-test.sh [module, by default the fl2000.ko of this tree]
#   sudo bash scripts/hw-test/fl2000-pm-test.sh /lib/modules/$(uname -r)/extra/fl2000.ko   # the installed one
#
# Nothing is installed: at the end the installed module is loaded again and the display manager
# started.

set -u
[ "$(id -u)" = 0 ] || { echo "run it with sudo"; exit 1; }

# Stopping the display manager kills whatever runs in the graphical session, this script included.
# sudo runs commands in a pty of its own, so tty(1) cannot tell: the cgroup of the caller can.
case "$(cat /proc/self/cgroup)" in
*/session-[0-9]*.scope) ;;
*)
	echo "run it from a TTY (Ctrl+Alt+F3): stopping gdm would kill this terminal"
	exit 1
	;;
esac

for tool in modetest usbreset rtcwake; do
	command -v "$tool" > /dev/null || { echo "$tool is missing"; exit 1; }
done

REPO=$(dirname "$(dirname "$(dirname "$(readlink -f "$0")")")")
LOG=$REPO/docs/logs/$(date +%F)_field-test-pm-$(date +%H_%M).log
FIFO=$(mktemp -u)
MT_OUT=$(mktemp)
START=$(date '+%Y-%m-%d %H:%M:%S')
QUESTION=0
ANSWER=
MT_PID=
KO=${1:-$REPO/fl2000.ko}

[ -f "$KO" ] || { echo "no $KO: run make first"; exit 1; }

restore() {
	exec 9>&-
	[ -n "$MT_PID" ] && kill "$MT_PID" 2>/dev/null
	rm -f "$FIFO" "$MT_OUT"
	rmmod fl2000 2>/dev/null
	modprobe fl2000
	systemctl start gdm
	echo "installed module and gdm are back; log in $LOG"
}
trap restore EXIT

exec > >(tee "$LOG") 2>&1

ask() {
	QUESTION=$((QUESTION + 1))
	ANSWER=
	echo "  If the monitor is black, first check that it is on the adapter's input (its input button)."
	read -r -n 1 -t 120 -p "  question $QUESTION, $1? c = colour bars, i = bars only after the monitor's input button, b = black on the right input, g = garbled, n = no signal: " ANSWER < /dev/tty
	echo
	echo "answer $QUESTION, $1: ${ANSWER:-none in 120 s}"
}

card() {
	local d

	for d in /sys/bus/usb/drivers/fl2000/*/drm/card*; do
		[ -e "$d" ] && basename "$d" && return
	done
	echo "none"
}

state() {
	echo "  DRM node of the adapter: $(card); modetest $(kill -0 "$MT_PID" 2>/dev/null && echo "still running" || echo "GONE")"
	journalctl -k --since "$START" --no-pager -o cat | grep 'Stream:' | tail -1 | sed 's/^.*Stream:/  Stream:/'
}

echo "=== $(date), kernel $(uname -r), commit $(git -C "$REPO" log -1 --format=%h 2>/dev/null)"
echo "sleep state: $(cat /sys/power/mem_sleep)"

VT=$(cat /sys/class/tty/tty0/active)
systemctl stop gdm
sleep 3
# gdm leaves on its own console when it stops: come back, or the questions cannot be seen or answered
chvt "${VT#tty}"
sleep 1

if ! rmmod fl2000; then
	echo "cannot unload the module: something still uses it"
	exit 1
fi
modprobe -a cec drm_display_helper i2c-dev
if ! insmod "$KO" dyndbg=+p; then
	echo "cannot load $KO"
	exit 1
fi
sleep 6
echo "module $KO, srcversion $(cat /sys/module/fl2000/srcversion)"

# bars: colour bars from modetest on the connected output, until bars_stop
bars() {
	CONN=$(modetest -M fl2000 -c | awk '/\<connected\>/{print $1; exit}')
	if [ -z "$CONN" ]; then
		echo "  no monitor connected"
		return 1
	fi
	mkfifo "$FIFO"
	modetest -M fl2000 -s "$CONN:#0@XR24" < "$FIFO" > "$MT_OUT" 2>&1 &
	MT_PID=$!
	exec 9> "$FIFO"
}

# modetest leaves when its input ends, also when its device went away
bars_stop() {
	exec 9>&-
	wait "$MT_PID" 2>/dev/null
	MT_PID=
	rm -f "$FIFO"
	grep -E 'setting mode|failed|error' "$MT_OUT"
}

echo
echo "=== 1. colour bars: wait about 10 s"
bars || exit 1
sleep 10
CARD=$(card)
state
ask "bars before anything"

echo
echo "=== 2. suspend: the laptop sleeps now and wakes by itself in about 20 s"
echo "  (if it does not wake up, a short press of the power button)"
sleep 3
rtcwake -m mem -s 20
echo "  back from sleep at $(date +%T)"
sleep 10
state
[ "$(card)" = "$CARD" ] || echo "  the DRM node changed from $CARD: system sleep should keep the binding"
ask "bars after waking up"
bars_stop

echo
echo "=== 3. USB reset: the driver is unbound and bound again, as for an unplug; wait about 20 s"
usbreset 1d5c:2000
sleep 10
echo "  DRM node of the adapter: $CARD before the reset, $(card) after it"
echo "  interfaces bound: $(ls /sys/bus/usb/drivers/fl2000/ 2>/dev/null | grep -c ':1\.')"
bars || exit 1
sleep 10
state
ask "bars after the USB reset, with the driver bound again"
bars_stop

echo
echo "=== what the kernel said"
journalctl -k --since "$START" --no-pager -o cat |
	grep -iE 'fl2000|it66121|usb 2-|PM: (suspend|resume)|ACPI: PM|reset|resume|error|WARNING|BUG:' |
	grep -vE 'Stream:|Created FL2000|Detecting|Creating the|Initialized|frame buffer|out-of-tree|verification' |
	tail -40

#!/bin/bash
# SPDX-License-Identifier: GPL-2.0
#
# Does the chip really take RGB565? Shows colour bars in each format with the fl2000.ko of this
# tree and records the pixel format bit of the chip, the status register and the USB data rate.
# What is on the monitor can only be judged by looking at it, so the script asks, and the answers
# go in the log. AR30 must be refused.
#
# From a TTY (Ctrl+Alt+F3), with the session saved, as it stops the display manager:
#
#   sudo bash scripts/hw-test/fl2000-rgb565-test.sh [formats, by default XR24 RG16 XR24]
#
# The module is loaded from this tree and nothing is installed: at the end the installed module
# is loaded again and the display manager started.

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

REPO=$(dirname "$(dirname "$(dirname "$(readlink -f "$0")")")")
LOG=$REPO/docs/logs/$(date +%F)_field-test-rgb565-$(date +%H_%M).log
FIFO=$(mktemp -u)

[ -f "$REPO/fl2000.ko" ] || { echo "no fl2000.ko: run make first"; exit 1; }

restore() {
	rm -f "$FIFO"
	rmmod fl2000 2>/dev/null
	modprobe fl2000
	systemctl start gdm
	echo "installed module and gdm are back; log in $LOG"
}
trap restore EXIT

exec > >(tee "$LOG") 2>&1

echo "=== $(date), kernel $(uname -r), commit $(git -C "$REPO" log -1 --format=%h 2>/dev/null)"
VT=$(cat /sys/class/tty/tty0/active)
systemctl stop gdm
sleep 3
# gdm leaves on its own console when it stops: come back, or the questions cannot be seen or answered
echo "console: $VT before stopping gdm, $(cat /sys/class/tty/tty0/active) after"
chvt "${VT#tty}"
sleep 1

if ! rmmod fl2000; then
	echo "cannot unload the module: something still uses it"
	exit 1
fi
modprobe -a cec drm_display_helper i2c-dev
if ! insmod "$REPO/fl2000.ko" dyndbg=+p; then
	echo "cannot load $REPO/fl2000.ko"
	exit 1
fi
echo "srcversion $(cat /sys/module/fl2000/srcversion)"
sleep 8

modetest -M fl2000 -p | grep -m1 'formats:'
CONN=$(modetest -M fl2000 -c | awk '/\<connected\>/{print $1; exit}')
if [ -z "$CONN" ]; then
	echo "no monitor connected"
	exit 1
fi
modetest -M fl2000 -c | awk '/\<connected\>/{print; f=1} f && /#0 /{print; exit}'

reg() {
	python3 "$REPO/scripts/dev/fl2000-reg.py" read "$1" | grep -oE '0x[0-9a-fA-F]+' | tail -1
}

show() {
	local pxclk answer

	echo
	echo "=== $1: wait, the question comes in a few seconds"
	mkfifo "$FIFO"
	modetest -M fl2000 -s "$CONN:#0@$1" < "$FIFO" 2>&1 | grep -vE '^$' &
	exec 9> "$FIFO"
	# The probes of modetest and the mode set take seconds, then the monitor has to sync, and the
	# rate of this format is only reported 5 s after the stream starts
	sleep 12

	pxclk=$(reg 0x8004)
	echo "PXCLK $pxclk, VGA565_MODE bit: $(( (pxclk >> 6) & 1 )), STATUS $(reg 0x8000)"

	echo "$1: what is on the external monitor?"
	read -r -n 1 -t 60 -p "  c = colour bars, b = black, g = garbled or wrong colours, n = no signal: " answer < /dev/tty
	echo
	echo "answer for $1: ${answer:-none in 60 s}"

	dmesg | grep 'Stream:' | tail -1 | sed 's/^.*Stream:/Stream:/'

	# modetest leaves when its input ends
	exec 9>&-
	wait
	rm -f "$FIFO"
	sleep 2
}

for format in ${*:-XR24 RG16 XR24}; do
	show "$format"
done

echo
echo "=== AR30 must be refused"
sleep 3 | modetest -M fl2000 -s "$CONN:#0@AR30" 2>&1 | grep -vE '^$' | head -5

echo
echo "=== kernel complaints"
dmesg | grep -E 'fl2000|it66121|WARNING|BUG:' | grep -vE 'Stream:|Created FL2000|Detecting|found, rev|Creating the|Initialized|frame buffer|out-of-tree|verification|registered new|deregistering' | tail -15

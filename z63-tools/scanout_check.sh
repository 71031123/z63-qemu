#!/bin/sh
# Does the LCD scanout model work?
#
# The firmware has not programmed the display controller yet, so the machine
# alone cannot answer this: nikon-z63-scanout.h correctly refuses to produce a
# frame and says which register is missing. That is the right behaviour and it
# is also untestable on its own.
#
# So this programs the controller by hand, over the gdbstub, with the minimum
# tuple that ../n-research/z8-qemu's docs/native-lcd-minimum-tuple.md
# established from the Z 8 image -- mode 0, 1024x682, format 0, one ROI slot,
# a DMA address in DRAM and a 4096-byte stride -- and asserts that the model
# accepts it and reports a first frame.
#
# This tests the *model* against a documented layout. It does not make the
# guest work and it is not part of smoke.sh, because a frame produced from
# registers a human wrote is not evidence about the firmware.
#
#   z63-tools/scanout_check.sh <components-dir> [port]
set -e
cd "$(dirname "$0")/.."
DIR=${1:?usage: scanout_check.sh <components-dir> [port]}
PORT=${2:-45699}
EG="$DIR/eg2010_0200i1.bi"
QEMU=./build/qemu-system-aarch64
[ -x "$QEMU" ] || { echo "no $QEMU -- build first"; exit 1; }

RUN=$(mktemp -d)
trap 'pkill -f "machine nikon-z63" 2>/dev/null; rm -rf "$RUN"' EXIT

"$QEMU" -machine nikon-z63,rom-page-stub=on -cpu cortex-a53 -smp 4 \
    -bios "$EG" -serial null -monitor none -display none \
    -gdb "tcp::$PORT" > "$RUN/log" 2>&1 &
sleep 40

B=$((0x15480000))
python3 -I z63-tools/rsp.py "$PORT" --write \
    $((B + 0x15cc))=0 $((B + 0x1530))=0 \
    $((B + 0x132c))=1024 $((B + 0x1328))=682 \
    $((B + 0x2200))=0 $((B + 0x2208))=0 \
    $((B + 0x2400))=$((1024 | (682 << 16))) \
    $((B + 0x2440))=0x0a000000 $((B + 0x2444))=0xa \
    $((B + 0x2580))=4096 $((B + 0x2600))=0 \
    $((B + 0x2640))=1 --run 6 > "$RUN/writes" 2>&1

sleep 2
if grep -q 'Z63_SCANOUT: first frame' "$RUN/log"; then
    echo "ok -- $(grep 'first frame' "$RUN/log" | sed 's/.*first frame -- //')"
    echo "PASS"
else
    echo "FAIL -- the model did not accept the documented minimum tuple."
    grep Z63_SCANOUT "$RUN/log" | tail -3
    exit 1
fi

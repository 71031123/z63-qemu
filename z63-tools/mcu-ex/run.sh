#!/bin/sh
# lens/run.sh <name> <secs>: a boot named z63-lens (gdb 41270, qmp lens/qmp.sock), for the
# MCU lens work; separate from z63-agent / z63-probe / z63-ui. Output in claude/lens/.
# env: MX= extra -machine opts, EXTRA= extra QEMU opts, HOLD=1 leaves it running (kill by pid file).
cd "${Z63_LAB:-.}"
D=${Z63_LAB:-.}/claude/lens
cp ${Z63_LAB:-.}/nand-e.img $D/nand.img
${Z63_QDIR:-.}/build/qemu-system-aarch64 -name z63-lens \
  -machine nikon-z63,loader=loader_0x40000000-0x40160000.bin,snor-user=${SNOR:-${Z63_LAB:-.}/claude/snor_user_sti.bin},nand=$D/nand.img,mcu-image=${Z63_MODULES:-.}/ex2010_0200a0.bi,z9-capture=on,z9-capture-raw=bars.raw,gfx-skip-unmodelled=on,sio-sink=9:8:7,imu-mg=-1000:0:0,scanout-dump=$D/$1.ppm${MX:+,$MX} \
  -cpu cortex-a53 -smp 4,maxcpus=5 -bios ${Z63_MODULES:-.}/eg2010_0200i1.bi \
  -serial file:$D/$1.serial -monitor none -display none -action shutdown=pause -gdb tcp:127.0.0.1:41270 ${QSTOP:+-S} \
  ${EXTRA:-} -qmp unix:$D/qmp.sock,server=on,wait=off > $D/$1.log 2>&1 &
pid=$!
echo $pid > $D/$1.pid
if [ -z "$HOLD" ]; then sleep $2; kill $pid; fi

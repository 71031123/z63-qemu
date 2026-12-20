#!/bin/sh
# lens/hotplug.sh <name>: boot with no lens (PG0 high), then put a lens on / take it off / on
# again through qom-set mcu-pins, marking the log line at each step in <name>.steps.
D=${Z63_LAB:-.}/claude/lens
cd $D
MX="mcu-pins=D13=1,,G0=1${MX:+,$MX}" HOLD=1 ./run.sh $1 0
qmp() { python3 - "$1" <<'PY'
import json, os, socket, sys
s = socket.socket(socket.AF_UNIX); s.connect(os.environ.get('Z63_LAB', '.') + '/claude/lens/qmp.sock')
f = s.makefile('rw')
f.readline(); f.write('{"execute":"qmp_capabilities"}\n'); f.flush(); f.readline()
f.write(json.dumps({"execute": "qom-set", "arguments": {"path": "/machine", "property": "mcu-pins", "value": sys.argv[1]}}) + '\n'); f.flush()
print(f.readline().strip())
PY
}
step() { echo "$(wc -l < $1.log) $2" >> $1.steps; }
: > $1.steps
sleep ${T0:-40}; step $1 attach; qmp G0=0
sleep ${T1:-20}; step $1 detach; qmp G0=1
sleep ${T2:-15}; step $1 attach2; qmp G0=0
sleep ${T3:-20}; step $1 end
kill $(cat $1.pid)

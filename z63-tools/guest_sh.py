#!/usr/bin/env python3
"""Run commands in the guest's BusyBox shell over the serial port.

The RTOS console and the Linux console are the same UART in this machine, so
this is also how you read what the firmware printed. It boots the machine,
waits for the shell prompt, sends each command and prints what comes back.

    LOADER=<dump of 0x40000000> z63-tools/guest_sh.py <components-dir> \
        'ls -l /dev' 'dmesg | tail -20'

With NAND=<image> (and SNOR_USER=<body>) the firmware starts Linux itself:
the RTOS reads it out of the NAND and hands CPU3 over (nand_provision.py
makes the image). A shell needs the DEBUG image -- li_debug_console.py --
because the shipped device tree disables the serial console. Without NAND
the board's old stand-in loads li directly, which the firmware's own
hand-off now fights; see z63-tools/frontier.

QEMU_ARGS adds QEMU options (e.g. '-trace gicv3_redist_send_sgi') and
QEMU_LOG names a file for QEMU's stderr.

Nothing here pokes the guest's memory or pretends a device works: it is the
same shell a person would get on the body's serial console.
"""
import os, shlex, socket, subprocess, sys, time, tempfile, signal

d = sys.argv[1]
cmds = sys.argv[2:] or ['uname -a']
eg = os.path.join(d, 'eg2010_0200i1.bi')
li = os.path.join(d, 'li2010_0200i1.bi')
loader = os.environ.get('LOADER', '')
qemu = os.environ.get('QEMU', './build/qemu-system-aarch64')
sock_path = tempfile.mktemp(prefix='/tmp/z63s', suffix='.sock')

opt = 'nikon-z63'
opt += (',loader=' + loader) if loader and os.path.exists(loader) else ',rom-page-stub=on'
if os.environ.get('SNOR_USER'):
    opt += ',snor-user=' + os.environ['SNOR_USER']
if os.environ.get('NAND'):
    opt += ',nand=' + os.environ['NAND']
else:
    opt += ',li-image=%s,cpu3-entry=0xa07800000' % li
p = subprocess.Popen([qemu, '-machine', opt, '-cpu', 'cortex-a53', '-smp', '4',
                      '-bios', eg, '-serial', 'unix:%s,server=on,wait=off' % sock_path,
                      '-monitor', 'none', '-display', 'none']
                     + shlex.split(os.environ.get('QEMU_ARGS', '')),
                     stdout=subprocess.DEVNULL,
                     stderr=open(os.environ['QEMU_LOG'], 'w')
                     if os.environ.get('QEMU_LOG') else subprocess.DEVNULL)
try:
    for _ in range(100):
        if os.path.exists(sock_path):
            break
        time.sleep(0.2)
    s = socket.socket(socket.AF_UNIX); s.connect(sock_path)
    s.settimeout(1.0)
    buf = b''
    deadline = time.time() + float(os.environ.get('BOOT_WAIT', '90'))
    while time.time() < deadline:
        try:
            chunk = s.recv(65536)
        except socket.timeout:
            chunk = b''
        if chunk:
            buf += chunk
        if b'BusyBox' in buf:
            # let the rest of init settle before typing
            if time.time() > deadline - 1 or b'# ' in buf[buf.index(b'BusyBox'):]:
                break
    sys.stdout.write(buf.decode('utf-8', 'replace'))
    sys.stdout.write("\n==== shell ====\n")
    s.sendall(b'\n')
    time.sleep(1)
    for c in cmds:
        s.sendall(c.encode() + b'\n')
        out = b''
        end = time.time() + float(os.environ.get('CMD_WAIT', '8'))
        while time.time() < end:
            try:
                chunk = s.recv(65536)
            except socket.timeout:
                continue
            if not chunk:
                break
            out += chunk
            if out.rstrip().endswith(b'#'):
                break
        print(out.decode('utf-8', 'replace'))
finally:
    p.send_signal(signal.SIGTERM)
    try:
        p.wait(timeout=10)
    except subprocess.TimeoutExpired:
        p.kill()
    try:
        os.unlink(sock_path)
    except OSError:
        pass

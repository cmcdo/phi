"""Smoke test /term in a real PTY, using the supplied Phi executable."""
import fcntl
import json
import os
from pathlib import Path
import pty
import select
import signal
import struct
import subprocess
import sys
import tempfile
import termios
import time


def resize(fd, rows, cols):
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack('HHHH', rows, cols, 0, 0))


def expect(fd, text):
    data = bytearray()
    deadline = time.monotonic() + 3
    while text not in data:
        remaining = deadline - time.monotonic()
        if remaining <= 0 or not select.select([fd], [], [], remaining)[0]:
            raise AssertionError((text, data[-500:]))
        data.extend(os.read(fd, 65536))


with tempfile.TemporaryDirectory() as tmp:
    home = Path(tmp) / 'phi2'
    (home / 'chats').mkdir(parents=True)
    (home / 'models').write_text(json.dumps({'models': [dict(
        slug='gpt-6-luna', visibility='list', context_window=400000)]}))
    header = dict(phi_chat=1, id='shell', created=1800000000, cwd=tmp,
                  model='gpt-6-luna', effort='high', instructions='', tools=[])
    (home / 'chats/shell.jsonl').write_text(json.dumps(header) + '\n')
    env = dict(PATH='/usr/bin:/bin', HOME=tmp, XDG_CONFIG_HOME=tmp, XDG_CACHE_HOME=tmp,
               XDG_STATE_HOME=tmp, SHELL='/bin/sh', TERM='xterm-256color')
    master, slave = pty.openpty()
    resize(slave, 32, 100)
    p = subprocess.Popen([Path(sys.argv[1]).resolve(), '--resume', 'shell'], cwd=tmp,
                         env=env, stdin=slave, stdout=slave, stderr=slave, start_new_session=True)
    try:
        expect(master, b'\033[?2026l')
        os.write(master, b'/term\r')
        expect(master, b'Terminal')
        os.write(master, b'pwd\r')
        expect(master, tmp.encode())
        os.write(master, b'sleep .1; echo HEL""LO-WORLD\r\x1c')
        time.sleep(.3)
        os.write(master, b'/term\r')
        expect(master, b'HELLO-WORLD')
        resize(slave, 40, 120)
        p.send_signal(signal.SIGWINCH)
        time.sleep(.1)
        os.write(master, b'stty size\r')
        expect(master, b'28 96')
        os.write(master, b'exit\r')
        time.sleep(.2)
        os.write(master, b'\x04')
        assert p.wait(timeout=3) == 0
    finally:
        if p.poll() is None:
            p.kill()
            p.wait()
        os.close(master)
        os.close(slave)

"""Offline Linux UI benchmark. Run from the project root with Python 3."""
import fcntl
import json
import os
from pathlib import Path
import pty
import select
import shutil
from statistics import median
import struct
import subprocess as sp
import tempfile
import termios
from time import perf_counter, sleep


def build(root, env):
    shutil.copytree('src', root / 'src')
    shutil.copy('Makefile', root)
    def run(*args):
        sp.run(args, cwd=root, env=env, check=True)
    for unit in ('clean', 'keys', 'chat', 'ui_draw', 'ui'):
        times = []
        for _ in range(7):
            if unit == 'clean':
                run('make', '-s', 'clean')  # only in the disposable copy
            else:
                (root / 'src' / (unit + '.c')).touch()
            start = perf_counter()
            run('make', '-s', 'phi')
            times.append(1000 * (perf_counter() - start))
        print(unit, round(median(times)), 'ms')
    run('strip', '-o', 'stripped', 'phi')
    print('bytes:', (root / 'phi').stat().st_size, (root / 'stripped').stat().st_size)


def fixture(path, turns):
    # Nine common single-token words and a period per sentence. Model-specific
    # message framing and instructions aren't part of this text estimate.
    question = ' '.join(['Read the file and check for any errors now.'] * 10)
    answer = ' '.join(['This file has no errors in the first line.'] * 90)
    with path.open('w') as f:
        def emit(obj):
            print(json.dumps(obj), file=f)
        emit(dict(phi_chat=1, id='bench', created=1800000000, cwd=str(path.parent),
                  model='gpt-6-luna', effort='high', instructions='', tools=[]))
        for _ in range(turns):
            emit({'item': dict(type='message', role='user', content=question)})
            emit({'item': dict(type='message', role='assistant', content=answer)})


def launch(root, env):
    master, slave = pty.openpty()
    fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack('HHHH', 32, 100, 0, 0))
    start = perf_counter()
    p = sp.Popen(['./phi', '--resume', 'bench'], cwd=root, env=env,
                 stdin=slave, stdout=slave, stderr=slave, start_new_session=True)
    os.close(slave)
    try:
        data = bytearray()
        while b'\033[?2026l' not in data:
            if not select.select([master], [], [], 5)[0] or p.poll() is not None:
                raise RuntimeError(data[-500:])
            data.extend(os.read(master, 65536))
        ms = 1000 * (perf_counter() - start)
        sleep(.04)
        mem = {}
        for line in Path(f'/proc/{p.pid}/smaps_rollup').read_text().splitlines()[1:]:
            key, value, *_ = line.split()
            mem[key] = int(value) / 1024
        return ms, mem['Private_Clean:'] + mem['Private_Dirty:'], mem['Rss:']
    finally:
        p.terminate()
        p.wait(timeout=3)
        os.close(master)


def benchmark(root):
    env = dict(PATH=os.environ['PATH'], TERM='xterm-256color', HOME=str(root),
               XDG_CONFIG_HOME=str(root), XDG_STATE_HOME=str(root), XDG_CACHE_HOME=str(root))
    build(root, env)
    path = root / 'phi2/chats/bench.jsonl'
    path.parent.mkdir(parents=True)
    (root / 'phi2/models').write_text(json.dumps({'models': [dict(
        slug='gpt-6-luna', visibility='list', context_window=400000)]}))
    for turns in (0, 400):
        fixture(path, turns)
        ms, private, rss = map(median, zip(*(launch(root, env) for _ in range(11))))
        print(f'{turns} turns, {path.stat().st_size} bytes: {ms:.1f} ms, '
              f'{private:.1f} MiB private, {rss:.1f} MiB RSS')


if __name__ == '__main__':
    with tempfile.TemporaryDirectory(dir='/tmp') as tmp:
        benchmark(Path(tmp))

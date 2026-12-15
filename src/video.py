"""Embedded local decoder. stdin is a client call, stdout is just its output.
Only the separate attach operation receives a path from the user.
"""
import hashlib
import json
import math
import os
from pathlib import Path
import re
import resource
import stat
import subprocess
import sys
import tempfile
import wave
from fractions import Fraction

MIB = 1024 * 1024
STORE = Path(sys.argv[1])


class Unavailable(Exception):
    pass


def check(condition, message='Invalid time range or frame options.'):
    if not condition:
        raise Unavailable(message)


def source(path):
    fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW)
    info = os.fstat(fd)
    check(stat.S_ISREG(info.st_mode) and info.st_size, 'Expected a local recording.')
    return fd, [info.st_dev, info.st_ino, info.st_size, info.st_mtime_ns]


def invoke(fd, program, before, after):
    # Reopen the checked inode, not its path. Exclude playlists and URLs.
    args = [program, '-v', 'error', '-protocol_whitelist', 'file', '-format_whitelist',
            'mov,mp4,m4a,3gp,3g2,mj2,matroska,webm', *before, '-i', f'/proc/self/fd/{fd}', *after]
    with tempfile.TemporaryFile() as out:
        subprocess.run(args, stdout=out, stdin=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
                       pass_fds=(fd,), timeout=45, check=True)
        out.seek(0)
        return out.read(256 * 1024)


def attach(path):
    fd, identity = source(path)
    probe = json.loads(invoke(fd, 'ffprobe', [], ['-show_entries',
        'stream=codec_type,width,height,avg_frame_rate,r_frame_rate:format=duration', '-of', 'json']))
    streams = probe['streams']
    v = next(s for s in streams if s['codec_type'] == 'video')
    rate = v['avg_frame_rate']
    fps = float(Fraction(v['r_frame_rate'] if rate == '0/0' else rate))
    duration = float(probe['format']['duration'])
    check(0 < duration < 1e8 and 0 < fps < 1e5 and 0 < v['width'] * v['height'] <= 34000000,
          'Unsupported video dimensions, duration or frame rate.')
    meta = dict(duration_seconds=duration, width=v['width'], height=v['height'],
                source_fps=fps, has_audio=any(s['codec_type'] == 'audio' for s in streams))
    binding = json.dumps([path, identity, meta, os.urandom(16).hex()]).encode()
    key = hashlib.sha256(binding).hexdigest() + '.vid'
    with (STORE / key).open('xb') as f:
        f.write(binding)
    return key


def integer(value, lower, upper):
    check(type(value) is int and lower <= value <= upper)
    return value


def number(value):
    check(type(value) in (int, float) and math.isfinite(value))
    return value


def frames(fd, tmp, meta, opts, start, duration):
    fps = number(opts['fps'])
    check(0.001 <= fps <= 120)
    count = math.ceil(duration * fps - 1e-9)
    width, height = meta['width'], meta['height']
    filters = [f'fps={fps:.9f}:start_time=0:round=up:eof_action=pass']
    crop = opts.get('crop')
    if crop is not None:
        x, y = integer(crop['x'], 0, width - 1), integer(crop['y'], 0, height - 1)
        width = integer(crop['width'], 1, width - x)
        height = integer(crop['height'], 1, height - y)
        filters.append(f'crop={width}:{height}:{x}:{y}:exact=1')
    size = opts.get('size')
    if size is not None:
        width = integer(size['width'], 1, 8192)
        height = integer(size['height'], 1, 8192)
        filters.append(f'scale={width}:{height}')
    check(1 <= count <= 128 and width * height * count <= 128000000,
          'Request fewer or smaller frames (up to 128 frames per read).')
    invoke(fd, 'ffmpeg', ['-nostdin', '-threads', '2', '-filter_threads', '2',
                         '-noautorotate', '-ss', f'{start:.9f}'],
           ['-map', '0:v:0', '-vf', ','.join(filters), '-frames:v', str(count), '-threads', '2',
            '-q:v', '2', str(tmp / '%03d.jpg')])
    return [dict(timestamp_seconds=start + i / fps, image_url=tmp / f'{i+1:03d}.jpg')
            for i in range(count)]


def read(call, tmp, budget, audio_budget):
    key = call['video_id']
    check(re.fullmatch(r'[0-9a-f]{64}\.vid', key), 'Unknown video.')
    binding = (STORE / key).read_bytes()
    check(hashlib.sha256(binding).hexdigest() == key[:64], 'Invalid video reference.')
    path, identity, meta, _ = json.loads(binding)
    fd, current = source(path)
    check(current == identity, 'Recording changed. Ask the user to attach it again.')
    if call['type'] == 'video_metadata_call':
        return meta
    start = number(call['start_seconds'])
    duration = min(number(call['end_seconds']), meta['duration_seconds']) - start
    check(start >= 0 and 0 < duration <= 300, 'Request a valid interval of at most 300 seconds.')
    modes = call['modalities']
    check(isinstance(modes, list) and modes and set(modes) <= {'frames', 'audio'})
    result = {}
    files = []
    if 'frames' in modes:
        result['frames'] = frames(fd, tmp, meta, call['frames'], start, duration)
        files.extend((frame, 'image_url') for frame in result['frames'])
    if 'audio' in modes and meta['has_audio']:
        check(duration >= .0125, 'Audio needs at least 12.5 ms.')
        wav = tmp / 'audio.wav'
        invoke(fd, 'ffmpeg', ['-nostdin', '-ss', f'{start:.9f}'],
               ['-map', '0:a:0', '-t', f'{duration:.9f}', '-ac', '1', '-ar', '24000',
                '-c:a', 'pcm_s16le', '-map_metadata', '-1', str(wav)])
        with wave.open(str(wav)) as audio:
            check(audio.getnframes() >= 300, 'Insufficient audio in the requested interval.')
        check(wav.stat().st_size <= audio_budget, 'Audio limit reached. Compact before reading more.')
        result['audio'] = dict(start_seconds=start, audio_url=wav)
        files.append((result['audio'], 'audio_url'))
    check(files, 'No audio track. Request frames instead.')
    for obj, field in files:
        length = obj[field].stat().st_size
        budget -= 32 + 4 * ((length + 2) // 3)
        check(0 < length <= 20 * MIB and budget >= 0,
              'Media limit reached. Request less media or compact first.')
    info = os.fstat(fd)
    check(info.st_size == identity[2] and info.st_mtime_ns == identity[3], 'Recording changed during read.')
    # Exactly the same immutable blob format as chat_add_image. Keep both
    # JSONL and the decoder pipe free of base64, even for long clips.
    for obj, field in files:
        blob = obj[field]
        with blob.open('rb') as f:
            digest = hashlib.sha256()
            for block in iter(lambda: f.read(65536), b''):
                digest.update(block)
        name = digest.hexdigest() + blob.suffix
        os.replace(blob, STORE / name)
        obj[field] = 'phi-image:' + name
    return result


def function_read(args, tmp, budget, audio_budget):
    call = dict(type='video_metadata_call', video_id=args['video_id'])
    if 'start_seconds' not in args:
        return json.dumps(read(call, tmp, budget, audio_budget))
    start = number(args['start_seconds'])
    end = number(args.get('end_seconds', start + 1))
    fps = number(args.get('fps', 1))
    check((end - start) * fps <= 16, 'Request at most 16 frames.')
    call.update(type='video_read_call', start_seconds=start, end_seconds=end,
                modalities=['frames'], frames=dict(fps=fps))
    parts = []
    for frame in read(call, tmp, budget, audio_budget)['frames']:
        parts.append(dict(type='input_text', text=f"{frame['timestamp_seconds']:.3f} s"))
        parts.append(dict(type='input_image', image_url=frame['image_url']))
    return parts


if __name__ == '__main__':
    os.umask(0o077)
    os.environ.pop('FFREPORT', None)
    resource.setrlimit(resource.RLIMIT_FSIZE, (20 * MIB, 20 * MIB))
    try:
        if sys.argv[2] == 'attach':
            print(attach(sys.argv[3]))
        else:
            with tempfile.TemporaryDirectory(dir=STORE) as directory:
                reader = function_read if sys.argv[4:] == ['frames'] else read
                output = reader(json.load(sys.stdin), Path(directory), int(sys.argv[2]), int(sys.argv[3]))
            print(json.dumps(output, separators=(',', ':'), allow_nan=False))
    except Unavailable as error:
        print(json.dumps(str(error)))
    except Exception:
        print('"Could not read the recording. Check the original or try a smaller interval."')

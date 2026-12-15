"""Offline end-to-end native video test: python3 tests/video.py from repo root."""
import base64
import io
import json
import os
import shutil
import subprocess
import tempfile
import threading
import wave
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path


class Responses(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def do_POST(self):
        assert self.path == '/v1/responses' and 'Authorization' not in self.headers
        chunks = []
        while True:
            length = int(self.rfile.readline(), 16)
            chunks.append(self.rfile.read(length))
            assert self.rfile.readline() == b'\r\n'
            if not length:
                break
        body = json.loads(b''.join(chunks))
        requests.append(body)
        items = []
        if len(requests) == 1:
            key = next(p['video_id'] for i in body['input'] if i.get('role') == 'user'
                       for p in i['content'] if p['type'] == 'input_video_reference')
            items = [dict(type='video_metadata_call', call_id='meta', execution='client', video_id=key)]
        elif len(requests) == 2:
            key = body['input'][-2]['video_id']
            read = dict(type='video_read_call', call_id='read', execution='client', id='vrc_1',
                        video_id=key, start_seconds=1, end_seconds=3, modalities=['frames', 'audio'],
                        compression=0.05, status='completed', frames=dict(fps=2,
                        crop=dict(x=6, y=8, width=240, height=144), size=dict(width=120, height=72)))
            items = [read, dict(read, id='vrc_2', call_id='invalid', video_id='../escape'),
                     dict(read, id='vrc_3', call_id='size', frames=dict(fps=120))]
        events = [dict(type='response.output_item.done', item=i) for i in items]
        if not items:
            events += [dict(type='response.output_text.delta', delta='ok'),
                       dict(type='response.output_item.done', item=dict(type='message', role='assistant',
                            content=[dict(type='output_text', text='ok')]))]
        events.append(dict(type='response.completed', response={}))
        data = ''.join('data: ' + json.dumps(e) + '\n\n' for e in events).encode()
        self.send_response(200)
        self.send_header('Content-Type', 'text/event-stream')
        self.send_header('Content-Length', str(len(data)))
        self.end_headers()
        self.wfile.write(data)


requests = []
with tempfile.TemporaryDirectory() as tmp, HTTPServer(('127.0.0.1', 0), Responses) as server:
    root = Path(tmp)
    env = dict(os.environ, HOME=tmp, XDG_CONFIG_HOME=tmp, XDG_CACHE_HOME=tmp, XDG_STATE_HOME=tmp)
    shutil.copytree('src', root / 'src')
    shutil.copy('Makefile', root)
    fake = root / 'extensions/mock'
    fake.mkdir(parents=True)
    (fake / 'mock.c').write_text('#include "extensions.h"\nconst Extension extension_mock = '
                                '{.local_model="gpt-6.3-astra", .local_port=%d};\n' % server.server_port)
    subprocess.run(['make', '-s', 'phi'], cwd=root, env=env, check=True)
    movie = root / 'synthetic clip.mkv'
    subprocess.run(['ffmpeg', '-v', 'error', '-f', 'lavfi', '-i', 'testsrc2=size=320x180:rate=30',
                    '-f', 'lavfi', '-i', 'sine', '-c:v', 'mpeg4', '-c:a', 'pcm_s16le', '-t', '4', movie], check=True)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    cmd = ['./phi', '--model', 'local:gpt-6.3-astra', '-p', 'describe']
    subprocess.run([*cmd, '--video', movie], cwd=root, env=env, timeout=25, check=True)
    assert len(requests) == 3
    for request in requests:
        assert request['tools'][-1] == dict(type='video_read', execution='client')
        assert request['store'] is False and 'reasoning.encrypted_content' in request['include']
        assert movie.name not in json.dumps(request) and 'phi-image:' not in json.dumps(request)
    meta = requests[1]['input'][-1]
    assert meta == dict(type='video_metadata_call_output', call_id='meta', execution='client',
                        output=dict(duration_seconds=4, source_fps=30, width=320, height=180, has_audio=True))
    items = requests[2]['input']
    assert items[-6]['compression'] == 0.05
    assert [x['call_id'] for x in items[-3:]] == ['read', 'invalid', 'size']
    for item in items[-3:]:
        assert item['type'] == 'video_read_call_output' and item['status'] == 'completed'
        assert item['execution'] == 'client'
    assert all(isinstance(item['output'], str) for item in items[-2:])
    output = items[-3]['output']
    assert [frame['timestamp_seconds'] for frame in output['frames']] == [1, 1.5, 2, 2.5]
    for frame in output['frames']:
        prefix, payload = frame['image_url'].split(',')
        assert prefix == 'data:image/jpeg;base64'
        size = subprocess.check_output(['ffprobe', '-v', 'error', '-show_entries', 'stream=width,height',
                                        '-of', 'csv=p=0', '-'], input=base64.b64decode(payload))
        assert size.strip() == b'120,72'
    prefix, payload = output['audio']['audio_url'].split(',')
    assert prefix == 'data:audio/wav;base64' and output['audio']['start_seconds'] == 1
    with wave.open(io.BytesIO(base64.b64decode(payload))) as track:
        assert abs(track.getnframes() / track.getframerate() - 2) < .01
    history, = (root / 'phi2/chats').glob('*.jsonl')
    assert movie.name not in history.read_text() and 'base64,' not in history.read_text()
    subprocess.run([*cmd, '--resume', history.stem], cwd=root, env=env, timeout=15, check=True)
    assert requests[3]['input'][:len(items)] == items
    subprocess.run(cmd, cwd=root, env=env, timeout=15, check=True)
    assert requests[4]['tools'] == requests[0]['tools'][:-1]
    server.shutdown()
    print('native video replay passed')

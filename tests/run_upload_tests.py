"""Loopback Highway fixture. No QQ credentials, network service or user files needed."""
import collections
import http.server
import os
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import threading
import time


def fields(data):
    stream = iter(data)

    def number(first):
        result, shift = first & 127, 7
        while first & 128:
            first = next(stream)
            result |= (first & 127) << shift
            shift += 7
        return result

    result = {}
    for first in stream:
        tag = number(first)
        value = number(next(stream))
        if tag & 7 == 2:
            value = bytes(next(stream) for _ in range(value))
        result[tag >> 3] = value
    return result


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'
    disable_nagle_algorithm = True

    def setup(self):
        super().setup()
        with self.server.lock:
            self.server.connections += 1

    def log_message(self, *_):
        pass

    def do_POST(self):
        s = self.server
        data = self.rfile.read(int(self.headers['Content-Length']))
        marker, head, size = struct.unpack('>BII', data[:9])
        meta = fields(data[9:9 + head])
        base, segment = fields(meta[1]), fields(meta[2])
        offset = segment[3]
        index = offset // s.chunk
        with s.lock:
            s.counts[index] += 1
            s.active += 1
            s.peak = max(s.peak, s.active)
            if (marker != 40 or data[-1] != 41 or offset != index * s.chunk
                    or base[4] != index + 1 or segment[2] != len(s.content)
                    or size != segment[4] or len(data) != head + size + 10
                    or s.content[offset:offset + s.chunk] != data[9 + head:-1]):
                s.errors.append('bad segment ' + str(index))
            if index and 0 not in s.confirmed:
                s.errors.append('first chunk raced')
            if index == s.last and len(s.confirmed) != s.last:
                s.errors.append('last chunk raced')
            reject = s.mode == 'reject' and index == 2 and s.counts[index] == 1
            disconnect = s.mode == 'drop' and index == 2 and s.counts[index] == 1
        # Deliberately reorder ACKs, including the one before the last chunk.
        time.sleep(s.delay * (2 if index % 5 == 1 else 1))
        with s.lock:
            s.active -= 1
            if not reject and not disconnect:
                s.confirmed.add(index)
        if disconnect:
            self.close_connection = True
            return
        header = bytes([18, 2, 40, 103 if reject else 0, 24, 0])
        ack = struct.pack('>BII', 40, len(header), 0) + header + b')'
        self.send_response(200)
        self.send_header('Content-Length', str(len(ack)))
        if s.mode == 'close' or self.headers.get('Connection') == 'close':
            self.send_header('Connection', 'close')
        self.end_headers()
        self.wfile.write(ack)


def run(binary, mode, fixture, delay=.012):
    with http.server.ThreadingHTTPServer(('127.0.0.1', 0), Handler) as s:
        s.lock = threading.Lock()
        s.content = fixture.read_bytes()
        s.chunk = 1024 * 1024 if mode == 'group' else 32 * 1024
        s.last = (len(s.content) - 1) // s.chunk
        s.delay, s.mode = delay, mode
        s.counts, s.confirmed, s.errors = collections.Counter(), set(), []
        s.connections = s.active = s.peak = 0
        threading.Thread(target=s.serve_forever, kwargs={'poll_interval': .02}, daemon=True).start()
        env = dict(os.environ, QQ_UPLOAD_TEST_PORT=str(s.server_port), QQ_UPLOAD_FIXTURE=str(fixture))
        if mode == 'cancel':
            env['QQ_UPLOAD_TEST_CANCEL'] = '1'
        if mode == 'group':
            env['QQ_UPLOAD_TEST_GROUP'] = '1'
        start = time.monotonic()
        try:
            subprocess.run([binary], env=env, check=True, timeout=20)
        finally:
            s.shutdown()
        elapsed = time.monotonic() - start
        assert not s.errors, s.errors
        if mode == 'cancel':
            assert s.last not in s.confirmed
        else:
            assert s.confirmed == set(range(s.last + 1))
            assert sum(s.counts.values()) == s.last + 1 + (mode in ('reject', 'drop'))
        if mode == 'normal':
            assert 1 < s.peak <= 4 and s.connections <= 4
        if mode == 'group':
            assert s.peak == 1
        print(f'{mode}: {elapsed:.3f}s, connections={s.connections}, peak={s.peak}, chunks={len(s.confirmed)}')


if __name__ == '__main__':
    executable = Path(sys.argv[1] if len(sys.argv) > 1 else 'build') / 'qq_image_upload_tests'
    with tempfile.TemporaryDirectory() as tmp:
        path = Path(tmp) / 'fixture.bin'
        path.write_bytes(os.urandom(2 * 1024 * 1024 + 731))
        for case in ('normal', 'close', 'drop', 'reject', 'cancel', 'group'):
            run(executable, case, path)
        for size in (1, 32768, 32769, 3 * 32768, 3 * 32768 + 1):
            path.write_bytes(os.urandom(size))
            run(executable, 'boundary', path)

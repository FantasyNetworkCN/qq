"""Run the downloader and Qt UI tests against an isolated loopback HTTPS server."""
import http.server
import os
from pathlib import Path
import ssl
import subprocess
import sys
import tempfile
import threading


class Fixture(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        self.send_response(200)
        self.send_header('Content-Length', '65536')
        self.end_headers()
        self.wfile.write(b't' * 16384)
        if self.path == '/broken':
            return
        if self.path == '/slow':
            self.server.release.wait(5)
        try:
            self.wfile.write(b'x' * 49152)
        except OSError:
            pass  # The cancellation test disconnects mid-response.


def main(build):
    with tempfile.TemporaryDirectory() as tmp, http.server.ThreadingHTTPServer(
            ('127.0.0.1', 0), Fixture) as server:
        cert, key = Path(tmp) / 'cert', Path(tmp) / 'key'
        subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes',
                        '-keyout', key, '-out', cert, '-days', '1', '-subj', '/CN=localhost',
                        '-addext', 'subjectAltName=DNS:localhost'], check=True, capture_output=True)
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.load_cert_chain(cert, key)
        server.socket = context.wrap_socket(server.socket, server_side=True)
        server.release = threading.Event()
        threading.Thread(target=server.serve_forever, daemon=True).start()
        env = dict(os.environ, SSL_CERT_FILE=str(cert), HOME=tmp,
                   QQ_TEST_FILE_URL=f'https://localhost:{server.server_port}')
        try:
            subprocess.run(['ctest', '--test-dir', build, '--output-on-failure', '-R',
                            'qq_(file_downloader|widgets)_tests'], env=env, timeout=35, check=True)
        finally:
            server.release.set()
            server.shutdown()


if __name__ == '__main__':
    main(sys.argv[1] if len(sys.argv) > 1 else 'build')

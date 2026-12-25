"""Fake devices and replies for the e2e host tests: a device that isn't
there, one that answers garbage, and the reply constants they share.
Used by test/e2e_http_test.py and the per-script test/e2e_*_test.py modules.
"""
import base64
import hashlib
import http.server
import json
import os
import pty
import random
import select
import socket
import struct
import threading
import time


def _wants_stream(query):
    """A ?sub flag as TesserAPI reads it: bare `sub`, or `sub=`true`/`1`."""
    for pair in query.split('&'):
        key, sep, value = pair.partition('=')
        if key == 'sub' and value in ('', 'true', '1'):
            return True
    return False


class Handler(http.server.BaseHTTPRequestHandler):
    """Answers from the server's `routes`: path -> (status, content type, body),
    a list of them (served in order, the last repeated), 'hang' (never
    answers), or 'close' (closes without a reply). Anything else gets its
    `default`. A GET with `?sub` is answered from the server's `streams`:
    path -> fn(server, handler), writing the notification lines with
    handler.chunk() (TesserAPI DESIGN §10.2); a path without one gets the
    JSON error a real device answers a refused subscription with. A server's
    `on_write(path, method, body)` hook fires for every non-GET before the
    reply, so a write can change what the device is."""

    protocol_version = 'HTTP/1.1'

    def log_message(self, *args):
        pass

    def chunk(self, data):
        """One chunked-encoding piece: a stream line as the device sends it."""
        self.wfile.write(f'{len(data):x}\r\n'.encode() + data + b'\r\n')
        self.wfile.flush()

    def answer_stream(self, path):
        """GET <path>?sub: the ndjson stream. The server's fn writes the
        lines (it may hold the connection open past the caller's bound --
        a write to a client that went away raises, and is ignored); the
        stream then ends with the zero chunk. A path in the server's
        `stream_refusals` is refused with that (status, body) when the
        request asks for a snapshot (no `snapshot=false`/`0`), as a relay
        refuses a snapshot that does not fit one reply."""
        query = self.path.partition('?')[2]
        snapshot = True
        for pair in query.split('&'):
            key, _, value = pair.partition('=')
            if key == 'snapshot':
                snapshot = value not in ('false', '0')
        refusal = getattr(self.server, 'stream_refusals', {}).get(path)
        if refusal is not None and snapshot:
            self.reply_json(refusal[0], refusal[1])
            return
        fn = self.server.streams.get(path)
        self.server.stream_hits.append(path)
        if fn is None:
            self.reply_json(404, {'error': 'not_found'})
            return
        self.send_response(200)
        self.send_header('Content-Type', 'application/x-ndjson')
        self.send_header('Transfer-Encoding', 'chunked')
        self.send_header('Cache-Control', 'no-store')
        self.end_headers()
        try:
            fn(self.server, self)
            self.wfile.write(b'0\r\n\r\n')
        except OSError:
            pass  # the client went away mid-stream
        self.close_connection = True

    def reply_json(self, status, body):
        data = json.dumps(body).encode()
        self.send_response(status)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def answer(self):
        n = int(self.headers.get('Content-Length') or 0)
        body = self.rfile.read(n) if n else b''
        path = self.path[len('/api'):] if self.path.startswith('/api') else self.path
        on_write = getattr(self.server, 'on_write', None)
        if on_write and self.command != 'GET':
            on_write(path, self.command, body)
        node, sep, query = path.partition('?')
        if sep and self.command == 'GET' and _wants_stream(query):
            self.answer_stream(node)
            return
        route = self.server.routes.get(path, self.server.default)
        if isinstance(route, list):
            # A sequence of replies for one path, served in order and the
            # last one repeated: a device whose answer changes after the
            # first read (a slot that flips while a wait polls it).
            with self.server.lock:
                i = self.server.counts.get(path, 0)
                self.server.counts[path] = i + 1
            route = route[min(i, len(route) - 1)]
        if route == 'hang':
            self.server.release.wait(10)
            self.close_connection = True
            return
        if route == 'close':
            self.close_connection = True
            return
        status, ctype, body = route
        self.send_response(status)
        if ctype:
            self.send_header('Content-Type', ctype)
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    do_GET = do_POST = do_PUT = do_PATCH = do_DELETE = answer


class Server(http.server.ThreadingHTTPServer):
    daemon_threads = True

    def __init__(self, routes=None, default=(200, 'application/json', b'null'), on_write=None,
                 streams=None, stream_refusals=None):
        super().__init__(('127.0.0.1', 0), Handler)
        self.routes = dict(routes or {})
        self.default = default
        self.on_write = on_write
        self.streams = dict(streams or {})  # path -> fn(server, handler): the ?sub lines
        self.stream_refusals = dict(stream_refusals or {})  # path -> (status, body) for snapshot asks
        self.stream_hits = []  # the path of every ?sub GET, refused or not
        self.lock = threading.Lock()
        self.counts = {}
        self.release = threading.Event()
        # 0.05 s like hil_test's StationFake: stop()'s shutdown() waits out
        # the serve_forever loop's poll, 0.5 s of it per fake server by
        # default, and the e2e modules stop one per case.
        threading.Thread(target=self.serve_forever, kwargs={'poll_interval': 0.05}, daemon=True).start()

    @property
    def url(self):
        return f'http://127.0.0.1:{self.server_address[1]}'

    def stop(self):
        self.release.set()
        self.shutdown()
        self.server_close()


class WsHandler(Handler):
    """Answers HTTP like Handler, and upgrades a WebSocket request to a fake
    gateway line. In 'partial' mode it half-answers every envelope (its id
    only, no status or body), so the script's checks fail at once against a
    device past the handshake; in 'garble' mode it sends one frame that is
    not JSON and then drops the connection; in 'drop' mode the line stays
    open and never answers, so every envelope waits its full timeout
    (test/e2e_transfers.py's --envelope-timeout keeps a host run short); in
    'working' mode it works like a device for the file round trip and the
    upload: the upload envelopes answered like a device would (the opening
    with a chunk size, each data chunk with what it has received), the
    uploaded bytes kept per file so a download of the same path answers with
    them and a delete is answered ok, and everything else half-answered, so
    a clean run can be seen through to its checks."""

    def answer(self):
        if (self.headers.get('Upgrade') or '').lower() == 'websocket':
            self.handle_ws()
            self.close_connection = True
            return
        super().answer()

    do_GET = do_POST = do_PUT = do_PATCH = do_DELETE = answer

    def handle_ws(self):
        key = self.headers.get('Sec-WebSocket-Key', '')
        accept = base64.b64encode(
            hashlib.sha1((key + '258EAFA5-E914-47DA-95CA-C5AB0DC85B11').encode()).digest()
        ).decode()
        self.send_response_only(101, 'Switching Protocols')
        self.send_header('Upgrade', 'websocket')
        self.send_header('Connection', 'Upgrade')
        self.send_header('Sec-WebSocket-Accept', accept)
        self.end_headers()
        ws_mode = getattr(self.server, 'ws', 'partial')
        if ws_mode == 'garble':
            self.send_frame(b'<html>Internal error</html>')
            return
        if ws_mode == 'drop':
            # The line stays open and never answers: read and discard every
            # frame, so the client's sends go nowhere and each of its
            # envelopes waits out its full timeout.
            while True:
                try:
                    self.recv_frame()
                except (OSError, ConnectionError):
                    return
        # The file names of the uploads and downloads this line opened: the
        # data chunks and the later download requests carry the path but not
        # the name, so each opening's name is remembered per path.
        open_names = {}
        dl_names = {}
        while True:
            try:
                opcode, data = self.recv_frame()
            except (OSError, ConnectionError):
                return
            if opcode in (0x8, 0x9, 0xA):  # close, ping, pong: the line is done
                return
            try:
                req = json.loads(data)
            except ValueError:
                continue
            reply = {'id': req.get('id')}
            if ws_mode == 'working':
                op = req.get('op')
                if op == 'upload':
                    # The upload like a device answers it: the opening with a
                    # chunk size, each data chunk with what it has received,
                    # so the last chunk ends the upload (e2e_transfers.py's
                    # upload()).  The bytes are kept per (path, filename), so
                    # a download of the same file can answer with them.
                    if 'offset' in req:
                        data = base64.b64decode(req.get('data') or '')
                        key = (req.get('path'), open_names.get(req.get('path')))
                        with self.server.lock:
                            self.server.files[key] = self.server.files.get(key, b'') + data
                        reply['status'] = 'ok'
                        reply['body'] = {'received': req['offset'] + len(data)}
                    else:
                        open_names[req.get('path')] = req.get('filename')
                        with self.server.lock:
                            self.server.files[(req.get('path'), req.get('filename'))] = b''
                        reply['status'] = 'ok'
                        reply['body'] = {'chunk': req.get('size', 0), 'received': 0}
                elif op == 'download':
                    # The download like a device answers it: the file's bytes
                    # from the offset, base64, the last one ending it
                    # (e2e_transfers.py's download() reads 'data' until
                    # 'end').  The whole remainder in one answer: the host
                    # test's files are small.
                    if 'filename' in req:
                        dl_names[req.get('path')] = req['filename']
                    with self.server.lock:
                        blob = self.server.files.get(
                            (req.get('path'), dl_names.get(req.get('path'))))
                    if blob is None:
                        reply['status'] = 'not_found'
                    else:
                        offset = req.get('offset', 0)
                        reply['status'] = 'ok'
                        reply['body'] = {'data': base64.b64encode(blob[offset:]).decode(),
                                         'end': offset >= len(blob)}
                elif op == 'set' and (req.get('path') or '').endswith('/sys/files/delete'):
                    # The delete like a device answers it: ok, and the file
                    # is gone (the script's delete set carries the name as
                    # its body).
                    with self.server.lock:
                        for key in [k for k in self.server.files if k[1] == req.get('body')]:
                            del self.server.files[key]
                    reply['status'] = 'ok'
            self.send_frame(json.dumps(reply).encode())

    def _read_exact(self, n):
        data = b''
        while len(data) < n:
            chunk = self.rfile.read(n - len(data))
            if not chunk:
                raise ConnectionError('closed')
            data += chunk
        return data

    def recv_frame(self):
        """(opcode, payload) of the next client frame, unmasked."""
        b0, b1 = self._read_exact(2)
        masked = bool(b1 & 0x80)
        n = b1 & 0x7f
        if n == 126:
            n = struct.unpack('>H', self._read_exact(2))[0]
        elif n == 127:
            n = struct.unpack('>Q', self._read_exact(8))[0]
        mask = self._read_exact(4) if masked else b''
        data = self._read_exact(n)
        if masked:
            data = bytes(b ^ mask[i % 4] for i, b in enumerate(data))
        return b0 & 0x0f, data

    def send_frame(self, data):
        n = len(data)
        if n < 126:
            header = bytes([0x81, n])
        elif n < 65536:
            header = bytes([0x81, 126]) + struct.pack('>H', n)
        else:
            header = bytes([0x81, 127]) + struct.pack('>Q', n)
        self.wfile.write(header + data)
        self.wfile.flush()


class WsServer(http.server.ThreadingHTTPServer):
    """A fake gateway for host runs of test/e2e_transfers.py's relay checks:
    answers HTTP from `routes` like Server, and upgrades /ws (the device's
    WebSocket listens on its HTTP address) to a line that then half-answers
    every envelope (`ws='partial'`), garbles it and drops the connection
    (`ws='garble'`), stays open and never answers (`ws='drop'`), or works
    like a device for the file round trip and the upload and half-answers
    the rest (`ws='working'`)."""

    daemon_threads = True

    def __init__(self, routes=None, default=(200, 'application/json', b'null'), ws='partial'):
        super().__init__(('127.0.0.1', 0), WsHandler)
        self.routes = dict(routes or {})
        self.default = default
        self.ws = ws
        self.files = {}  # 'working' mode: the uploaded bytes, (path, filename) -> bytes
        self.lock = threading.Lock()
        self.counts = {}
        self.release = threading.Event()
        threading.Thread(target=self.serve_forever, daemon=True).start()

    @property
    def url(self):
        return f'http://127.0.0.1:{self.server_address[1]}'

    def stop(self):
        self.release.set()
        self.shutdown()
        self.server_close()


class ArtNetServer(http.server.ThreadingHTTPServer):
    """A Tesser device for host runs of test/e2e_services.py's Art-Net checks:
    the HTTP surface the script reads, and an Art-Net node on port 6454 that
    maps universe 0 as examples/idf/full does (channel 1 dims /led/brightness,
    channel 2 at 128 or above switches /led/on) and answers Art-Poll. It can
    lose DMX datagrams (`drop_dmx_brightness` with `drop_dmx_left` of them)
    and Polls (`drop_poll_left` of them), as the bench Wi-Fi loses some
    in bursts.

    The script binds its own socket to every address on the Art-Net port;
    while this server holds the exact 127.0.0.1 binding, a reply addressed
    there is delivered to it rather than to that wildcard socket, so a poll
    reply goes out from an unbound socket just after letting go of the
    binding (which comes back for the next packet).
    """

    daemon_threads = True
    NAME = 'fake-tesser'

    def __init__(self, drop_dmx_brightness=None, drop_dmx_left=0, drop_poll_left=0):
        super().__init__(('127.0.0.1', 0), self.Handler)
        self.lock = threading.Lock()
        self.brightness = 128
        self.on = False
        self.packets = 0
        self.universe = 0
        self.last_frame = None
        self.stopped = False
        self.udp_failed = False
        self.drop_dmx_brightness = drop_dmx_brightness
        self.drop_dmx_left = drop_dmx_left
        self.drop_poll_left = drop_poll_left
        self.http_thread = threading.Thread(target=self.serve_forever, daemon=True)
        self.http_thread.start()
        self.udp_thread = threading.Thread(target=self._udp, daemon=True)
        self.udp_thread.start()

    @property
    def url(self):
        return f'http://127.0.0.1:{self.server_address[1]}'

    def stop(self):
        self.stopped = True
        self.shutdown()
        self.server_close()
        self.http_thread.join(1)
        self.udp_thread.join(1)

    # ---- Art-Net on 6454 --------------------------------------------------

    def _udp(self):
        while not self.stopped:
            s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            try:
                s.bind(('127.0.0.1', 6454))
            except OSError:
                self.udp_failed = True
                s.close()  # as the success path below: no ResourceWarning at GC
                return
            s.settimeout(0.2)
            while not self.stopped:
                try:
                    data, addr = s.recvfrom(640)
                except socket.timeout:
                    continue
                except OSError:
                    break
                if not self._handle(data, addr, s):
                    break  # a poll reply closed s; rebind below
            s.close()

    def _handle(self, data, addr, s):
        """One datagram. False when it closed `s` (a poll reply)."""
        if len(data) < 12 or data[:8] != b'Art-Net\0':
            return True
        op = struct.unpack('<H', data[8:10])[0]
        if op == 0x5000:  # Art-DMX
            if len(data) < 18:
                return True
            universe = data[14] | (data[15] & 0x7F) << 8
            n = min(data[16] << 8 | data[17], len(data) - 18, 512)
            with self.lock:
                if (self.drop_dmx_brightness is not None and self.drop_dmx_left
                        and universe == 0 and n >= 2
                        and data[18] == self.drop_dmx_brightness):
                    # Lost on the way: neither applied nor counted, as a
                    # datagram the Wi-Fi dropped never reaches the device.
                    self.drop_dmx_left -= 1
                    return True
                self.packets += 1
                self.universe = universe
                self.last_frame = time.time()
                if universe == 0 and n >= 2:
                    self.brightness = data[18]
                    self.on = data[19] >= 128
            return True
        if op != 0x2000:  # Art-Poll
            return True
        if self.drop_poll_left:
            # Lost on the way: no reply, as a Poll the Wi-Fi dropped never
            # reaches the device. The socket stays bound for the re-poll.
            self.drop_poll_left -= 1
            return True
        s.close()
        reply = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            reply.sendto(self._poll_reply(), addr)
        finally:
            reply.close()
        # Loopback delivers later on macOS: with this port bound again before
        # that, on a busy machine, the reply came back here, not to the script.
        time.sleep(0.1)
        return False

    @staticmethod
    def _poll_reply():
        r = bytearray(239)
        r[0:8] = b'Art-Net\0'
        r[8:10] = struct.pack('<H', 0x2100)
        r[10:14] = socket.inet_aton('127.0.0.1')
        for at in (26, 44):  # short and long name, NUL padded
            r[at:at + len(ArtNetServer.NAME)] = ArtNetServer.NAME.encode()
        return bytes(r)

    # ---- HTTP ---------------------------------------------------------------

    class Handler(http.server.BaseHTTPRequestHandler):
        protocol_version = 'HTTP/1.1'

        def log_message(self, *args):
            pass

        def answer(self):
            n = int(self.headers.get('Content-Length') or 0)
            raw = self.rfile.read(n) if n else b''
            path = self.path[len('/api'):] if self.path.startswith('/api') else self.path
            dev = self.server
            status = 200
            with dev.lock:
                if self.command == 'PATCH' and path == '/led':
                    # The script's teardown restoring /led: apply the write,
                    # as the device would, so a later GET /led shows it.
                    try:
                        values = json.loads(raw)
                    except (ValueError, UnicodeDecodeError):
                        values = {}
                    if isinstance(values, dict):
                        if isinstance(values.get('brightness'), int) and not isinstance(values.get('brightness'), bool):
                            dev.brightness = values['brightness']
                        if isinstance(values.get('on'), bool):
                            dev.on = values['on']
                    body = json.dumps({'brightness': dev.brightness, 'on': dev.on}).encode()
                elif path == '/sys/auth/open':
                    body = b'true'
                elif path == '/led':
                    body = json.dumps({'brightness': dev.brightness, 'on': dev.on}).encode()
                elif path == '/sys/artnet/status/packets':
                    body = str(dev.packets).encode()
                elif path == '/sys/artnet/status':
                    age = -1 if dev.last_frame is None else int(time.time() - dev.last_frame)
                    body = json.dumps({'packets': dev.packets, 'universe': dev.universe,
                                       'age': age, 'received': dev.last_frame is not None}).encode()
                elif path == '/sys/name':
                    body = b'""'
                elif path == '/sys/network/host':
                    body = json.dumps(ArtNetServer.NAME).encode()
                else:
                    body = b'{"error": "not_found"}'
                    status = 404
            self.send_response(status)
            self.send_header('Content-Type', 'application/json')
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        do_GET = do_POST = do_PUT = do_PATCH = do_DELETE = answer


class DyingServer(http.server.ThreadingHTTPServer):
    """Answers its very first request, then stops answering at all: a device
    that is already unreachable when test_sleep's checks run, with no
    /sys/sleep to have accepted them."""

    daemon_threads = True

    class Handler(http.server.BaseHTTPRequestHandler):
        protocol_version = 'HTTP/1.1'

        def log_message(self, *args):
            pass

        def answer(self):
            n = int(self.headers.get('Content-Length') or 0)
            if n:
                self.rfile.read(n)
            with self.server.lock:
                first = not self.server.answered
                self.server.answered = True
            if first:
                body = b'{"state": "online"}'
                self.send_response(200)
                self.send_header('Content-Type', 'application/json')
                self.send_header('Content-Length', str(len(body)))
                self.end_headers()
                self.wfile.write(body)
            else:
                self.close_connection = True

        do_GET = do_POST = do_PUT = do_PATCH = do_DELETE = answer

    def __init__(self):
        super().__init__(('127.0.0.1', 0), self.Handler)
        self.lock = threading.Lock()
        self.answered = False
        threading.Thread(target=self.serve_forever, daemon=True).start()

    @property
    def url(self):
        return f'http://127.0.0.1:{self.server_address[1]}'

    def stop(self):
        self.shutdown()
        self.server_close()


def dead_port():
    """A port where nothing listens: connections are refused at once."""
    s = socket.socket()
    s.bind(('127.0.0.1', 0))
    port = s.getsockname()[1]
    s.close()
    return port


def dead_url():
    """An address where nothing listens: connections are refused at once."""
    return f'http://127.0.0.1:{dead_port()}'


GARBAGE = (200, 'application/json', b'<html>Internal error</html>')
EMPTY_ERROR = (500, '', b'')
JSON = (200, 'application/json', b'{"state": "online"}')
ONLINE = (200, 'application/json', b'"online"')
HTML_PAGE = (200, 'text/html', b'<html>Internal error</html>')


class GarblingServer(http.server.ThreadingHTTPServer):
    """Answers its `routes` for the first `warm` requests, then `garbled` on
    every later one: a device whose HTTP server starts failing mid-run, so a
    read that was healthy comes back as HTML on the next ask (DyingServer dies
    after one reply; this one garbles)."""

    daemon_threads = True

    class Handler(http.server.BaseHTTPRequestHandler):
        protocol_version = 'HTTP/1.1'

        def log_message(self, *args):
            pass

        def answer(self):
            n = int(self.headers.get('Content-Length') or 0)
            if n:
                self.rfile.read(n)
            path = self.path[len('/api'):] if self.path.startswith('/api') else self.path
            dev = self.server
            with dev.lock:
                dev.count += 1
                route = dev.routes.get(path, (200, 'application/json', b'null')) if dev.count <= dev.warm \
                    else dev.garbled
            status, ctype, body = route
            self.send_response(status)
            if ctype:
                self.send_header('Content-Type', ctype)
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        do_GET = do_POST = do_PUT = do_PATCH = do_DELETE = answer

    def __init__(self, routes=None, warm=1, garbled=HTML_PAGE):
        super().__init__(('127.0.0.1', 0), self.Handler)
        self.routes = dict(routes or {})
        self.warm = warm
        self.garbled = garbled
        self.count = 0
        self.lock = threading.Lock()
        threading.Thread(target=self.serve_forever, daemon=True).start()

    @property
    def url(self):
        return f'http://127.0.0.1:{self.server_address[1]}'

    def stop(self):
        self.shutdown()
        self.server_close()


class MqttFake(http.server.ThreadingHTTPServer):
    """A device's /sys/mqtt with mutable settings, for mqtt_begin/mqtt_end:
    GET answers the current settings (or fails when `read_ok` is false),
    PATCH merges its body into them. `routes` are fixed (status, content-type,
    payload) replies for other paths (a log endpoint, say); every reply closes
    the connection, so a ?sub stream that reads until EOF ends at once."""

    daemon_threads = True

    def __init__(self, settings=None, read_ok=True, routes=None):
        super().__init__(('127.0.0.1', 0), self.Handler)
        self.settings = dict(settings or {})
        self.read_ok = read_ok
        self.routes = dict(routes or {})
        self.lock = threading.Lock()
        threading.Thread(target=self.serve_forever, daemon=True).start()

    @property
    def url(self):
        return f'http://127.0.0.1:{self.server_address[1]}'

    def stop(self):
        self.shutdown()
        self.server_close()

    class Handler(http.server.BaseHTTPRequestHandler):
        protocol_version = 'HTTP/1.1'

        def log_message(self, *args):
            pass

        def answer(self):
            n = int(self.headers.get('Content-Length') or 0)
            body = self.rfile.read(n) if n else b''
            path = self.path[len('/api'):] if self.path.startswith('/api') else self.path
            dev = self.server
            with dev.lock:
                if path == '/sys/mqtt' and self.command == 'PATCH':
                    dev.settings.update(json.loads(body))
                    payload, status, ctype = b'{}', 200, 'application/json'
                elif path == '/sys/mqtt' and not dev.read_ok:
                    payload, status, ctype = b'', 500, 'application/json'
                elif path in dev.routes:
                    status, ctype, payload = dev.routes[path]
                else:
                    payload, status, ctype = json.dumps(dev.settings).encode(), 200, 'application/json'
            self.send_response(status)
            self.send_header('Content-Type', ctype)
            self.send_header('Content-Length', str(len(payload)))
            self.end_headers()
            self.wfile.write(payload)
            self.close_connection = True

        do_GET = do_POST = do_PUT = do_PATCH = do_DELETE = answer


class MqttBroker:
    """A small MQTT 3.1.1 broker for the host run of test/e2e_services.py: one
    client at a time, QoS0 pushes and PUBACKs for its QoS1 commands, no
    retained or session bookkeeping beyond the current {on, brightness} state
    and the base topic it lives at. Every /set publish is answered on its
    /result topic with a garbled payload (a gateway serving its error page
    instead of JSON) — the bug under test."""

    def __init__(self, garbled=HTML_PAGE[2], on_state=None):
        self.garbled = garbled
        self.on_state = on_state
        self.lock = threading.Lock()
        self.send_lock = threading.Lock()
        self.stopped = threading.Event()
        self.state = {'on': True, 'brightness': 128}
        self.base = None
        self.orig = None
        self.bases = []
        self.conn = None
        self.sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(('127.0.0.1', 0))
        self.sock.listen(5)
        threading.Thread(target=self._accept, daemon=True).start()
        threading.Thread(target=self._heartbeat, daemon=True).start()

    @property
    def port(self):
        return self.sock.getsockname()[1]

    def stop(self):
        self.stopped.set()
        with self.lock:
            conn, sock = self.conn, self.sock
            self.conn = self.sock = None
        for s in (conn, sock):
            if s is not None:
                s.close()

    def set_prefix(self, prefix):
        new = prefix or self.orig
        with self.lock:
            if not new or new == self.base:
                return
            old, self.base = self.base, new
        pairs = [(old + '/status', b'offline')] if old else []
        pairs += self._state_pairs()
        self._emit(pairs)

    def set_brightness(self, value):
        try:
            v = int(value)
        except (TypeError, ValueError):
            return
        with self.lock:
            self.state['brightness'] = v
            base = self.base
        if base is not None:
            self._emit([(base + '/led/brightness', str(v).encode())])
        self._changed()

    def restart(self):
        self._emit(self._state_pairs())

    def _changed(self):
        if self.on_state is not None:
            with self.lock:
                state = dict(self.state)
            self.on_state(state)

    def _state_pairs(self):
        with self.lock:
            base, brightness = self.base, str(self.state['brightness'])
        if base is None:
            return []
        return [(base + '/status', b'online'),
                (base + '/led/brightness', brightness.encode()),
                (base + '/sys/status/state', b'"online"')]

    def _emit(self, pairs):
        with self.lock:
            conn = self.conn
        if conn is None:
            return
        for topic, body in pairs:
            self._send(conn, self._publish_packet(topic, body))

    def _send(self, conn, data):
        with self.send_lock:
            try:
                conn.sendall(data)
            except OSError:
                pass

    @staticmethod
    def _publish_packet(topic, body):
        # QoS0 PUBLISH: the remaining length covers the length-prefixed topic
        # and the payload; there is no payload-length field, the payload is
        # whatever the remaining length leaves after the topic.
        t = topic.encode()
        rem = 2 + len(t) + len(body)
        length = bytes([rem]) if rem < 128 else bytes([(rem & 0x7f) | 0x80, rem >> 7])
        return b'\x30' + length + bytes([len(t) >> 8, len(t) & 0xff]) + t + body

    def _heartbeat(self):
        while not self.stopped.wait(1):
            with self.lock:
                base = self.base
            if base is not None:
                self._emit([(base + '/status', b'online')])

    @staticmethod
    def _packet_in(conn):
        try:
            first = conn.recv(1)
            if not first:
                return None
            kind, flags = first[0] >> 4, first[0] & 0x0f
            value, mult = 0, 1
            while True:
                part = conn.recv(1)
                if not part:
                    return None
                value += (part[0] & 0x7f) * mult
                if not part[0] & 0x80:
                    break
                mult *= 128
            body = b''
            while len(body) < value:
                chunk = conn.recv(value - len(body))
                if not chunk:
                    return None
                body += chunk
        except OSError:
            return None
        return kind, flags, body

    @staticmethod
    def _topic(body):
        n = body[0] << 8 | body[1]
        return body[2:2 + n].decode(), body[2 + n:]

    def _accept(self):
        sock = self.sock
        while not self.stopped.is_set():
            try:
                conn, _addr = sock.accept()
            except OSError:
                return
            with self.lock:
                old, self.conn = self.conn, conn
            if old is not None:
                old.close()
            threading.Thread(target=self._connloop, args=(conn,), daemon=True).start()

    def _connloop(self, conn):
        try:
            while not self.stopped.is_set():
                pkt = self._packet_in(conn)
                if pkt is None:
                    return
                kind, flags, body = pkt
                if kind == 0x1:       # CONNECT
                    self._send(conn, b'\x20\x02\x00\x00')
                elif kind == 0x8:     # SUBSCRIBE
                    self._subscribe(conn, body)
                elif kind == 0x3:     # PUBLISH
                    self._publish(conn, flags, body)
                elif kind == 0xc:     # PINGREQ
                    self._send(conn, b'\xd0\x00')
                elif kind == 0xe:     # DISCONNECT
                    return
        finally:
            conn.close()

    def _subscribe(self, conn, body):
        pid = body[0] << 8 | body[1]
        self._send(conn, b'\x90\x03' + bytes([pid >> 8, pid & 0xff]) + b'\x01')
        topic, _ = self._topic(body[2:])
        if not topic.endswith('/#'):
            return
        base = topic[:-2]
        with self.lock:
            if self.orig is None:
                self.orig = base
            if base not in self.bases:
                self.bases.append(base)
            if self.base is None:
                self.base = base
            push = base == self.base
        if push:
            self._emit(self._state_pairs())

    def _publish(self, conn, flags, body):
        qos = (flags >> 1) & 0x03
        topic, rest = self._topic(body)
        if qos > 0:
            pid = rest[0] << 8 | rest[1]
            payload = rest[2:]
            self._send(conn, b'\x40\x02' + bytes([pid >> 8, pid & 0xff]))
        else:
            payload = rest
        pairs = []
        if topic.endswith('/set'):
            stem, _, cmd = topic[:-4].rpartition('/')
            if cmd == 'brightness' and payload.strip().isdigit():
                with self.lock:
                    self.state['brightness'] = int(payload.strip())
                    value = str(self.state['brightness'])
                pairs.append((stem, value.encode()))
            elif cmd == 'on' and payload in (b'true', b'false'):
                with self.lock:
                    self.state['on'] = payload == b'true'
                pairs.append((stem, payload))
        pairs.append((topic[:-4] + '/result', self.garbled))
        self._emit(pairs)
        self._changed()


class UdpFake(http.server.ThreadingHTTPServer):
    """A Tesser device for host runs of test/e2e_udp.py: its HTTP surface and
    the UDP semantics behind /sys/udp/send, applied in-process to the peers
    so every wait_for passes on its first poll.

    Each fake binds its own 127.0.0.x address (the whole 127/8 is loopback),
    since the script unicasts by `to` = the peer's host. `flaky_led` closes
    that many /led GETs without a reply: one failed read, as a board's HTTP
    server occasionally gives. `lost_led_sets` answers that many POST /led/on
    with 200 without applying them: a set undone by a restart before the
    script read it back (/led/on isn't persisted, so the LED comes back as
    it was). `empty_host` answers that many /sys/network/host GETs with an
    empty body: the racy reply of soak 2026-11-29-2018 run 17.
    `empty_host_forever` answers every /sys/network/host GET with an empty
    body: the 2026-12-14 board whose host reply stayed empty for the whole
    window, so its name could not be read at all. `dead_status`
    closes that many /sys/udp/status GETs without a reply: run 14's board,
    dead to one read and answering the next run. `dead_end_status` closes one
    /sys/udp/status GET once the fake has taken a /sys/udp/send (the
    script's mid-run broadcasts come first, the end-of-run status reads
    last), the same transient at the end of the run. `drop_status_field`
    omits one field from every /sys/udp/status reply: a device whose
    registration for it was removed."""

    daemon_threads = True

    # UDP link header (TesserAPI DESIGN 10.7): magic, version|type, flags,
    # index/status, nonce, id, count, -, chunk, length.
    _UDP_HEADER = struct.Struct('<BBBBIIBBHI')
    _UDP_MAGIC, _UDP_VERSION = 0x54, 1

    def __init__(self, ip='127.0.0.1', name='a'):
        super().__init__((ip, 0), self.Handler)
        self.ip = ip
        self.name = name
        self.peers = []
        self.lock = threading.Lock()
        self.on = False
        self.brightness = 77
        self.seq_running = False
        self.received = 0
        self.dropped = 0
        self.requests = 0
        self.udp_nonce = random.getrandbits(32)
        self.udp_stopped = threading.Event()
        self.udp_sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.udp_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.udp_sock.bind((ip, 8484))
        self.udp_sock.settimeout(0.2)
        threading.Thread(target=self._udp_loop, daemon=True).start()
        self.flaky_led = 0
        self.lost_led_sets = 0
        self.empty_host = 0
        self.empty_host_forever = False
        self.dead_status = 0
        self.dead_end_status = 0
        self.drop_status_field = None
        self.sends = 0  # /sys/udp/send POSTs taken, for dead_end_status
        threading.Thread(target=self.serve_forever, daemon=True).start()

    @property
    def url(self):
        return f'http://{self.ip}:{self.server_address[1]}'

    def _udp_loop(self):
        """8484 as a board would: headerless datagrams dropped, framed
        single-fragment requests served (received and requests move, the
        reply goes back reliable and is acknowledged)."""
        while not self.udp_stopped.is_set():
            try:
                pkt, addr = self.udp_sock.recvfrom(2048)
            except socket.timeout:
                continue
            except OSError:
                return
            if len(pkt) < self._UDP_HEADER.size:
                with self.lock:
                    self.dropped += 1
                continue
            magic, vt, flags, _index, nonce, msg_id, count, _, _, _ = self._UDP_HEADER.unpack_from(pkt)
            if magic != self._UDP_MAGIC or vt >> 4 != self._UDP_VERSION or vt & 15 != 0 or count != 1:
                with self.lock:
                    self.dropped += 1
                continue
            try:
                env = json.loads(pkt[self._UDP_HEADER.size:])
            except ValueError:
                with self.lock:
                    self.dropped += 1
                continue
            with self.lock:
                self.received += 1
                self.requests += 1
                body = {'on': self.on, 'brightness': self.brightness} if env.get('path') == '/led' else {}
            self.udp_sock.sendto(self._UDP_HEADER.pack(
                self._UDP_MAGIC, self._UDP_VERSION << 4 | 1, 0, 0, nonce, msg_id, 0, 0, 0, 0), addr)
            reply = json.dumps({'id': env.get('id'), 'status': 'ok', 'body': body},
                               separators=(',', ':')).encode()
            self.udp_sock.sendto(self._UDP_HEADER.pack(
                self._UDP_MAGIC, self._UDP_VERSION << 4 | 0, 1, 0, self.udp_nonce, 1000,
                1, 0, len(reply), len(reply)) + reply, addr)

    def stop(self):
        self.udp_stopped.set()
        self.udp_sock.close()
        self.shutdown()
        self.server_close()

    class Handler(http.server.BaseHTTPRequestHandler):
        protocol_version = 'HTTP/1.1'

        def log_message(self, *args):
            pass

        def answer(self):
            n = int(self.headers.get('Content-Length') or 0)
            body = self.rfile.read(n) if n else b''
            path = self.path[len('/api'):] if self.path.startswith('/api') else self.path
            dev = self.server
            with dev.lock:
                flaky = dev.flaky_led > 0 and self.command == 'GET' and path == '/led'
                if flaky:
                    dev.flaky_led -= 1
                dead = dev.dead_status > 0 and self.command == 'GET' and path == '/sys/udp/status'
                if dead:
                    dev.dead_status -= 1
                end_dead = (dev.dead_end_status > 0 and dev.sends > 0
                            and self.command == 'GET' and path == '/sys/udp/status')
                if end_dead:
                    dev.dead_end_status -= 1
            if flaky or dead or end_dead:
                self.close_connection = True  # a failed read, not a state
                return
            status = 200
            if self.command == 'POST' and path == '/sys/udp/send':
                req = json.loads(body)
                with dev.lock:
                    dev.sends += 1
                to = req.get('to') or ''
                target = next((p for p in dev.peers if p.ip == to), None)
                if to and target is None:
                    payload, status = b'{"error": "bad_address"}', 422
                elif req.get('path') not in ('/led/on', '/led/brightness',
                                             '/sequencer/play', '/sequencer/stop'):
                    payload, status = b'{"error": "not_found"}', 404
                else:
                    value = json.loads(req.get('value') or 'null')
                    for t in (dev.peers if to == '' else [target]):
                        with t.lock:
                            if req['path'] == '/led/on':
                                t.on = value
                            elif req['path'] == '/led/brightness':
                                t.brightness = value
                            elif req['path'] == '/sequencer/play':
                                t.seq_running = True
                            else:
                                t.seq_running = False
                    payload = json.dumps(value).encode()  # the applied value, as a device answers
            elif self.command == 'POST' and path == '/led/on':
                with dev.lock:
                    if dev.lost_led_sets > 0:
                        dev.lost_led_sets -= 1
                    else:
                        dev.on = json.loads(body)
                payload = b'{}'
            elif path == '/sys/network/host':
                with dev.lock:
                    empty = dev.empty_host > 0 or dev.empty_host_forever
                    if dev.empty_host > 0:
                        dev.empty_host -= 1
                payload = b'' if empty else json.dumps(dev.name).encode()
            elif path == '/sys/network/hostname':
                payload = b'""'  # the setting, empty by default, as on a board
            elif path == '/sys/udp/status':
                with dev.lock:
                    st = {'running': True, 'failed': 0, 'calls': 0, 'callsFull': 0, 'callsPeak': 0,
                          'received': dev.received, 'dropped': dev.dropped, 'requests': dev.requests}
                st.pop(dev.drop_status_field, None)
                payload = json.dumps(st).encode()
            elif path == '/peers?depth=1':
                payload = json.dumps({d.name: {} for d in [dev] + dev.peers}).encode()
            elif path.startswith('/peers/') and path.endswith('/sys/status/state'):
                payload = b'"online"'
            elif path == '/led':
                with dev.lock:
                    payload = json.dumps({'on': dev.on, 'brightness': dev.brightness}).encode()
            elif path == '/sequencer/status':
                with dev.lock:
                    payload = json.dumps({'running': dev.seq_running}).encode()
            else:
                payload, status = b'{"error": "not_found"}', 404
            self.send_response(status)
            self.send_header('Content-Type', 'application/json')
            self.send_header('Content-Length', str(len(payload)))
            self.end_headers()
            self.wfile.write(payload)

        do_GET = do_POST = do_PUT = do_PATCH = do_DELETE = answer


class PtyLine:
    """A serial line for host runs of test/e2e_transfers.py's serial checks:
    a pty pair whose master half-answers every JSON envelope (its id only, no
    status or body), so the script's checks fail at once against a device
    past the port open. The test opens `path` with pyserial. In silent mode
    the master reads and discards every envelope without answering, so each
    of the script's envelopes waits out its full timeout, as WsHandler's
    ws='drop' does for the relay's line. In working mode the master answers
    the file round trip and the upload like a device would (the pty twin of
    WsHandler's 'working' mode): the upload's opening with a chunk size and
    each data chunk with what it has received, the uploaded bytes kept per
    (path, filename) so a download of the same file answers with them and a
    delete is answered ok, so a run's round trip and upload reach their
    success wording, and a download of /sys/backup/settings answers a
    JSON dict with its contentType while its upload answers
    restart: false, and a download of /sys/coredump answers a small
    canned blob (or not_found when coredump_present is false);
    every other envelope keeps its id-only answer."""

    def __init__(self, silent=False, working=False, coredump_present=True):
        master, slave = pty.openpty()
        self.path = os.ttyname(slave)
        os.close(slave)  # keep only the master; the test opens the tty by name
        self.master = master
        self.silent = silent
        self.working = working
        # Whether a /sys/coredump download answers the canned blob (the
        # device's stored dump) or not_found (no dump stored); the HTTP
        # side's /sys/coredumpPresent route says the same, and the two
        # must agree for the check to reach its wording.
        self.coredump_present = coredump_present
        self.files = {}  # 'working' mode: the uploaded bytes, (path, filename) -> bytes
        self.done = threading.Event()
        self.thread = threading.Thread(target=self._serve, daemon=True)
        self.thread.start()

    def _serve(self):
        buf = b''
        # The file names of the uploads and downloads this line opened (as
        # WsHandler keeps them per line): the data chunks and the later
        # download requests carry the path but not the name, so each
        # opening's name is remembered per path.
        open_names = {}
        dl_names = {}
        while not self.done.is_set():
            try:
                readable, _, _ = select.select([self.master], [], [], 0.1)
            except (OSError, ValueError):  # stop() closed the master
                return
            if not readable:
                continue
            try:
                chunk = os.read(self.master, 4096)
            except OSError:
                chunk = b''  # EIO: no slave is open (Linux)
            if not chunk:
                # No slave open: Linux raises EIO, macOS reads b'' at once.
                # The slave opens only after PtyLine() returns (the script
                # opens the port) and closes when the script ends; returning
                # here kills the reader before it ever sees data, and the
                # undrained master fills, leaving the slave's write blocked
                # for ever (write_timeout is None). Wait for a slave without
                # spinning: a closed slave makes select() report readable at
                # once, every time.
                time.sleep(0.02)
                continue
            if self.silent:
                continue  # the line stays open and never answers: discard it
            buf += chunk
            while b'\n' in buf:
                line, buf = buf.split(b'\n', 1)
                start = line.find(b'{')
                if start < 0:
                    continue
                try:
                    req = json.loads(line[start:])
                except ValueError:
                    continue
                reply = {'id': req.get('id')}
                if self.working:
                    op = req.get('op')
                    if op == 'upload':
                        # The upload like a device answers it (WsHandler's
                        # 'working' mode): the opening with a chunk size,
                        # each data chunk with what it has received, so the
                        # last chunk ends the upload (e2e_transfers.py's
                        # upload()).  The bytes are kept per (path,
                        # filename), so a download of the same file can
                        # answer with them.  One reader thread serves the
                        # line, so the dict needs no lock (WsServer's does:
                        # its lines run in server threads).
                        if 'offset' in req:
                            data = base64.b64decode(req.get('data') or '')
                            key = (req.get('path'), open_names.get(req.get('path')))
                            self.files[key] = self.files.get(key, b'') + data
                            reply['status'] = 'ok'
                            reply['body'] = {'received': req['offset'] + len(data)}
                            if req.get('path') == '/sys/backup/settings':
                                reply['body']['restart'] = False
                        else:
                            open_names[req.get('path')] = req.get('filename')
                            self.files[(req.get('path'), req.get('filename'))] = b''
                            reply['status'] = 'ok'
                            reply['body'] = {'chunk': req.get('size', 0), 'received': 0}
                            if req.get('path') == '/sys/backup/settings':
                                reply['body']['restart'] = False
                    elif op == 'download':
                        # The download like a device answers it: the file's
                        # bytes from the offset, base64, the last one ending
                        # it (e2e_transfers.py's download() reads 'data'
                        # until 'end').  The whole remainder in one answer:
                        # the host test's files are small.  The settings
                        # backup is path-scoped: a small JSON dict with its
                        # contentType, not whatever the upload kept.  The
                        # core dump is path-scoped the same way: a small
                        # canned blob, so a present dump downloads rather
                        # than answering not_found like a path nobody
                        # uploaded.
                        if req.get('path') == '/sys/backup/settings':
                            reply['status'] = 'ok'
                            reply['body'] = {
                                'data': base64.b64encode(
                                    b'{"sys":{"backup":{"restartAfter":false}}}').decode(),
                                'end': True,
                                'contentType': 'application/json'}
                        elif req.get('path') == '/sys/coredump' and self.coredump_present:
                            blob = b'fake core dump\n'
                            offset = req.get('offset', 0)
                            reply['status'] = 'ok'
                            reply['body'] = {'data': base64.b64encode(blob[offset:]).decode(),
                                             'end': True}  # the whole remainder in one answer
                        else:
                            if 'filename' in req:
                                dl_names[req.get('path')] = req['filename']
                            blob = self.files.get((req.get('path'), dl_names.get(req.get('path'))))
                            if blob is None:
                                reply['status'] = 'not_found'
                            else:
                                offset = req.get('offset', 0)
                                reply['status'] = 'ok'
                                reply['body'] = {'data': base64.b64encode(blob[offset:]).decode(),
                                                 'end': offset >= len(blob)}
                    elif op == 'set' and (req.get('path') or '').endswith('/sys/files/delete'):
                        # The delete like a device answers it: ok, and the
                        # file is gone (the script's delete set carries the
                        # name as its body).
                        for key in [k for k in self.files if k[1] == req.get('body')]:
                            del self.files[key]
                        reply['status'] = 'ok'
                try:
                    os.write(self.master, (json.dumps(reply) + '\n').encode())
                except OSError:
                    continue  # the slave closed (the script ended)

    def stop(self):
        self.done.set()
        # Join before closing the master: close() of an fd another thread is
        # selecting on does not reliably wake it, and the fd number is reused
        # at once, so the thread could select or read the next case's pty.
        # The select's 0.1 s timeout ends the wait.
        self.thread.join(timeout=2)
        try:
            os.close(self.master)
        except OSError:
            pass

"""Local-only fixture servers. No path is ever forwarded to another host."""

from contextlib import contextmanager, ExitStack
from dataclasses import dataclass
from email.parser import BytesParser
from email.policy import default
import gzip
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
import ssl
from tempfile import TemporaryDirectory
from threading import Thread
import time
from urllib.request import parse_http_list, parse_keqv_list

from h2.config import H2Configuration
from h2.connection import H2Connection
from h2.events import DataReceived, RequestReceived, StreamEnded, StreamReset

from certificates import certificates


@dataclass
class Reply:
    body: bytes = b"ok"
    status: int = 200
    headers: tuple = ()


def multipart_ok(content_type, body):
    data = b"Content-Type: " + content_type.encode() + b"\r\n\r\n" + body
    message = BytesParser(policy=default).parsebytes(data)
    parts = {p.get_param("name", header="content-disposition"): p for p in message.iter_parts()}
    return (set(parts) == {"name", "file"} and
            parts["name"].get_payload(decode=True) == b"alice" and
            parts["file"].get_filename() == "hello.txt" and
            parts["file"].get_payload(decode=True) == b"hello")


def digest(authorization):
    # Fixed test-only identity and nonce, GET /digest with qop=auth.
    challenge = 'Digest realm="local", nonce="fixture", algorithm=SHA-256, qop="auth"'
    if not authorization.startswith("Digest "):
        return Reply(b"", 401, (("www-authenticate", challenge),))
    fields = parse_keqv_list(parse_http_list(authorization[7:]))

    def hashed(text):
        return hashlib.sha256(text.encode()).hexdigest()

    user = hashed("alice:local:secret")
    target = hashed("GET:/digest")
    expected = hashed(f"{user}:fixture:{fields.get('nc')}:{fields.get('cnonce')}:auth:{target}")
    if fields.get("username") == "alice" and fields.get("response") == expected:
        return Reply()
    return Reply(b"invalid digest", 403)


def route(method, path, headers, body, version, second):
    if path in ("/303", "/307"):
        return Reply(b"", int(path[1:]), (("location", "/method"),))
    if path == "/method":
        return Reply(method.encode() + b":" + body)
    if path == "/digest":
        return digest(headers.get("authorization", ""))
    if path == "/ok":
        return Reply()
    if path == "/version":
        return Reply(version.encode())
    if path == "/echo":
        return Reply(body, 200, (("content-type", headers.get("content-type", "application/octet-stream")),))
    if path == "/multipart":
        if multipart_ok(headers.get("content-type", ""), body):
            return Reply()
        return Reply(b"invalid multipart", 400)
    if path == "/redirect":
        return Reply(b"", 302, (("location", "/ok"), ("set-cookie", "sid=abc; Path=/")))
    if path == "/cross":
        return Reply(b"", 302, (("location", second + "/auth-header"),))
    if path == "/loop":
        return Reply(b"", 302, (("location", "/loop"),))
    if path == "/cookie":
        return Reply(headers.get("cookie", "").encode())
    if path == "/auth-header":
        return Reply(headers.get("authorization", "").encode())
    if path == "/basic":
        if headers.get("authorization") == "Basic YWxpY2U6c2VjcmV0":
            return Reply()
        return Reply(b"denied", 401, (("www-authenticate", 'Basic realm="local"'),))
    if path == "/gzip":
        return Reply(gzip.compress(b"compressed", mtime=0), 200, (("content-encoding", "gzip"),))
    if path == "/slow":
        time.sleep(1)
        return Reply()
    if path == "/large":
        return Reply(b"x" * 262144)
    if path == "/duplicates":
        return Reply(b"ok", 200, (("x-demo", "one"), ("x-demo", "two")))
    if path == "/status/404":
        return Reply(b"missing", 404)
    if path.startswith("/query?"):
        return Reply(path.partition("?")[2].encode())
    return Reply(b"unknown fixture", 404)


class Handler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *_):
        pass

    def handle(self):
        if self.server.tls and self.connection.selected_alpn_protocol() == "h2":
            H2Session(self.connection, self.server).run()
        else:
            super().handle()

    def request_body(self):
        if self.headers.get("Transfer-Encoding", "").lower() == "chunked":
            chunks = bytearray()
            while True:
                size = int(self.rfile.readline(128).split(b";")[0], 16)
                if not size:
                    self.rfile.readline(2)
                    return bytes(chunks)
                chunks += self.rfile.read(size)
                if self.rfile.read(2) != b"\r\n":
                    raise ValueError("bad chunk terminator")
        return self.rfile.read(int(self.headers.get("Content-Length", "0")))

    def do_CONNECT(self):
        self.send_error(403, "Tunneling disabled")

    def do_GET(self):
        body = self.request_body()
        path = self.path
        if self.server.proxy:
            # An absolute request-target proves that the client used the proxy.
            if path != self.server.proxy + "/proxy":
                self.send_error(400)
                return
            path = "/proxy"
            reply = Reply(b"proxied")
        elif path == "/connection":
            # A single Handler instance serves all requests on a persistent socket.
            self.counter = getattr(self, "counter", 0) + 1
            reply = Reply(str(self.counter).encode())
        elif path in ("/chunked", "/bad-length", "/conflict", "/bad-chunk"):
            payload = {
                "/chunked": b"Transfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n6\r\n world\r\n0\r\n\r\n",
                "/bad-length": b"Content-Length: 20\r\n\r\nshort",
                "/conflict": b"Content-Length: 2\r\nContent-Length: 3\r\n\r\nok",
                "/bad-chunk": b"Transfer-Encoding: chunked\r\n\r\nZ\r\n",
            }[path]
            self.close_connection = True
            self.server.trace.append((self.command, path, self.protocol_version, 200))
            self.wfile.write(b"HTTP/1.1 200 OK\r\nConnection: close\r\n" + payload)
            return
        else:
            headers = {k.lower(): v for k, v in self.headers.items()}
            reply = route(self.command, path, headers, body, self.protocol_version, self.server.second)
        self.server.trace.append((self.command, path, self.protocol_version, reply.status))
        self.send_response(reply.status)
        self.send_header("content-length", str(len(reply.body)))
        for name, value in reply.headers:
            self.send_header(name, value)
        self.end_headers()
        if self.command != "HEAD":
            self.wfile.write(reply.body)

    do_POST = do_PUT = do_PATCH = do_DELETE = do_HEAD = do_OPTIONS = do_GET


class H2Session:
    """An isolated state machine per socket, including stream coordination."""

    def __init__(self, sock, server):
        self.sock = sock
        self.server = server
        self.conn = H2Connection(config=H2Configuration(client_side=False, header_encoding="utf-8"))
        self.requests = {}
        self.pending = {}
        self.pair = {}
        self.hold = self.peer = None

    def run(self):
        self.conn.initiate_connection()
        self.sock.sendall(self.conn.data_to_send())
        while data := self.sock.recv(65536):
            for event in self.conn.receive_data(data):
                if isinstance(event, RequestReceived):
                    self.requests[event.stream_id] = (dict(event.headers), bytearray())
                elif isinstance(event, DataReceived):
                    self.requests[event.stream_id][1].extend(event.data)
                    self.conn.acknowledge_received_data(event.flow_controlled_length, event.stream_id)
                elif isinstance(event, StreamEnded):
                    self.respond(event.stream_id)
                elif isinstance(event, StreamReset):
                    self.reset(event.stream_id)
            self.send_available()
            self.sock.sendall(self.conn.data_to_send())

    def send_available(self):
        for stream, data in list(self.pending.items()):
            while data:
                size = min(self.conn.local_flow_control_window(stream),
                           self.conn.max_outbound_frame_size, len(data))
                if size <= 0:
                    break
                self.conn.send_data(stream, data[:size], end_stream=size == len(data))
                data = data[size:]
            if data:
                self.pending[stream] = data
            else:
                del self.pending[stream]

    def reset(self, stream):
        self.pending.pop(stream, None)
        self.requests.pop(stream, None)
        if stream == self.hold:
            if self.peer is not None:
                self.pending[self.peer] = b"survived"
            self.hold = self.peer = None
        elif stream == self.peer:
            self.peer = None

    def respond(self, stream):
        headers, body = self.requests.pop(stream)
        path = headers[":path"]
        method = headers[":method"]
        if path in ("/pair/a", "/pair/b"):
            self.pair[path] = stream
            if len(self.pair) == 2:
                for target in self.pair.values():
                    self.conn.send_headers(target, [(":status", "200")])
                    self.pending[target] = b"paired"
                self.pair.clear()
            return
        if path == "/hold":
            self.hold = stream
            self.conn.send_headers(stream, [(":status", "200")])
            self.conn.send_data(stream, b"waiting")
            return
        if path == "/peer" and self.hold is not None:
            self.peer = stream
            self.conn.send_headers(stream, [(":status", "200")])
            return
        if path == "/peer":
            reply = Reply(b"no active sibling", 409)
        elif path == "/goaway":
            self.conn.send_headers(stream, [(":status", "200")])
            self.conn.send_data(stream, b"bye", end_stream=True)
            self.conn.close_connection(last_stream_id=stream)
            return
        else:
            reply = route(method, path, headers, bytes(body), "HTTP/2", self.server.second)
        self.server.trace.append((method, path, "HTTP/2", reply.status))
        response = [(":status", str(reply.status)), ("content-length", str(len(reply.body)))]
        empty = not reply.body or method == "HEAD"
        self.conn.send_headers(stream, response + list(reply.headers), end_stream=empty)
        if not empty:
            self.pending[stream] = reply.body


class Server(ThreadingHTTPServer):
    def __init__(self, trace, tls=None, proxy=False, second=""):
        super().__init__(("127.0.0.1", 0), Handler)
        self.trace, self.tls, self.proxy, self.second = trace, tls, proxy, second
        self.base = f"{'https' if tls else 'http'}://127.0.0.1:{self.server_port}"

    def finish_request(self, sock, addr):
        sock.settimeout(15)
        try:
            if self.tls:
                with self.tls.wrap_socket(sock, server_side=True) as secure:
                    super().finish_request(secure, addr)
            else:
                super().finish_request(sock, addr)
        except (ConnectionError, TimeoutError, ssl.SSLError):
            # Rejected test certificates, canceled requests and idle clients.
            pass


@contextmanager
def servers():
    with TemporaryDirectory(prefix="httpx-fixtures-") as tmp, ExitStack() as stack:
        contexts = certificates(Path(tmp))
        trace = []

        def start(*args, **kwargs):
            server = stack.enter_context(Server(trace, *args, **kwargs))
            thread = Thread(target=server.serve_forever, args=(.05,), daemon=True)
            thread.start()
            stack.callback(thread.join)
            stack.callback(server.shutdown)
            return server.base

        second = start()
        http = start(second=second)
        yield [http, start(contexts["h2"]), start(contexts["h1"]),
               str(Path(tmp) / "trusted.pem"), start(proxy=http), start(contexts["untrusted"]),
               start(contexts["expired"]), start(contexts["wrong"]), second], trace

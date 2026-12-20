"""The HTTPS server (limits on connections) and the port-80 redirect."""
import http.server
import json
import re
import ssl
import threading

from .broker_client import broker
from .config import MAX_CONNECTIONS, MAX_PER_ADDRESS, PORT, REQUEST_TIMEOUT
from .handler import Handler


class RedirectHandler(Handler):
    """Plain HTTP (port 80). Browsers asking for a page are sent to HTTPS. Nothing else is accepted: no
    sign-in, no form, no API call, so nothing is redirected with its body. A request carrying the valid API
    token has already sent it unencrypted, so that token is replaced (the client must then be fixed)."""

    def refuse(self):
        token = self.given_token()
        leaked = bool(token) and broker("http_token", token=token, ip=self.client_address[0])
        msg = "Use https:// - plain HTTP is not accepted for sign-in, forms or the API."
        if leaked:
            msg += (" The API token sent here travelled unencrypted and has been replaced: get the new one from "
                    "Device settings and use https:// in the client.")
        self.close_connection = True
        self.send(403, json.dumps({"error": msg}) + "\n", "application/json", [("Connection", "close")])

    def do_GET(self):
        if self.given_token() or self.path.startswith("/api/"):
            return self.refuse()
        host = self.headers.get("Host", "")
        if not re.match(r"^[A-Za-z0-9.-]{1,253}(:\d{1,5})?$", host):
            host = self.connection.getsockname()[0]  # no usable Host header: the address it came in on
        host = host.rsplit(":", 1)[0] if host.count(":") == 1 else host
        if PORT != 443:
            host += ":%d" % PORT
        self.send_response(301)
        self.send_header("Location", "https://%s%s" % (host, self.path if self.path.startswith("/") else "/"))
        self.send_header("Content-Length", "0")
        self.send_header("Connection", "close")
        self.end_headers()

    do_HEAD = do_GET
    do_POST = do_PUT = do_DELETE = do_PATCH = refuse


class Server(http.server.ThreadingHTTPServer):
    """At most MAX_CONNECTIONS handled at once (shared by both ports), MAX_PER_ADDRESS from one address. With
    tls, the handshake runs in the connection's own thread under REQUEST_TIMEOUT, so a slow client can't
    hold up the others."""
    daemon_threads = True
    allow_reuse_address = True
    request_queue_size = 64
    conn_lock = threading.Lock()
    conns = {}  # address -> connections being handled

    def __init__(self, addr, handler, tls=None):
        self.tls = tls
        super().__init__(addr, handler)

    def _release(self, ip):
        with self.conn_lock:
            self.conns[ip] -= 1
            if not self.conns[ip]:
                del self.conns[ip]

    def process_request(self, request, client_address):
        ip = client_address[0]
        with self.conn_lock:
            busy = sum(self.conns.values()) >= MAX_CONNECTIONS or self.conns.get(ip, 0) >= MAX_PER_ADDRESS
            if not busy:
                self.conns[ip] = self.conns.get(ip, 0) + 1
        if busy:
            self.shutdown_request(request)  # too many at once: drop this one
            return
        try:
            super().process_request(request, client_address)
        except Exception:
            self._release(ip)
            raise

    def process_request_thread(self, request, client_address):
        try:
            super().process_request_thread(request, client_address)
        finally:
            self._release(client_address[0])

    def finish_request(self, request, client_address):
        request.settimeout(REQUEST_TIMEOUT)
        if not self.tls:
            return super().finish_request(request, client_address)
        try:
            conn = self.tls.wrap_socket(request, server_side=True)
        except (ssl.SSLError, OSError):
            return  # not TLS, a refused certificate, or too slow
        try:
            self.RequestHandlerClass(conn, client_address, self)
        finally:
            conn.close()

    def handle_error(self, request, client_address):
        pass  # broken connections are normal (browsers, port scans)

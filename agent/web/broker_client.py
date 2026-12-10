"""The local socket between the front end and the broker: messages and the client side."""
import json
import socket
import struct

from .config import BROKER_SOCK
from .util import log


def send_msg(sock, obj):
    data = json.dumps(obj).encode()
    sock.sendall(struct.pack("!I", len(data)) + data)


def _recv_exact(sock, n):
    buf = bytearray()
    while len(buf) < n:
        chunk = sock.recv(min(n - len(buf), 1 << 20))
        if not chunk:
            raise ConnectionError("closed")
        buf += chunk
    return bytes(buf)


def recv_msg(sock, limit):
    (n,) = struct.unpack("!I", _recv_exact(sock, 4))
    if n > limit:
        raise ValueError("message too large")
    return json.loads(_recv_exact(sock, n))


def broker(op, **args):
    """Front end: ask the broker. None if it can't be reached."""
    try:
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
            s.settimeout(300)
            s.connect(BROKER_SOCK)
            send_msg(s, dict(args, op=op))
            return recv_msg(s, 16 << 20)
    except (OSError, ValueError, ConnectionError) as e:
        log("broker %s: %s" % (op, e))
        return None

"""A small D-Bus connection in standard-library Python, for pindi-bt-remote (BlueZ): method calls, objects that
answer calls, and signals. No python3-dbus or python3-gi, so a software update installed without internet access
brings everything the Bluetooth remote needs (BlueZ itself comes with Raspberry Pi OS).

The wire format is the D-Bus specification's (dbus.freedesktop.org/doc/dbus-specification.html), little-endian:
Bus().call(destination, path, interface, member, signature, args) returns the reply's values; an object is
anything with a `methods` dict {(interface, member): (in_signature, out_signature, function)} put into
bus.objects[path]. Values: int, bool, float, str, bytes (ay), list, dict, tuple (structs); a variant written is a
Variant(signature, value), a variant read is its value."""
import os
import select
import socket
import struct
import time

SYSTEM_BUS = "unix:path=/run/dbus/system_bus_socket"
CALL, RETURN, ERROR, SIGNAL = 1, 2, 3, 4
NO_REPLY = 1
PATH, INTERFACE, MEMBER, ERROR_NAME, REPLY_SERIAL, DESTINATION, SENDER, SIGNATURE = range(1, 9)
ALIGN = {"y": 1, "b": 4, "n": 2, "q": 2, "i": 4, "u": 4, "x": 8, "t": 8, "d": 8, "h": 4, "s": 4, "o": 4, "g": 1,
         "a": 4, "(": 8, "{": 8, "v": 1}
FIXED = {"y": "B", "b": "I", "n": "h", "q": "H", "i": "i", "u": "I", "x": "q", "t": "Q", "d": "d", "h": "I"}


class DBusError(Exception):
    """An error reply (raised by call), or one to send (raised by an object's method)."""

    def __init__(self, name, text=""):
        super().__init__("%s: %s" % (name, text) if text else name)
        self.name, self.text = name, text


class Variant:
    __slots__ = ("sig", "value")

    def __init__(self, sig, value):
        self.sig, self.value = sig, value

    def __repr__(self):
        return "Variant(%r, %r)" % (self.sig, self.value)


def split(sig):
    """A signature's complete types: "sa{sv}as" -> ["s", "a{sv}", "as"]."""
    out, i = [], 0
    while i < len(sig):
        j = _end(sig, i)
        out.append(sig[i:j])
        i = j
    return out


def _end(sig, i):
    c = sig[i]
    if c == "a":
        return _end(sig, i + 1)
    if c in "({":
        close, i = ")" if c == "(" else "}", i + 1
        while sig[i] != close:
            i = _end(sig, i)
        return i + 1
    if c not in ALIGN:
        raise DBusError("org.freedesktop.DBus.Error.InvalidSignature", sig)
    return i + 1


class Writer:
    def __init__(self):
        self.buf = bytearray()

    def pad(self, n):
        self.buf += bytes(-len(self.buf) % n)

    def put(self, t, v):
        c = t[0]
        self.pad(ALIGN[c])
        if c in FIXED:
            self.buf += struct.pack("<" + FIXED[c], float(v) if c == "d" else int(v))
        elif c in "so":
            b = v.encode()
            self.buf += struct.pack("<I", len(b)) + b + b"\0"
        elif c == "g":
            b = v.encode()
            self.buf += bytes([len(b)]) + b + b"\0"
        elif c == "v":
            self.put("g", v.sig)
            self.put(v.sig, v.value)
        elif c == "a":
            at = len(self.buf)
            self.buf += bytes(4)
            et = t[1:]
            self.pad(ALIGN[et[0]])  # the padding to the first element is not part of the length
            start = len(self.buf)
            if et == "y":
                self.buf += bytes(v)
            elif et[0] == "{":
                kt, vt = split(et[1:-1])
                for k, x in v.items():
                    self.pad(8)
                    self.put(kt, k)
                    self.put(vt, x)
            else:
                for x in v:
                    self.put(et, x)
            struct.pack_into("<I", self.buf, at, len(self.buf) - start)
        elif c == "(":
            for st, x in zip(split(t[1:-1]), v):
                self.put(st, x)


class Reader:
    def __init__(self, buf, pos=0):
        self.buf, self.pos = buf, pos  # alignment counts from the start of buf (a message, or its body)

    def get(self, t):
        c = t[0]
        self.pos += -self.pos % ALIGN[c]
        if c in FIXED:
            f = "<" + FIXED[c]
            (v,) = struct.unpack_from(f, self.buf, self.pos)
            self.pos += struct.calcsize(f)
            return bool(v) if c == "b" else v
        if c in "so":
            (n,) = struct.unpack_from("<I", self.buf, self.pos)
            v = bytes(self.buf[self.pos + 4:self.pos + 4 + n]).decode("utf-8", "replace")
            self.pos += n + 5
            return v
        if c == "g":
            n = self.buf[self.pos]
            v = bytes(self.buf[self.pos + 1:self.pos + 1 + n]).decode("ascii", "replace")
            self.pos += n + 2
            return v
        if c == "v":
            return self.get(self.get("g"))
        if c == "a":
            (n,) = struct.unpack_from("<I", self.buf, self.pos)
            self.pos += 4
            et = t[1:]
            self.pos += -self.pos % ALIGN[et[0]]
            end = self.pos + n
            if et == "y":
                v = bytes(self.buf[self.pos:end])
                self.pos = end
                return v
            if et[0] == "{":
                kt, vt = split(et[1:-1])
                d = {}
                while self.pos < end:
                    self.pos += -self.pos % 8
                    k = self.get(kt)
                    d[k] = self.get(vt)
                return d
            out = []
            while self.pos < end:
                out.append(self.get(et))
            return out
        return tuple(self.get(st) for st in split(t[1:-1]))  # "("


def encode(mtype, serial, fields, sig="", args=(), flags=0):
    """One message: fields {PATH: Variant("o", ...), ...}."""
    body = Writer()
    for t, a in zip(split(sig), args):
        body.put(t, a)
    if sig:
        fields = dict(fields, **{str(SIGNATURE): Variant("g", sig)})
    head = Writer()
    head.buf += struct.pack("<cBBBII", b"l", mtype, flags, 1, len(body.buf), serial)
    head.put("a(yv)", sorted((int(k), v) for k, v in fields.items()))
    head.pad(8)
    return bytes(head.buf + body.buf)


def decode(buf):
    """(message, its length) from the start of buf, or None while it is incomplete. A message is a dict:
    type, flags, serial, fields {code: value}, args."""
    if len(buf) < 16:
        return None
    if buf[:1] != b"l":
        raise DBusError("org.freedesktop.DBus.Error.Failed", "big-endian messages are not supported")
    blen, serial, flen = struct.unpack_from("<III", buf, 4)
    body = 16 + flen + (-(16 + flen) % 8)
    if len(buf) < body + blen:
        return None
    fields = dict(Reader(buf, 12).get("a(yv)"))
    r = Reader(bytes(buf[body:body + blen]))
    args = [r.get(t) for t in split(fields.get(SIGNATURE, ""))]
    return {"type": buf[1], "flags": buf[2], "serial": serial, "fields": fields, "args": args}, body + blen


def connect(address):
    """A socket to the first unix: address of a D-Bus address list."""
    for entry in address.split(";"):
        kind, _, rest = entry.partition(":")
        if kind != "unix":
            continue
        kv = dict(p.split("=", 1) for p in rest.split(",") if "=" in p)
        path = kv.get("path") or ("\0" + kv["abstract"] if "abstract" in kv else None)
        if path:
            s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            s.connect(path)
            return s
    raise DBusError("org.freedesktop.DBus.Error.BadAddress", address)


class Bus:
    def __init__(self, address=None):
        self.sock = connect(address or os.environ.get("DBUS_SYSTEM_BUS_ADDRESS") or SYSTEM_BUS)
        self.sock.sendall(b"\0AUTH EXTERNAL " + str(os.getuid()).encode().hex().encode() + b"\r\n")
        line = b""
        while not line.endswith(b"\r\n"):
            c = self.sock.recv(1)
            if not c:
                raise DBusError("org.freedesktop.DBus.Error.AuthFailed", "the bus closed the connection")
            line += c
        if not line.startswith(b"OK "):
            raise DBusError("org.freedesktop.DBus.Error.AuthFailed", line.decode("ascii", "replace").strip())
        self.sock.sendall(b"BEGIN\r\n")
        self.buf, self.inbox, self.replies, self.serial = bytearray(), [], {}, 0
        self.objects = {}  # path: object with .methods
        self.on_signal = None  # function(message) for signals (AddMatch to get any)
        self.current = None  # the call an object's method is answering
        self.name = self.call("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "Hello")[0]

    def fileno(self):
        return self.sock.fileno()

    def send(self, mtype, fields, sig="", args=(), flags=0):
        self.serial += 1
        self.sock.sendall(encode(mtype, self.serial, fields, sig, args, flags))
        return self.serial

    def call(self, dest, path, iface, member, sig="", args=(), timeout=25):
        """The reply's values (a list); objects' calls that arrive meanwhile are answered."""
        serial = self.send(CALL, {PATH: Variant("o", path), INTERFACE: Variant("s", iface),
                                  MEMBER: Variant("s", member), DESTINATION: Variant("s", dest)}, sig, args)
        deadline = time.monotonic() + timeout
        while True:
            m = self.replies.pop(serial, None)
            if m is None and self.inbox:
                m = self.inbox.pop(0)
                if m["type"] in (RETURN, ERROR) and m["fields"].get(REPLY_SERIAL) != serial:
                    self.replies[m["fields"].get(REPLY_SERIAL)] = m  # an outer call's (from inside a method)
                    continue
                if m["type"] not in (RETURN, ERROR):
                    self.dispatch(m)
                    continue
            if m is not None:
                if m["type"] == ERROR:
                    text = m["args"][0] if m["args"] and isinstance(m["args"][0], str) else ""
                    raise DBusError(m["fields"].get(ERROR_NAME, "org.freedesktop.DBus.Error.Failed"), text)
                return m["args"]
            if not self.fill(deadline - time.monotonic()):
                raise DBusError("org.freedesktop.DBus.Error.NoReply", "no reply to %s.%s" % (iface, member))

    def signal(self, path, iface, member, sig="", args=()):
        self.send(SIGNAL, {PATH: Variant("o", path), INTERFACE: Variant("s", iface), MEMBER: Variant("s", member)},
                  sig, args)

    def fill(self, timeout):
        """Read what arrived within timeout seconds into the inbox: whether anything did."""
        if not select.select([self.sock], [], [], max(0.0, timeout))[0]:
            return False
        data = self.sock.recv(65536)
        if not data:
            raise DBusError("org.freedesktop.DBus.Error.Disconnected", "the bus closed the connection")
        self.buf += data
        while True:
            got = decode(self.buf)
            if not got:
                return True
            del self.buf[:got[1]]
            self.inbox.append(got[0])

    def process(self, timeout=0.0):
        """Answer the calls and pass on the signals that arrived (within timeout seconds)."""
        self.fill(timeout)
        while self.inbox:
            self.dispatch(self.inbox.pop(0))

    def dispatch(self, m):
        if m["type"] == SIGNAL:
            if self.on_signal:
                self.on_signal(m)
            return
        if m["type"] != CALL:
            if len(self.replies) < 64:  # the reply to a call that gave up waiting: dropped
                self.replies[m["fields"].get(REPLY_SERIAL)] = m
            return
        f = m["fields"]
        reply = {REPLY_SERIAL: Variant("u", m["serial"])}
        if SENDER in f:
            reply[DESTINATION] = Variant("s", f[SENDER])
        self.current = m
        try:
            obj = self.objects.get(f.get(PATH))
            if obj is None:
                raise DBusError("org.freedesktop.DBus.Error.UnknownObject", "no object %s" % f.get(PATH))
            iface, member = f.get(INTERFACE), f.get(MEMBER)
            if (iface, member) == ("org.freedesktop.DBus.Introspectable", "Introspect"):
                entry = ("", "s", lambda: introspect(obj))
            else:
                entry = obj.methods.get((iface, member)) or (next(
                    (e for (i, n), e in obj.methods.items() if n == member), None) if iface is None else None)
            if entry is None:
                raise DBusError("org.freedesktop.DBus.Error.UnknownMethod", "no method %s.%s" % (iface, member))
            in_sig, out_sig, fn = entry
            if f.get(SIGNATURE, "") != in_sig:
                raise DBusError("org.freedesktop.DBus.Error.InvalidArgs", "expected (%s)" % in_sig)
            out = fn(*m["args"])
            values = [] if not out_sig else [out] if len(split(out_sig)) == 1 else list(out)
            if not m["flags"] & NO_REPLY:
                self.send(RETURN, reply, out_sig, values)
        except Exception as e:  # noqa: BLE001 (any failure is an error reply, not the end of the connection)
            if not m["flags"] & NO_REPLY:
                err = e if isinstance(e, DBusError) else DBusError("org.freedesktop.DBus.Error.Failed", str(e))
                self.send(ERROR, dict(reply, **{str(ERROR_NAME): Variant("s", err.name)}), "s", [err.text])
        finally:
            self.current = None


def introspect(obj):
    """The interfaces and methods of an object, as introspection XML (for busctl and the like)."""
    ifaces = {}
    for (iface, member), (in_sig, out_sig, _) in obj.methods.items():
        args = "".join('<arg type="%s" direction="in"/>' % t for t in split(in_sig)) + \
            "".join('<arg type="%s" direction="out"/>' % t for t in split(out_sig))
        ifaces.setdefault(iface, []).append('<method name="%s">%s</method>' % (member, args))
    return "<node>%s</node>" % "".join('<interface name="%s">%s</interface>' % (i, "".join(ms))
                                       for i, ms in ifaces.items())

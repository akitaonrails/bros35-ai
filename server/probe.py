#!/usr/bin/env python3
# Is a bros35-server reachable? Connects to its game server (plain WebSocket, no TLS), does the PRUDP SYN/CONNECT
# handshake the game does, and says whether it answered - from another network, this checks the server's port
# forwarding (docs/server.md). Usage: probe.py <server address> [port, default 42400]
import hashlib, hmac, os, socket, struct, sys

host, port = sys.argv[1], int(sys.argv[2]) if len(sys.argv) > 2 else 42400
s = socket.create_connection((host, port), timeout=8)
key = __import__("base64").b64encode(os.urandom(16)).decode()
s.sendall((f"GET / HTTP/1.1\r\nHost: {host}\r\nUpgrade: websocket\r\nConnection: upgrade\r\n"
           f"Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\nSec-WebSocket-Protocol: NEX\r\n\r\n").encode())
buf = b""
while b"\r\n\r\n" not in buf:
    d = s.recv(4096)
    if not d:
        print("FAIL: the server closed the connection during the WebSocket upgrade"); sys.exit(1)
    buf += d
head = buf.split(b"\r\n")[0]
print("upgrade:", head.decode(errors="replace"))
if b" 101 " not in head:
    print("FAIL: no 101 Switching Protocols"); sys.exit(1)
buf = buf.split(b"\r\n\r\n", 1)[1]


def ws_send(data):
    m = os.urandom(4)
    n = len(data)
    h = bytes([0x82]) + (bytes([0x80 | n]) if n < 126 else bytes([0x80 | 126]) + struct.pack(">H", n))
    s.sendall(h + m + bytes(b ^ m[i & 3] for i, b in enumerate(data)))


def ws_recv():
    global buf
    def need(k):
        global buf
        while len(buf) < k:
            d = s.recv(65536)
            if not d: raise EOFError
            buf += d
    need(2)
    ln, hh = buf[1] & 0x7F, 2
    if ln == 126: need(4); ln = struct.unpack(">H", buf[2:4])[0]; hh = 4
    need(hh + ln)
    d = buf[hh:hh + ln]; buf = buf[hh + ln:]
    return d


def prudp(ptype, flags, seq, opts=b"", payload=b""):
    tf = flags << 4 | ptype
    return bytes([0x80, len(opts)]) + struct.pack("<H", len(payload)) + bytes([0xAA, 0x1F, 0x01, 0]) + \
        struct.pack("<HH", tf, seq) + opts + payload


def parse(d):
    ol = d[1]
    tf = struct.unpack_from("<H", d, 8)[0]
    return tf & 15, tf >> 4, d[12:12 + ol]


ws_send(prudp(0, 0x004, 0, opts=b"\x00\x04" + struct.pack("<I", 6)))  # SYN
d = ws_recv()
t, f, o = parse(d)
if t != 0 or not (f & 0x001):
    print(f"FAIL: expected SYN-ACK, got type {t} flags {hex(f)}"); sys.exit(1)
print("SYN-ACK received from the game server")
srv = o[o.index(b"\x01\x10") + 2:][:16] if b"\x01\x10" in o else b"\x00" * 16
k = hashlib.md5(b"0a69c592").digest()
lite = hmac.new(k, k + srv, "md5").digest()
ws_send(prudp(1, 0x006, 1, opts=b"\x00\x04" + struct.pack("<I", 5) + b"\x80\x10" + lite))  # CONNECT
d = ws_recv()
t, f, o = parse(d)
if t == 1 and (f & 0x001):
    print("CONNECT-ACK received -> PASS: the server is reachable and answers as the game expects")
    sys.exit(0)
print(f"partial: got type {t} flags {hex(f)} after CONNECT")
sys.exit(2)

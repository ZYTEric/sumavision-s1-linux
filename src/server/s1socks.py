"""s1socks - loopback SOCKS5 (CONNECT only) over the S1 agent pool.

Policy lives here, not on the box:
  * domain must match ALLOW_EXACT / ALLOW_SUFFIX (默认 example.edu.cn，换成自己的校内域名)
  * literal IP must sit in the campus ranges below
  * anything else -> REP 0x02 connection not allowed by ruleset
"""
import ipaddress
import socket
import struct

LISTEN = ("127.0.0.1", 1080)
ALLOW_EXACT = ("example.edu.cn",)
ALLOW_SUFFIX = (".example.edu.cn",)
ALLOW_NETS = [
    ipaddress.ip_network("10.0.0.0/8"),
    ipaddress.ip_network("203.0.113.0/24"),
    ipaddress.ip_network("2001:db8::/48"),
]

REP_OK = 0x00
REP_FAIL = 0x01
REP_DENY = 0x02
REP_NET = 0x03
REP_HOST = 0x04
REP_CMD = 0x07


def _recvn(sock, n):
    buf = b""
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            return None
        buf += chunk
    return buf


def _reply(conn, rep, atyp=0x01, addr=b"\x00\x00\x00\x00", port=0):
    try:
        conn.sendall(b"\x05" + bytes([rep]) + b"\x00" + bytes([atyp]) + addr + struct.pack("!H", port))
    except Exception:
        pass


def allowed_host(host):
    h = (host or "").strip().lower().rstrip(".")
    if not h:
        return False
    if h in ALLOW_EXACT or h.endswith(ALLOW_SUFFIX):
        return True
    try:
        ip = ipaddress.ip_address(h)
    except ValueError:
        return False
    for net in ALLOW_NETS:
        if net.version == ip.version and ip in net:
            return True
    return False


def _take_agent(pool, read_line, log, host, port):
    for _ in range(4):
        try:
            agent = pool.get(timeout=6)
        except Exception:
            log("socks: no idle agent for %s:%d" % (host, port))
            return None
        try:
            agent.sendall(("T %s %d\n" % (host, port)).encode())
            reply = read_line(agent)
        except Exception:
            reply = None
        if reply == b"OK":
            return agent
        log("socks: box said %r for %s:%d" % (reply, host, port))
        try:
            agent.close()
        except Exception:
            pass
    return None


def _handle(conn, peer, pool, read_line, tune, splice, log):
    try:
        conn.settimeout(15)
        head = _recvn(conn, 2)
        if not head or head[0] != 5:
            conn.close()
            return
        methods = _recvn(conn, head[1])
        if methods is None:
            conn.close()
            return
        conn.sendall(b"\x05\x00")

        req = _recvn(conn, 4)
        if not req or req[0] != 5:
            conn.close()
            return
        cmd, atyp = req[1], req[3]

        if atyp == 1:
            raw = _recvn(conn, 4)
            host = socket.inet_ntoa(raw) if raw else None
        elif atyp == 3:
            ln = _recvn(conn, 1)
            raw = _recvn(conn, ln[0]) if ln else None
            host = raw.decode("latin-1") if raw else None
        elif atyp == 4:
            raw = _recvn(conn, 16)
            host = socket.inet_ntop(socket.AF_INET6, raw) if raw else None
        else:
            _reply(conn, REP_DENY)
            conn.close()
            return

        praw = _recvn(conn, 2)
        if not praw or host is None:
            conn.close()
            return
        port = struct.unpack("!H", praw)[0]

        if cmd != 1:
            _reply(conn, REP_CMD)
            conn.close()
            return
        if port == 0 or not allowed_host(host):
            log("socks deny %s -> %s:%d" % (peer, host, port))
            _reply(conn, REP_DENY)
            conn.close()
            return

        agent = _take_agent(pool, read_line, log, host, port)
        if agent is None:
            _reply(conn, REP_FAIL)
            conn.close()
            return

        _reply(conn, REP_OK)
        conn.settimeout(None)
        tune(conn)
        log("socks open %s -> %s:%d" % (peer, host, port))
        splice(conn, agent)
    except Exception as e:
        log("socks error %s: %s" % (peer, e))
    finally:
        try:
            conn.close()
        except Exception:
            pass


def serve(pool, read_line, tune, splice, log):
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(LISTEN)
    srv.listen(64)
    log("socks5 %s:%d up (CONNECT only, allowlist + campus nets)" % LISTEN)
    import threading
    while True:
        try:
            conn, peer = srv.accept()
        except Exception:
            continue
        threading.Thread(target=_handle, args=(conn, peer[0], pool, read_line, tune, splice, log),
                         daemon=True).start()

#!/usr/bin/env python3
"""s1relay - 云端反向通道汇聚点（443 协议分流版）

443 上的分流规则：
  * 首 5 字节是 "S1A1 "  -> 盒子侧 agent，认证后进入待命池
  * 其他（SSH 客户端 banner） -> 原样转给本机 127.0.0.1:22（保留 443 备用 SSH 入口）
127.0.0.1 上的若干端口被映射到盒子侧目标，请求到来时取一条待命 agent 做双向转发。
"""
# 注：这是协议早期版本（只认 S1A1，还没有 HELLO 握手与 S1LOG 日志通道）。
# 线上运行的版本已加入 HELLO 分流、日志通道与正文限速；这里保留最小可用骨架，
# 便于对照盒子的 HELLO/T/P 行为。
import os
import queue
import socket
import sys
import threading
import time

TOKEN = os.environ.get("S1_TOKEN", "changeme").encode()
AGENT_PORT = 443
SSH_FALLBACK = ("127.0.0.1", 22)
SCOW_PORT = 19082
POOL_MAX = 32
LOG = "/var/log/s1relay.log"

# (监听端口, 盒子侧目标 ip, 目标端口)
FORWARDS = [
    (19080, "127.0.0.1", 2325),      # 盒子裸 TCP shell
    (19081, "127.0.0.1", 22),        # 盒子 sshd
    (19082, "10.0.0.10", 443),         # 内网业务站点（按需改成自己的）
]

pool = queue.Queue(maxsize=POOL_MAX)


def log(msg):
    line = time.strftime("%Y-%m-%d %H:%M:%S ") + msg + "\n"
    sys.stdout.write(line)
    sys.stdout.flush()
    try:
        with open(LOG, "a") as f:
            f.write(line)
    except Exception:
        pass


def tune(sock):
    try:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_KEEPALIVE, 1)
        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_KEEPIDLE, 60)
        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_KEEPINTVL, 15)
        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_KEEPCNT, 4)
        sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
    except Exception:
        pass


def read_line(sock, limit=128):
    buf = b""
    while len(buf) < limit:
        ch = sock.recv(1)
        if not ch:
            return None
        if ch == b"\n":
            return buf
        buf += ch
    return buf


def splice(a, b):
    def pump(src, dst):
        try:
            while True:
                data = src.recv(8192)
                if not data:
                    break
                dst.sendall(data)
        except Exception:
            pass
        finally:
            try:
                dst.shutdown(socket.SHUT_WR)
            except Exception:
                pass

    t = threading.Thread(target=pump, args=(a, b), daemon=True)
    t.start()
    pump(b, a)
    t.join(timeout=5)


def dial(ip, port, timeout=5):
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.settimeout(timeout)
    s.connect((ip, port))
    s.settimeout(None)
    tune(s)
    return s


def handle_conn(conn, addr):
    """443 分流：先窥探首字节，决定走 agent 还是 SSH。"""
    tune(conn)
    conn.settimeout(4)
    try:
        head = conn.recv(5, socket.MSG_PEEK)
    except Exception:
        head = b""
    conn.settimeout(None)

    if head == b"S1A1 ":
        try:
            line = read_line(conn)
            parts = line.split() if line else []
            if len(parts) != 2 or parts[1] != TOKEN:
                log("reject %s bad token" % (addr[0],))
                conn.close()
                return
            try:
                pool.put_nowait(conn)
            except queue.Full:
                conn.close()
                return
            log("agent from %s ok, pool=%d" % (addr[0], pool.qsize()))
        except Exception as e:
            log("agent error %s" % e)
            try:
                conn.close()
            except Exception:
                pass
        return

    # TLS 客户端（0x16 0x03）-> 校园网 SCOW
    if head[:2] == b"\x16\x03":
        try:
            cli2 = socket.create_connection(("127.0.0.1", SCOW_PORT), 5)
            tune(cli2)
        except Exception as e:
            log("scow dispatch failed for %s: %s" % (addr[0], e))
            conn.close()
            return
        splice(conn, cli2)
        for s in (conn, cli2):
            try:
                s.close()
            except Exception:
                pass
        return

    # 非 agent：转给本机 sshd，保住 443 备用 SSH 入口
    try:
        up = dial(*SSH_FALLBACK)
    except Exception as e:
        log("ssh fallback failed for %s: %s" % (addr[0], e))
        conn.close()
        return
    splice(conn, up)
    for s in (conn, up):
        try:
            s.close()
        except Exception:
            pass


def agent_loop():
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("0.0.0.0", AGENT_PORT))
    srv.listen(64)
    log("443 mux listening (agent + ssh fallback -> %s:%d)" % SSH_FALLBACK)
    while True:
        conn, addr = srv.accept()
        threading.Thread(target=handle_conn, args=(conn, addr), daemon=True).start()


def forward_loop(listen_port, tip, tport):
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", listen_port))
    srv.listen(16)
    log("forward 127.0.0.1:%d -> box %s:%d" % (listen_port, tip, tport))
    while True:
        cli, _ = srv.accept()
        tune(cli)
        agent = None
        for attempt in range(4):
            try:
                agent = pool.get(timeout=6)
            except queue.Empty:
                log("no idle agent for port %d" % listen_port)
                break
            try:
                agent.sendall(("T %s %d\n" % (tip, tport)).encode())
                reply = read_line(agent)
            except Exception:
                reply = None
            if reply == b"OK":
                break
            log("drop stale agent (%r) for port %d" % (reply, listen_port))
            try:
                agent.close()
            except Exception:
                pass
            agent = None
        if agent is None:
            cli.close()
            continue
        try:
            splice(cli, agent)
        except Exception as e:
            log("forward error %s" % e)
        finally:
            for s in (cli, agent):
                try:
                    s.close()
                except Exception:
                    pass


def janitor_loop():
    """定期 PING 待命连接，清掉上次重启遗留的死 socket。"""
    while True:
        time.sleep(25)
        held = []
        while True:
            try:
                held.append(pool.get_nowait())
            except queue.Empty:
                break
        alive = 0
        for a in held:
            try:
                a.sendall(b"P\n")
                if read_line(a, 16) == b"PONG":
                    pool.put_nowait(a)
                    alive += 1
                else:
                    a.close()
            except Exception:
                try:
                    a.close()
                except Exception:
                    pass
        if held:
            log("janitor: alive=%d dropped=%d" % (alive, len(held) - alive))


def main():
    threads = [threading.Thread(target=agent_loop, daemon=True),
               threading.Thread(target=janitor_loop, daemon=True)]
    for port, tip, tport in FORWARDS:
        threads.append(threading.Thread(target=forward_loop, args=(port, tip, tport), daemon=True))
    for t in threads:
        t.start()
    log("s1relay up")
    while True:
        time.sleep(3600)


if __name__ == "__main__":
    main()

#!/usr/bin/env python3
"""s1relay - 云端反向通道汇聚点（443 协议分流版）

443 只接受 agent 握手（S1A1 / HELLO）与盒子日志回传握手（S1LOG）。
校内访问改走 127.0.0.1:1080 的 SOCKS5。
127.0.0.1 上的若干端口被映射到盒子侧目标，请求到来时取一条待命 agent 做双向转发。
同目录的 s1socks.py 提供 127.0.0.1:1080 的 SOCKS5 落地（按域名/网段白名单放行），需与 s1relay.py 放在一起。

2026-12-07 新增：S1LOG 日志回传通道
  盒子 -> 服务器:  S1LOG 1 <magic> <token> <bootid>
  服务器 -> 盒子:  OK <sid> | NO
  数据: L <seq> <ms> <lv> <tag> <msg>      心跳: H <up_s> <alive> <eth> <wlan> <restarts> <down_s>
  确认: A <seq>（每 32 帧或每 10 秒）
  日志连接不进入 agent 池，不参与 janitor，不消耗 worker。

测试用环境变量（生产不需要）：
  S1_STAGING=1        只起 443 分流（绑定 S1_AGENT_PORT）与日志模块，不起 janitor/forward/socks
  S1_AGENT_PORT=1443  覆盖监听端口
  S1_BOXDIR=/tmp/box  覆盖日志落盘目录
  S1_LOG_FILE=...     覆盖 relay 自身日志路径
"""
import os
import queue
import re
import socket
import sys
import threading
import time

TOKEN = os.environ.get("S1_TOKEN", "changeme").encode()
TOKEN_OLD = os.environ.get("S1_TOKEN_OLD", "").encode()
MAGIC = os.environ.get("S1_MAGIC", "").encode()
ACCEPT = set(t for t in (TOKEN, TOKEN_OLD) if t)
AGENT_PORT = int(os.environ.get("S1_AGENT_PORT", "443"))
STAGING = os.environ.get("S1_STAGING") == "1"
SSH_FALLBACK = ("127.0.0.1", 22)
SCOW_PORT = 19082
# 2026-12-07 22:07 断网后盒子 watchdog 重开了一整份 worker，变成 32 条
# （老 S1A1 + 新 HELLO 各一套）。曾把上限收到 16 试图剪掉重复，实测盒子那边
# 收到 NO 后**不做退避、立刻重连**，一分钟上千次握手把 accept 线程和日志打满，
# 比双份更糟。故维持 32 接受全部连接，重复进程由盒子侧清理；janitor 负责
# 把不应答的半开连接剔掉。
POOL_MAX = 24
LOG = os.environ.get("S1_LOG_FILE", "/var/log/s1relay.log")

BOXLOGDIR = os.environ.get("S1_BOXDIR", "/var/log/s1/box")
BOXLOG_MAX = 4 * 1024 * 1024
BOXLOG_KEEP = 5
BOXHB_MAX = 256 * 1024
BOXHB_KEEP = 2
HB_DEAD = 300
# 正文带宽闸：正常 256 B/s 远低于此；只用来兜住固件回归（v30 曾以 ~3 KB/s 灌了 19 万帧）
LOG_RATE = 16 * 1024
LOG_BURST = 128 * 1024

# (监听端口, 盒子侧目标 ip, 目标端口)
FORWARDS = [
    (19080, "127.0.0.1", 2325),      # 盒子裸 TCP shell
    (19081, "127.0.0.1", 22),        # 盒子 sshd
    (19082, "10.0.0.10", 443),      # 校内业务站点/SCOW（按需改成自己的）
]

pool = queue.Queue(maxsize=POOL_MAX)
_refuse = {"t": 0.0, "n": 0}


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


class LineReader(object):
    """带缓冲的行读取器：一次 recv 4 KB，避免逐字节 syscall。

    超长行（> limit）整行丢弃并重新对齐到下一个换行，防止半个帧把后续帧解析带偏。
    """

    def __init__(self, sock, limit=1024):
        self.sock = sock
        self.limit = limit
        self.buf = b""
        self.skip = False

    def readline(self):
        while True:
            idx = self.buf.find(b"\n")
            if idx >= 0:
                line = self.buf[:idx]
                self.buf = self.buf[idx + 1:]
                if self.skip:
                    self.skip = False
                    return b""
                if len(line) > self.limit:
                    return b""
                return line
            if len(self.buf) > self.limit:
                self.buf = b""
                self.skip = True
            try:
                chunk = self.sock.recv(4096)
            except Exception:
                return None
            if not chunk:
                return None
            self.buf += chunk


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


# ---------------------------------------------------------------- 盒子日志通道

def _rotate(path, limit, keep, force=False):
    """超过 limit 就滚一份；force=True 时无条件滚。"""
    try:
        if not force:
            if not os.path.exists(path) or os.path.getsize(path) < limit:
                return
        for i in range(keep - 1, 0, -1):
            src, dst = "%s.%d" % (path, i), "%s.%d" % (path, i + 1)
            if os.path.exists(src):
                try:
                    os.replace(src, dst)
                except Exception:
                    pass
        if os.path.exists(path):
            try:
                os.replace(path, path + ".1")
            except Exception:
                pass
    except Exception:
        pass


_sid_lock = threading.Lock()
_sid_next = [0]
sessions = {}
sess_lock = threading.Lock()


class LogSession(object):
    def __init__(self, conn, bootid, peer):
        self.conn = conn
        self.bootid = bootid
        self.peer = peer
        self.mac = None
        self.path = None
        self.fh = None
        self.closed = False
        self.last_seq = 0
        self.frames = 0
        self.since_ack = 0
        self.last_ack = time.time()
        self.hb_last = time.time()
        self.hb_written = 0.0          # 上次落盘心跳的服务端时间
        self.hb_sig = None             # 上次落盘心跳的字段签名
        self.hb_skipped = 0            # 被防抖丢弃的心跳数
        self.hb_count = 0              # 已落盘的心跳条数
        self.dropped = 0               # 被带宽闸丢弃的正文帧数
        self.budget = float(LOG_BURST)  # 正文令牌桶（字节）
        self.budget_ts = time.time()
        self.stats_ts = time.time()
        self.hbfile = os.path.join(BOXLOGDIR, bootid + ".hb")
        self._load_seq()
        self._open_main()

    # -- seq 持久化（跨会话去重）
    def _seqfile(self):
        return os.path.join(BOXLOGDIR, self.bootid + ".seq")

    def _load_seq(self):
        try:
            with open(self._seqfile()) as f:
                self.last_seq = int((f.read().strip() or "0"))
        except Exception:
            self.last_seq = 0

    def save_seq(self):
        p = self._seqfile()
        try:
            with open(p + ".tmp", "w") as f:
                f.write("%d\n" % self.last_seq)
            os.replace(p + ".tmp", p)
        except Exception:
            pass

    # -- 正文
    def _main_path(self):
        mac = self.mac.replace(":", "").lower() if self.mac else "unknown"
        return os.path.join(BOXLOGDIR, "%s-%s.log" % (self.bootid, mac))

    def _open_main(self):
        try:
            os.makedirs(BOXLOGDIR, exist_ok=True)
            try:
                os.chmod(BOXLOGDIR, 0o750)
            except Exception:
                pass
        except Exception:
            pass
        p = self._main_path()
        _rotate(p, BOXLOG_MAX, BOXLOG_KEEP)
        self.path = p
        try:
            self.fh = open(p, "a", buffering=1)
        except Exception:
            self.fh = None

    def set_mac(self, mac):
        if not mac or mac == self.mac:
            return
        old = self.path
        self.mac = mac
        new = self._main_path()
        if old is None or new == old:
            return
        try:
            if self.fh:
                self.fh.close()
        except Exception:
            pass
        try:
            if os.path.exists(old):
                if os.path.exists(new):
                    with open(old, "rb") as s, open(new, "ab") as d:
                        d.write(s.read())
                    os.remove(old)
                else:
                    os.replace(old, new)
        except Exception:
            pass
        self.path = new
        try:
            self.fh = open(new, "a", buffering=1)
        except Exception:
            self.fh = None

    def write_frame(self, rest):
        data = rest.decode("utf-8", "replace") + "\n"
        if self.fh is None:
            self._open_main()
        try:
            if self.fh.tell() + len(data) > BOXLOG_MAX:
                try:
                    self.fh.close()
                except Exception:
                    pass
                _rotate(self.path, 0, BOXLOG_KEEP, force=True)
                self.fh = open(self.path, "a", buffering=1)
            self.fh.write(data)
        except Exception:
            pass

    # -- 正文带宽闸
    def spend(self, n):
        now = time.time()
        self.budget = min(self.budget + (now - self.budget_ts) * LOG_RATE, float(LOG_BURST))
        self.budget_ts = now
        if self.budget < n:
            return False
        self.budget -= n
        return True

    # -- 运行期统计（长连接也能看到 skipped/dropped 走势）
    def maybe_stats(self):
        now = time.time()
        if now - self.stats_ts < 300:
            return
        self.stats_ts = now
        if self.frames or self.hb_count or self.hb_skipped or self.dropped:
            log("s1log %s stats frames=%d hb=%d hb_skipped=%d dropped=%d seq=%d"
                % (self.bootid, self.frames, self.hb_count,
                   self.hb_skipped, self.dropped, self.last_seq))

    # -- 心跳
    def write_hb(self, fields):
        now = time.time()
        sig = "|".join(fields)
        # 防抖：字段没变 → 10 秒一条；字段变了（状态越界）→ 允许 3 秒一条。
        # 盒子若把心跳打成洪流，这里直接吸收，磁盘与 CPU 不再被拖死。
        gap = now - self.hb_written
        changed = (self.hb_sig is not None and sig != self.hb_sig)
        if gap < (3 if changed else 10):
            self.hb_skipped += 1
            return False
        line = time.strftime("%Y-%m-%d %H:%M:%S") + "\t" + "\t".join(fields) + "\n"
        try:
            os.makedirs(BOXLOGDIR, exist_ok=True)
            _rotate(self.hbfile, BOXHB_MAX, BOXHB_KEEP)
            with open(self.hbfile, "a") as f:
                f.write(line)
        except Exception:
            pass
        self.hb_written = now
        self.hb_sig = sig
        self.hb_count += 1
        return True

    # -- 确认
    def ack(self, force=False):
        if not force and self.since_ack < 32 and (time.time() - self.last_ack) < 10:
            return
        try:
            self.conn.sendall(("A %d\n" % self.last_seq).encode())
        except Exception:
            pass
        self.since_ack = 0
        self.last_ack = time.time()
        self.save_seq()

    def close(self, why=""):
        if self.closed:
            return
        self.closed = True
        self.save_seq()
        try:
            if self.fh:
                self.fh.close()
        except Exception:
            pass
        try:
            self.conn.shutdown(socket.SHUT_RDWR)
        except Exception:
            pass
        try:
            self.conn.close()
        except Exception:
            pass


def s1log_session(conn, addr):
    line = read_line(conn, 128)
    parts = line.split() if line else []
    ok = (len(parts) == 5
          and parts[0] == b"S1LOG"
          and parts[1] == b"1"
          and parts[2] == MAGIC
          and parts[3] in ACCEPT
          and re.fullmatch(rb"[0-9a-f]{8}", parts[4]) is not None)
    if not ok:
        try:
            conn.sendall(b"NO\n")
        except Exception:
            pass
        log("s1log reject %s" % addr[0])
        try:
            conn.close()
        except Exception:
            pass
        return

    bootid = parts[4].decode()
    with _sid_lock:
        _sid_next[0] += 1
        sid = _sid_next[0]
    try:
        conn.sendall(("OK %d\n" % sid).encode())
    except Exception:
        try:
            conn.close()
        except Exception:
            pass
        return

    sess = LogSession(conn, bootid, addr[0])
    with sess_lock:
        old = sessions.get(bootid)
        sessions[bootid] = sess
    if old is not None:
        old.close("superseded")
        log("s1log %s sid=%d supersedes previous session" % (bootid, sid))
    log("s1log %s online sid=%d from %s seq=%d" % (bootid, sid, addr[0], sess.last_seq))

    try:
        reader = LineReader(conn, 1024)
        while True:
            raw = reader.readline()
            if raw is None:
                break
            raw = raw.strip()
            if not raw:
                continue
            kind = raw[:1]
            if kind == b"L":
                p = raw.split(b" ", 2)
                if len(p) < 3:
                    continue
                try:
                    seq = int(p[1])
                except Exception:
                    continue
                if seq <= sess.last_seq:
                    sess.since_ack += 1
                    sess.ack()
                    sess.maybe_stats()
                    continue
                if not sess.spend(len(p[2]) + 16):
                    # 超出带宽闸：丢弃正文，不推进 last_seq，等重连补发
                    sess.dropped += 1
                    sess.maybe_stats()
                    continue
                sess.last_seq = seq
                sess.frames += 1
                sess.since_ack += 1
                sess.write_frame(p[2])
                sess.ack()
                sess.maybe_stats()
            elif kind == b"H":
                p = raw.split(b" ")
                if len(p) != 7:
                    continue
                try:
                    eth = p[3].decode()
                except Exception:
                    continue
                if eth and eth != "-" and eth != "00:00:00:00:00:00":
                    sess.set_mac(eth)
                sess.write_hb([x.decode("utf-8", "replace") for x in p[1:]])
                sess.hb_last = time.time()
                sess.maybe_stats()
    except Exception as e:
        log("s1log %s session error %s" % (bootid, e))
    finally:
        sess.close("gone")
        with sess_lock:
            if sessions.get(bootid) is sess:
                sessions.pop(bootid, None)
        log("s1log %s offline sid=%d frames=%d seq=%d hb=%d hb_skipped=%d dropped=%d"
            % (bootid, sid, sess.frames, sess.last_seq, sess.hb_count,
               sess.hb_skipped, sess.dropped))


def s1log_supervisor():
    """300 秒无心跳判失联，关闭会话；不影响任何其它连接。"""
    while True:
        time.sleep(15)
        try:
            now = time.time()
            with sess_lock:
                items = list(sessions.items())
            for bootid, s in items:
                if s.closed:
                    continue
                if now - s.hb_last > HB_DEAD:
                    s.close("no heartbeat")
                    with sess_lock:
                        if sessions.get(bootid) is s:
                            sessions.pop(bootid, None)
                    log("s1log %s dead: no heartbeat %ds" % (bootid, int(now - s.hb_last)))
        except Exception as e:
            log("s1log supervisor error %s" % e)


# ---------------------------------------------------------------- 443 分流

def handle_conn(conn, addr):
    """443 分流：先窥探首 5 字节，决定 agent / 日志 / 丢弃。"""
    tune(conn)
    conn.settimeout(4)
    try:
        head = conn.recv(5, socket.MSG_PEEK)
    except Exception:
        head = b""
    conn.settimeout(None)

    # 日志通道必须排在最前：箱子上线时的第一个包就是它
    if head == b"S1LOG":
        try:
            s1log_session(conn, addr)
        except Exception as e:
            log("s1log fatal %s" % e)
            try:
                conn.close()
            except Exception:
                pass
        return

    if head == b"S1A1 " or head == b"HELLO":
        try:
            line = read_line(conn)
            parts = line.split() if line else []
            new_style = bool(parts) and parts[0] == b"HELLO"
            if new_style:
                ok = len(parts) == 3 and parts[1] == MAGIC and parts[2] in ACCEPT
            else:
                ok = len(parts) == 2 and parts[1] in ACCEPT
            if not ok:
                if new_style:
                    try:
                        conn.sendall(b"NO\n")
                    except Exception:
                        pass
                log("reject %s bad handshake (%r)" % (addr[0], line))
                conn.close()
                return
            if new_style:
                try:
                    conn.sendall(b"OK\n")
                except Exception:
                    conn.close()
                    return
            try:
                pool.put_nowait(conn)
            except queue.Full:
                try:
                    conn.sendall(b"NO\n")
                except Exception:
                    pass
                conn.close()
                # 被拒的 worker 会立刻重连（不做退避），这里必须限流记日志，
                # 否则一分钟几千行把磁盘写满、还把真正的错信息淹掉。
                now = time.time()
                _refuse["n"] += 1
                if now - _refuse["t"] > 10:
                    log("agent refused: pool full (%d), %d 次/10s 内"
                        % (pool.qsize(), _refuse["n"]))
                    _refuse["t"] = now
                    _refuse["n"] = 0
                return
            log("agent from %s ok (%s), pool=%d" % (addr[0], "HELLO" if new_style else "S1A1", pool.qsize()))
        except Exception as e:
            log("agent error %s" % e)
            try:
                conn.close()
            except Exception:
                pass
        return

    # 443 只服务 agent；非 agent 首包一律丢弃。
    log("443 non-agent from %s head=%r" % (addr[0], head[:5]))
    try:
        conn.close()
    except Exception:
        pass


def agent_loop():
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("0.0.0.0", AGENT_PORT))
    srv.listen(64)
    log("443 mux listening on %d (agent + s1log)" % AGENT_PORT)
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


def ping_agent(a, timeout=8, tries=2):
    """P/PONG 探活：带超时，失败重试一次，避免偶发抖动把健康 worker 丢掉。"""
    for _ in range(tries):
        try:
            a.settimeout(timeout)
            a.sendall(b"P\n")
            if read_line(a, 16) == b"PONG":
                return True
        except Exception:
            pass
        finally:
            try:
                a.settimeout(None)
            except Exception:
                pass
    return False


def janitor_loop():
    """定期 PING 待命连接，清掉上次重启遗留的死 socket。

    2026-12-07 22:07 事故：盒子掉线 16 分钟后以 32 条 worker 回来（双份），
    pool 恰好被填满；janitor 把 32 条全取出来 ping，回填时 `put_nowait` 抛
    `queue.Full`，整个线程静默退出 —— 之后 15 分钟没有任何健康检查，死 socket
    不再被清理，日志里也不再有 janitor 行，看起来像"服务正常只是没输出"。

    修法：① 单条回填失败只丢那一条（多余副本），不牵连整轮；② 整轮包 try，
    线程永不因异常退出；③ 每轮都留一行日志并带 pool 占用，"沉默"本身要能被看见；
    ④ 探活改成并发（每条仍 8 秒 ×2），32 条死链也只需一个周期，不再把池子
    独占两分钟导致转发饿死。
    """
    while True:
        try:
            time.sleep(25)
            held = []
            while True:
                try:
                    held.append(pool.get_nowait())
                except queue.Empty:
                    break
            ok = {}
            lock = threading.Lock()

            def probe(a):
                good = False
                try:
                    good = ping_agent(a)
                except Exception:
                    good = False
                with lock:
                    ok[id(a)] = good

            ths = []
            for a in held:
                t = threading.Thread(target=probe, args=(a,), daemon=True)
                t.start()
                ths.append(t)
            deadline = time.time() + 20
            for t in ths:
                t.join(timeout=max(0.1, deadline - time.time()))

            alive = 0
            for a in held:
                if ok.get(id(a)):
                    try:
                        pool.put_nowait(a)
                        alive += 1
                        continue
                    except queue.Full:
                        pass
                try:
                    a.close()
                except Exception:
                    pass
            q = pool.qsize()
            log("janitor: alive=%d dropped=%d pool=%d/%d"
                % (alive, len(held) - alive, q, POOL_MAX))
        except Exception as e:
            log("janitor error: %r" % (e,))
            time.sleep(5)


def main():
    threads = [threading.Thread(target=agent_loop, daemon=True),
               threading.Thread(target=s1log_supervisor, daemon=True)]
    if not STAGING:
        threads.append(threading.Thread(target=janitor_loop, daemon=True))
        for port, tip, tport in FORWARDS:
            threads.append(threading.Thread(target=forward_loop, args=(port, tip, tport), daemon=True))
    try:
        if STAGING:
            raise RuntimeError("staging: socks off")
        import s1socks
        threads.append(threading.Thread(
            target=s1socks.serve,
            args=(pool, read_line, tune, splice, log), daemon=True))
        log("socks module loaded")
    except Exception as e:
        log("socks disabled: %s" % e)
    for t in threads:
        t.start()
    log("s1relay up (staging=%s)" % STAGING)
    while True:
        time.sleep(3600)


if __name__ == "__main__":
    main()

import socket, time, subprocess, datetime, re

def sh(cmd, timeout=6):
    try:
        return subprocess.run(cmd, shell=True, capture_output=True, text=True, timeout=timeout).stdout.strip()
    except Exception:
        return ""

def pw():
    try:
        for l in open("/tmp/cs.env"):
            if l.startswith("PASSWORD="):
                return l.split("=", 1)[1].strip()
    except Exception:
        pass
    return ""

def sudo_tail(path, n=30):
    try:
        return subprocess.run(["sudo", "-S", "-p", "", "tail", "-n", str(n), path],
                              input=pw() + "\n", capture_output=True, text=True, timeout=8).stdout
    except Exception:
        return ""

def box(cmds, hold=0.45):
    out = []
    try:
        s = socket.create_connection(("127.0.0.1", 19080), 8)
    except Exception as e:
        return None, "19080 unreachable: %s" % e
    s.settimeout(0.2)
    time.sleep(0.8)
    for _ in range(4):
        try:
            s.recv(65536)
        except socket.timeout:
            break
        except Exception:
            break
    for c in cmds:
        try:
            s.sendall((c + "\n").encode())
        except Exception as e:
            try:
                s.close()
            except Exception:
                pass
            return out, "send fail: %s" % e
        time.sleep(hold)
        buf = b""
        end = time.time() + 1.0
        while time.time() < end:
            try:
                d = s.recv(65536)
                if not d:
                    break
                buf += d
                end = time.time() + 0.3
            except socket.timeout:
                pass
        out.append(buf.decode("latin-1").replace("\r", ""))
    try:
        s.close()
    except Exception:
        pass
    return out, None

def last_num(txt):
    nums = [l.strip() for l in txt.splitlines() if re.fullmatch(r"\d+", l.strip())]
    return nums[-1] if nums else "?"

TS = datetime.datetime.now().strftime("%m-%d %H:%M:%S")
alerts = []

estab = 0
e = sh("ss -tan | grep ':443' | grep -c ESTAB")
estab = int(e) if e.isdigit() else 0
rlog = sudo_tail("/var/log/s1relay.log", 30)
pl = [l for l in rlog.splitlines() if "pool=" in l and "janitor" in l]
pool_txt = pl[-1].split("pool=")[-1].strip() if pl else "?"
refused = sum(1 for l in rlog.splitlines() if "refused" in l)
if estab < 16:
    alerts.append("relay_estab=%d" % estab)
if refused:
    alerts.append("relay_refused=%d" % refused)

# ---- 云端主机自身 ----
svc = sh("systemctl is-active s1relay") or "?"
load = sh("cut -d' ' -f1-3 /proc/loadavg") or "?"
memfree = sh("free -m | sed -n 2p | tr -s ' ' | cut -d' ' -f4") or "?"
disk_root = sh("df -P / | tail -1 | tr -s ' ' | cut -d' ' -f5") or "?"
disk_log = sh("df -P /var/log | tail -1 | tr -s ' ' | cut -d' ' -f5") or "?"
errs = sum(1 for l in rlog.splitlines() if "Traceback" in l or "Exception" in l)
if svc != "active":
    alerts.append("relay_service=%s" % svc)
try:
    if int(disk_root.strip("%")) > 85:
        alerts.append("disk_root=%s" % disk_root)
except Exception:
    pass
if errs:
    alerts.append("relay_traceback=%d" % errs)

CMDS = [
    "cut -d' ' -f1 /proc/uptime | cut -d. -f1",
    "ls /tmp/agent.d 2>/dev/null | wc -l",
    "cat /tmp/agent.count 2>/dev/null",
    "cat /tmp/agent.restarts 2>/dev/null",
    "ping -c 2 -W 3 223.5.5.5 >/dev/null 2>&1 && echo PING_OK || echo PING_FAIL",
    "P=$(grep -h '^CAMPUS_PORTAL=' /mnt/campus.conf /etc/campus.conf 2>/dev/null | head -1 | cut -d= -f2- | tr -d '\\r\"'); [ -n \"$P\" ] && wget -q -O - \"http://$P/cgi-bin/rad_user_info?callback=cb\" 2>/dev/null | grep -c user_name || echo 0",
    "[ -n \"$(cat /tmp/s1dhcpd.pid 2>/dev/null)\" ] && [ -d /proc/$(cat /tmp/s1dhcpd.pid 2>/dev/null) ] && echo DHCP_OK || echo DHCP_DEAD",
    "tail -n 200 /tmp/agent.log 2>/dev/null | grep -c 'pool full'",
    "tail -n 2 /tmp/s1auth.log 2>/dev/null; echo AUTH_END",
]

res, err = box(CMDS)
up = slots = count = rst = ping = portal = dhcpd = poolfull = auth = "NA"
if err:
    alerts.append("box:" + err[:40])
else:
    up = last_num(res[0])
    slots = last_num(res[1])
    count = last_num(res[2])
    rst = last_num(res[3]) if "R" not in res[3] else last_num(res[3])
    ping = "ok" if "PING_OK" in res[4] else "FAIL"
    portal = "ok" if last_num(res[5]) == "1" else "FAIL"
    dhcpd = "ok" if "DHCP_OK" in res[6] else "DEAD"
    poolfull = last_num(res[7])
    auth = res[8].split("AUTH_END")[0].strip().replace("\n", " / ")[-60:] or "-"
    if ping != "ok":
        alerts.append("ping_fail")
    if portal != "ok":
        alerts.append("portal_offline")
    if dhcpd != "ok":
        alerts.append("s1dhcpd_dead")
    if poolfull not in ("0", "?"):
        alerts.append("pool_full=%s" % poolfull)
    if slots not in ("16", "?"):
        alerts.append("slots=%s" % slots)
    if count not in ("16", "?"):
        alerts.append("count=%s" % count)

print("%s up=%s estab=%s pool=%s slots=%s count=%s rst=%s ping=%s portal=%s dhcp=%s pf=%s "
      "svc=%s load=%s memfree=%sMB disk=%s/%s auth=%s"
      % (TS, up, estab, pool_txt, slots, count, rst, ping, portal, dhcpd, poolfull,
         svc, load, memfree, disk_root, disk_log, auth.replace(" ", "_")))
for a in alerts:
    print("ALERT " + a)

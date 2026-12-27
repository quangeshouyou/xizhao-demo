#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""慢连接 / 总截止时间 / 并发可用性验收测试。

覆盖：
  1) 每 3 秒发 1 字节的慢请求头客户端：服务端应在 ~8s 总截止内关闭连接（实测 <15s）；
  2) 对 8765/8766/8767/8768 四个服务各测一次；
  3) 正常请求仍正常（/ping、带令牌查询接口）；
  4) 8 个慢连接同时占用时 /ping 响应时间（四服务分布式占用，逐端口测）；
  5) /recon/sync 未带令牌但声明大 Content-Length 时不读 body，立即返回 401。

脚本会优先复用本机已在运行的服务；若端口不可达则自动启动 XizhaoC.exe，
测试结束后仅清理自己启动的进程和所有测试 socket。
输出包含 "PASS n, FAIL 0" 汇总行。
"""
import os
import socket
import sqlite3
import subprocess
import sys
import threading
import time
import urllib.error
import urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
PORTS = [8765, 8766, 8767, 8768]

_pass = 0
_fail = 0


def check(cond, name, detail=""):
    global _pass, _fail
    if cond:
        _pass += 1
        print("[PASS] %s %s" % (name, detail))
    else:
        _fail += 1
        print("[FAIL] %s %s" % (name, detail))


def http_get(port, path, token=None, timeout=3.0):
    h = {}
    if token:
        h["X-Sync-Token"] = token
    req = urllib.request.Request("http://127.0.0.1:%d%s" % (port, path), headers=h, method="GET")
    t0 = time.time()
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            body = r.read()
            return r.status, body.decode("utf-8", "replace"), time.time() - t0
    except urllib.error.HTTPError as e:
        return e.code, e.read().decode("utf-8", "replace"), time.time() - t0
    except Exception as e:
        return 0, str(e), time.time() - t0


def port_alive(port):
    st, _, _ = http_get(port, "/ping", timeout=1.0)
    return st == 200


def load_token():
    db = os.path.join(ROOT, "data", "xizhao.db")
    try:
        con = sqlite3.connect(db)
        row = con.execute("SELECT v FROM app_settings WHERE k='sync_token'").fetchone()
        con.close()
        if row and row[0]:
            return row[0]
    except Exception as e:
        print("warn: read sync_token failed:", e)
    return ""


def start_server_if_needed():
    if all(port_alive(p) for p in PORTS):
        return None
    exe = os.path.join(ROOT, "XizhaoC.exe")
    if not os.path.isfile(exe):
        raise RuntimeError("XizhaoC.exe not found: %s" % exe)
    p = subprocess.Popen([exe], cwd=ROOT)
    deadline = time.time() + 25
    while time.time() < deadline:
        if all(port_alive(x) for x in PORTS):
            time.sleep(0.3)
            return p
        time.sleep(0.3)
    raise RuntimeError("server did not become ready on ports %s" % PORTS)


def stop_server(p):
    if p is None:
        return
    try:
        subprocess.run(["taskkill", "/F", "/PID", str(p.pid)],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, timeout=10)
    except Exception:
        try:
            p.kill()
        except Exception:
            pass
    try:
        p.wait(timeout=5)
    except Exception:
        pass


def slow_header_client(port, drip=3.0, max_wait=15.0, stop_evt=None):
    """每 drip 秒发 1 字节 GET 请求头，等待服务端关闭；返回 (elapsed, closed, bytes_read)。"""
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.settimeout(1.0)
    t0 = time.time()
    closed = False
    data = b""
    try:
        s.connect(("127.0.0.1", port))
        payload = b"GET /ping HTTP/1.1\r\nHost: 127.0.0.1\r\n"
        idx = 0
        next_send = t0
        while time.time() - t0 < max_wait:
            now = time.time()
            if stop_evt is not None and stop_evt.is_set():
                break
            if now >= next_send and idx < len(payload):
                try:
                    s.sendall(payload[idx:idx + 1])
                except Exception:
                    closed = True
                    break
                idx += 1
                next_send = now + drip
            try:
                chunk = s.recv(4096)
                if chunk == b"":
                    closed = True
                    break
                data += chunk
            except socket.timeout:
                continue
            except Exception:
                closed = True
                break
    finally:
        elapsed = time.time() - t0
        try:
            s.close()
        except Exception:
            pass
    return elapsed, closed, len(data)


def test_slow_header(port):
    elapsed, closed, nread = slow_header_client(port, drip=3.0, max_wait=15.0)
    ok = closed and elapsed < 15.0
    check(ok, "slow-header %d" % port,
          "elapsed=%.2fs closed=%s resp_bytes=%d (期望 <15s 内关闭)" % (elapsed, closed, nread))


def test_normal_requests(token):
    for port in PORTS:
        st, body, dt = http_get(port, "/ping")
        check(st == 200, "normal /ping %d" % port, "status=%d %.3fs" % (st, dt))
    if token:
        st, _, dt = http_get(8766, "/cases", token)
        check(st == 200, "normal GET /cases 8766", "status=%d %.3fs" % (st, dt))
        st, _, dt = http_get(8767, "/ingest/list", token)
        check(st == 200, "normal GET /ingest/list 8767", "status=%d %.3fs" % (st, dt))
        st, _, dt = http_get(8768, "/voice/profiles", token)
        check(st == 200, "normal GET /voice/profiles 8768", "status=%d %.3fs" % (st, dt))
    else:
        check(False, "token available", "未能从 data/xizhao.db 读取 sync_token")


def test_sync_auth_before_body():
    """未认证 POST /recon/sync 声明大 body 但不发送：应立即 401，而非等待/读取请求体。"""
    s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    s.settimeout(3.0)
    t0 = time.time()
    st = 0
    try:
        s.connect(("127.0.0.1", 8765))
        s.sendall(b"POST /recon/sync HTTP/1.1\r\nHost: 127.0.0.1\r\n"
                  b"Content-Type: application/json\r\nContent-Length: 1000000\r\n\r\n")
        data = s.recv(4096)
        elapsed = time.time() - t0
        if data.startswith(b"HTTP/1.1 "):
            st = int(data.split()[1])
        check(st == 401 and elapsed < 2.0, "sync token-before-body",
              "status=%d elapsed=%.2fs" % (st, elapsed))
    except Exception as e:
        check(False, "sync token-before-body", "error=%s" % e)
    finally:
        try:
            s.close()
        except Exception:
            pass


def test_concurrent_ping():
    """8 个慢连接同时占用（四服务各 2 个），逐个端口测 /ping 响应时间。"""
    stop_evt = threading.Event()
    threads = []
    results = []

    def worker(port):
        results.append(slow_header_client(port, drip=3.0, max_wait=12.0, stop_evt=stop_evt))

    for i in range(8):
        port = PORTS[i % len(PORTS)]
        t = threading.Thread(target=worker, args=(port,), daemon=True)
        t.start()
        threads.append(t)
    time.sleep(0.6)  # 让慢连接全部建立并在等待
    worst = 0.0
    for port in PORTS:
        st, _, dt = http_get(port, "/ping", timeout=5.0)
        worst = max(worst, dt)
        check(st == 200 and dt < 2.0, "concurrent /ping %d" % port,
              "status=%d elapsed=%.3fs (8 慢连接占用中)" % (st, dt))
    print("[INFO] 并发占用期间 /ping 最慢 %.3fs" % worst)
    stop_evt.set()
    for t in threads:
        t.join(timeout=5)
    return worst


def main():
    try:
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    except Exception:
        pass
    proc = None
    try:
        proc = start_server_if_needed()
        if proc is not None:
            print("[INFO] 已启动 XizhaoC.exe PID=%d" % proc.pid)
        token = load_token()
        print("== 1. 慢请求头连接（每 3s 1 字节，8s 总截止） ==")
        for port in PORTS:
            test_slow_header(port)
        print("== 2. 正常请求 ==")
        test_normal_requests(token)
        print("== 3. /recon/sync 未认证不读 body ==")
        test_sync_auth_before_body()
        print("== 4. 8 慢连接并发占用期间 /ping ==")
        test_concurrent_ping()
    except Exception as e:
        check(False, "test harness", "exception=%s" % e)
    finally:
        stop_server(proc)
    print("慢连接测试汇总：PASS %d, FAIL %d" % (_pass, _fail))
    return 0 if _fail == 0 else 1


if __name__ == "__main__":
    sys.exit(main())

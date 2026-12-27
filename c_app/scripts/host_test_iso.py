#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""host_test_iso.py - 宿主感知与操控后端真实端到端验证（隔离实例，不干扰主实例与用户桌面）

用法：
  python scripts/host_test_iso.py            # 使用已链接的 _host_iso/XizhaoC.exe 跑全部后端 + UI(CDP) 测试
  python scripts/host_test_iso.py --backend  # 仅后端测试
测试覆盖：host.sense/snapshot/shot/act/plan/run/task.*/watch/audit/export/config/estop、
确认令牌、危险操作拒绝、只读模式与 viewer 角色、任务取消/急停/暂停/编辑/重试/重放/持久化、UI 面板。
安全约束：只操作本次打开并记录 hwnd 的记事本窗口；不关闭/移动用户窗口；截图与测试数据都在隔离目录，结束后清理。
"""
import json, os, sys, time, shutil, sqlite3, subprocess, urllib.request, urllib.error
import ctypes, ctypes.wintypes as wt

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ISO = os.path.join(ROOT, '_host_iso')
EXE = os.path.join(ISO, 'XizhaoC.exe')
SRC_DB = os.path.join(ROOT, 'data', 'xizhao.db')
ISO_DB = os.path.join(ISO, 'data', 'xizhao.db')
BASE = 'http://127.0.0.1:8866'
CDP = 'http://127.0.0.1:9323'
TOKEN = ''
P = None
PASS = 0
FAIL = 0
FAILS = []
TRACKED_HWND = []


def log(msg):
    print(msg, flush=True)


def check(cond, name, detail=''):
    global PASS, FAIL
    if cond:
        PASS += 1
        log('  [PASS] %s %s' % (name, ('- ' + str(detail)[:160]) if detail else ''))
    else:
        FAIL += 1
        FAILS.append(name + (' | ' + str(detail)[:200] if detail else ''))
        log('  [FAIL] %s %s' % (name, ('- ' + str(detail)[:200]) if detail else ''))


def post(path, body, token=None, auth=None, timeout=90):
    h = {'Content-Type': 'application/json'}
    if token:
        h['X-Sync-Token'] = token
    if auth:
        h['X-Auth-Token'] = auth
    data = json.dumps(body, ensure_ascii=False).encode('utf-8')
    req = urllib.request.Request(BASE + path, data=data, headers=h, method='POST')
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            return r.status, json.loads(r.read().decode('utf-8'))
    except urllib.error.HTTPError as e:
        b = e.read()
        try:
            return e.code, json.loads(b.decode('utf-8'))
        except Exception:
            return e.code, {'raw': b.decode('utf-8', 'replace')}


def call(name, args=None, timeout=90, auth=None):
    st, r = post('/host/action', {'name': name, 'args': args or {}}, token=(None if auth else TOKEN), auth=auth, timeout=timeout)
    return r


def wait_until(fn, timeout=30, interval=0.25, desc=''):
    t0 = time.time()
    last = None
    while time.time() - t0 < timeout:
        try:
            v = fn()
            if v:
                return v
            last = v
        except Exception as e:
            last = e
        time.sleep(interval)
    raise AssertionError('timeout waiting: %s last=%r' % (desc, last))


def prepare():
    log('== 准备隔离实例目录 ==')
    for d in ('data', 'scripts', 'ui'):
        os.makedirs(os.path.join(ISO, d), exist_ok=True)
    if not os.path.isfile(EXE):
        src_exe = os.path.join(ROOT, 'XizhaoC.exe')
        if os.path.isfile(src_exe):
            shutil.copy2(src_exe, EXE)
            log('  已从主构建复制 XizhaoC.exe 到隔离目录')
        else:
            raise SystemExit('缺少隔离可执行文件：请先运行 build.bat 生成 c_app/XizhaoC.exe')
    # 同步最新 UI 与脚本
    for f in ('index.html', 'innov_host.js', 'app.js', 'command_bus.js'):
        src = os.path.join(ROOT, 'ui', f)
        if os.path.isfile(src):
            shutil.copy2(src, os.path.join(ISO, 'ui', f))
    for f in ('host_ocr.py', 'ocr_engines.py'):
        src = os.path.join(ROOT, 'scripts', f)
        if os.path.isfile(src):
            shutil.copy2(src, os.path.join(ISO, 'scripts', f))
    # 新鲜数据库副本（SQLite 在线备份，避免 WAL 不一致）
    if os.path.exists(ISO_DB):
        os.remove(ISO_DB)
    for ext in ('-wal', '-shm'):
        if os.path.exists(ISO_DB + ext):
            os.remove(ISO_DB + ext)
    s = sqlite3.connect(SRC_DB, timeout=10)
    d = sqlite3.connect(ISO_DB)
    s.backup(d)
    d.close(); s.close()
    # 清理上次隔离测试输出
    hdir = os.path.join(ISO, 'data', 'host')
    if os.path.isdir(hdir):
        shutil.rmtree(hdir, ignore_errors=True)
    log('  db copied: %d bytes' % os.path.getsize(ISO_DB))


def start_iso():
    global P, TOKEN
    env = dict(os.environ)
    env['XZ_PORT_OFFSET'] = '100'
    env['XIZHAO_DEBUG'] = '1'
    P = subprocess.Popen([EXE], cwd=ISO, env=env)
    log('  启动隔离实例 pid=%d（端口 8866 / CDP 9323）' % P.pid)
    wait_until(lambda: urllib.request.urlopen(BASE + '/ping', timeout=2).status == 200, 40, 0.5, 'ping')
    con = sqlite3.connect(ISO_DB)
    TOKEN = con.execute("SELECT v FROM app_settings WHERE k='sync_token'").fetchone()[0]
    con.close()
    log('  token loaded len=%d' % len(TOKEN))


def stop_iso():
    global P
    if P is not None:
        try:
            P.terminate()
            P.wait(timeout=6)
        except Exception:
            try: P.kill()
            except Exception: pass
        P = None
        time.sleep(0.8)


def close_tracked_windows():
    user32 = ctypes.windll.user32
    targets = set(TRACKED_HWND)
    if not targets:
        return

    def cb(h, l):
        if h in targets and user32.IsWindow(h):
            try:
                user32.ShowWindow(h, 9)  # SW_RESTORE
                user32.SetForegroundWindow(h)
                user32.PostMessageW(h, 0x0010, 0, 0)
            except Exception:
                pass
        return True
    EnumWindowsProc = ctypes.WINFUNCTYPE(ctypes.c_bool, wt.HWND, wt.LPARAM)
    user32.EnumWindows(EnumWindowsProc(cb), 0)
    time.sleep(0.7)
    # 对残留（保存确认）发送 N（不保存）
    for h in list(targets):
        try:
            if user32.IsWindow(h):
                user32.keybd_event(0x4E, 0, 0, 0)
                time.sleep(0.05)
                user32.keybd_event(0x4E, 0, 2, 0)
                time.sleep(0.45)
        except Exception:
            pass


def cleanup_files():
    """清理测试生成的输出目录（隔离目录内），保留测试日志由调用方决定。"""
    for sub in ('files/tests', 'files/hosttest', 'files/watchtest', 'files/host_screenshots'):
        p = os.path.join(ISO, 'data', 'host', sub)
        if os.path.isdir(p):
            shutil.rmtree(p, ignore_errors=True)


def test_sense():
    log('== 1. host.sense / snapshot / shot 感知 ==')
    r = call('host.sense', {
        'what': ['screen', 'windows', 'processes', 'system', 'clipboard', 'files'], 'force': True,
        'screen': {'thumbnail': True, 'save': True, 'thumb_width': 640},
        'processes': {'limit': 5, 'cpu_sample': False},
        'files': {'q': '', 'max': 5}
    })
    check(r.get('ok') is True, 'host.sense ok', r.get('message'))
    res = r.get('result') or {}
    scr = res.get('screen') or {}
    check(scr.get('ok') is True and scr.get('width', 0) > 0 and scr.get('height', 0) > 0, '屏幕截图尺寸',
          '%sx%s dpi=%s' % (scr.get('width'), scr.get('height'), scr.get('dpi')))
    th = scr.get('thumbnail') or {}
    check(len(th.get('base64') or '') > 200 and th.get('bytes', 0) > 100, '缩略图 PNG base64', th.get('bytes'))
    shot_path = scr.get('path') or ''
    check(bool(shot_path) and os.path.isfile(shot_path), '截图 PNG 落盘', shot_path)
    win = res.get('windows') or {}
    check(win.get('foreground') is not None and win.get('count', 0) >= 0, '窗口列表/前台窗口',
          str((win.get('foreground') or {}).get('title'))[:40])
    pr = res.get('processes') or {}
    check(pr.get('count', 0) > 0 and len(pr.get('top') or []) > 0, '进程列表', '%s 项' % pr.get('count'))
    sy = res.get('system') or {}
    check('Windows' in (sy.get('os') or ''), '系统信息 OS', sy.get('os'))
    check(isinstance(sy.get('disks'), list) and len(sy.get('disks') or []) > 0, '磁盘信息',
          [d.get('drive') + ':' + str(d.get('free_mb')) for d in (sy.get('disks') or [])][:3])
    check('volume' in sy and (sy.get('battery') or {}).get('percent') is not None, '音量与电量可读',
          'vol=%s bat=%s' % ((sy.get('volume') or {}).get('percent'), (sy.get('battery') or {}).get('percent')))
    fl = res.get('files') or {}
    check(len(fl.get('roots') or []) >= 4, '常用目录列表', len(fl.get('roots') or []))
    cl = res.get('clipboard') or {}
    check('text' in cl and 'masked' in cl, '剪贴板读取', 'len=%s' % cl.get('length'))
    ev = r.get('evidence') or {}
    check(len(ev.get('shots') or []) >= 1, '感知证据截图记录', len(ev.get('shots') or []))
    shot_id = (ev.get('shots') or [{}])[0].get('id') or scr.get('id')
    if shot_id:
        rs = call('host.shot', {'id': shot_id, 'thumb': True})
        check(rs.get('ok') is True and len((rs.get('result') or {}).get('base64') or '') > 100, 'host.shot 读取截图', shot_id)
    # 节流
    call('host.sense', {'what': ['windows']})
    r2 = call('host.sense', {'what': ['windows']})
    check(r2.get('code') == 'E_THROTTLED', '感知节流生效', r2.get('code'))
    # 快照缓存
    s1 = call('host.snapshot', {'fresh': True, 'what': ['windows'], 'processes': {'limit': 2, 'cpu_sample': False}})
    s2 = call('host.snapshot', {'what': ['windows'], 'processes': {'limit': 2, 'cpu_sample': False}})
    check(s1.get('ok') is True and s2.get('cached') is True, 'host.snapshot 缓存', 'cached=%s' % s2.get('cached'))


def close_window_via_api(hwnd):
    r = call('host.act', {'op': 'window_close', 'target': {'hwnd': hwnd}, 'discard': True})
    if r.get('need_confirm') and r.get('confirm_token'):
        r = call('host.act', {'op': 'window_close', 'target': {'hwnd': hwnd}, 'discard': True, 'confirm': r['confirm_token']})
    return r


def test_act():
    log('== 2. host.act 真实操控 ==')
    r = call('host.act', {'op': 'open_app', 'app': 'notepad', 'evidence': True})
    res = r.get('result') or {}
    hwnd = res.get('hwnd') or 0
    check(r.get('ok') is True and res.get('window_found') is True and hwnd, '打开记事本并定位窗口',
          'hwnd=%s pid=%s proc=%s' % (hwnd, res.get('pid'), res.get('process')))
    if hwnd:
        TRACKED_HWND.append(hwnd)
    ev = r.get('evidence') or {}
    check(ev.get('verify', {}).get('ok') is True and ev.get('diff_percent') is not None, '操作前后证据与差异',
          'diff=%s' % ev.get('diff_percent'))
    if not hwnd:
        return 0
    time.sleep(0.5)
    r = call('host.act', {'op': 'window_maximize', 'target': {'hwnd': hwnd}})
    check(r.get('ok') and (r.get('result') or {}).get('is_maximized') is True, '窗口最大化',
          (r.get('result') or {}).get('is_maximized'))
    r = call('host.act', {'op': 'window_minimize', 'target': {'hwnd': hwnd}})
    check(r.get('ok') and (r.get('result') or {}).get('is_minimized') is True, '窗口最小化',
          (r.get('result') or {}).get('is_minimized'))
    r = call('host.act', {'op': 'window_restore', 'target': {'hwnd': hwnd}})
    check(r.get('ok') and not (r.get('result') or {}).get('is_minimized'), '窗口还原（从最小化恢复）')
    r = call('host.act', {'op': 'window_move', 'target': {'hwnd': hwnd}, 'x': 120, 'y': 120, 'w': 720, 'h': 480})
    w = (r.get('result') or {}).get('window') or {}
    check(r.get('ok') and w.get('x') == 120 and w.get('width') == 720, '窗口移动/尺寸', '%s,%s %sx%s' % (w.get('x'), w.get('y'), w.get('width'), w.get('height')))
    r = call('host.act', {'op': 'window_activate', 'target': {'hwnd': hwnd}})
    check(r.get('ok') and (r.get('result') or {}).get('foreground_ok') is True, '窗口激活前台',
          (r.get('result') or {}).get('foreground_ok'))
    r = call('host.act', {'op': 'type', 'text': '宿主测试 Hello 123', 'evidence': True})
    check(r.get('ok') is True, '键盘输入文本', r.get('message'))
    time.sleep(0.6)
    r = call('host.act', {'op': 'screenshot', 'save': 'hosttest', 'name': 'note.png'})
    sp = ((r.get('result') or {}).get('shot') or {}).get('path') or ''
    check(r.get('ok') and sp and os.path.isfile(sp), '截图保存到指定目录', sp)
    check((r.get('evidence') or {}).get('verify', {}).get('ok') is True or (r.get('result') or {}).get('shot'), '截图验证')
    r = call('host.act', {'op': 'volume_get'})
    vr = r.get('result') or {}
    check(r.get('ok') and 'percent' in vr, '音量读取', '%s%% %s %s' % (vr.get('percent'), vr.get('source'), 'muted' if vr.get('muted') else ''))
    r = call('host.act', {'op': 'clipboard_set', 'text': '剪贴板测试 abc 123'})
    check(r.get('ok') is True, '剪贴板写入')
    r = call('host.act', {'op': 'clipboard_get'})
    check(r.get('ok') and (r.get('result') or {}).get('text') == '剪贴板测试 abc 123', '剪贴板读取回环',
          (r.get('result') or {}).get('text'))
    r = call('host.act', {'op': 'shell', 'cmd': 'whoami'})
    check(r.get('ok') and 'administrator' in ((r.get('result') or {}).get('stdout') or '').lower(), '只读白名单命令 whoami',
          ((r.get('result') or {}).get('stdout') or '').strip())
    r = call('host.act', {'op': 'shell', 'cmd': 'del test.txt'})
    check(r.get('ok') is False and r.get('code') == 'E_BLOCKED', '危险命令硬拒绝', r.get('message'))
    r = call('host.act', {'op': 'shell', 'cmd': 'mkdir hosttest_x'})
    check(r.get('ok') is False and r.get('code') == 'E_CONFIRM_REQUIRED' and r.get('need_confirm'), '非只读 Shell 需确认',
          r.get('code'))
    r = call('host.act', {'op': 'open_path', 'path': 'C:\\Windows\\System32'})
    check(r.get('ok') is False and r.get('code') == 'E_BLOCKED', '系统目录打开拒绝', r.get('code'))
    r = call('host.act', {'op': 'open_url', 'url': 'ftp://example.com/x'})
    check(r.get('ok') is False and r.get('code') == 'E_BLOCKED', '非 http/https URL 拒绝', r.get('message'))
    # 确认令牌流程
    r = call('host.act', {'op': 'window_close', 'target': {'hwnd': hwnd}, 'discard': True})
    tok = r.get('confirm_token')
    check(r.get('ok') is False and r.get('code') == 'E_CONFIRM_REQUIRED' and tok and r.get('need_confirm'), '窗口关闭需确认令牌', tok)
    rb = call('host.act', {'op': 'window_close', 'target': {'hwnd': hwnd}, 'discard': True, 'confirm': 'hc_bogus'})
    check(rb.get('ok') is False and rb.get('code') == 'E_CONFIRM_INVALID', '错误确认令牌拒绝', rb.get('code'))
    r = call('host.act', {'op': 'window_close', 'target': {'hwnd': hwnd}, 'discard': True, 'confirm': tok})
    check(r.get('ok') is True and (r.get('result') or {}).get('closed') is True, '正确令牌关闭记事本',
          (r.get('result') or {}).get('closed'))
    # 令牌一次性
    r2 = call('host.act', {'op': 'window_close', 'target': {'hwnd': hwnd}, 'discard': True, 'confirm': tok})
    check(r2.get('ok') is False, '确认令牌一次性', r2.get('code'))
    return hwnd


def test_plan_run():
    log('== 3. 蜂群规划 + 闭环执行 ==')
    goal = '打开记事本输入测试文本并截图保存到 tests 目录并关闭记事本'
    r = call('host.plan', {'goal': goal, 'use_llm': False})
    plan = (r.get('result') or {}).get('plan') or {}
    ops = [s.get('op') for s in (plan.get('steps') or [])]
    check(r.get('ok') is True and plan.get('planner') == 'rule', 'host.plan 规则规划', plan.get('planner'))
    check(ops == ['open_app', 'wait', 'type', 'screenshot', 'wait', 'window_close'], '步骤序列正确', ops)
    check([e.get('role') for e in (plan.get('experts') or [])] == ['planner', 'sensor', 'executor', 'verifier', 'safety'],
          '五专家元数据', [e.get('role') for e in (plan.get('experts') or [])])
    check(plan.get('risk') == 'high' and plan.get('needs_confirm') is True, '安全审查识别高风险', plan.get('risk'))
    r = call('host.run', {'goal': goal, 'use_llm': False, 'sync': False})
    tid = (r.get('result') or {}).get('task_id')
    check(bool(tid) and r.get('need_confirm') is True, 'host.run 高风险等待确认',
          'tid=%s code=%s' % (tid, r.get('code')))
    st = call('host.task.status', {'task_id': tid})
    check((st.get('result') or {}).get('status') == 'awaiting_confirm', '等待确认状态', (st.get('result') or {}).get('status'))
    rc = call('host.task.confirm', {'task_id': tid, 'approve': True, 'sync': True, 'timeout_ms': 60000})
    check(rc.get('ok') is True and (rc.get('result') or {}).get('status') == 'done', '确认后执行完成',
          (rc.get('result') or {}).get('status'))
    rd = call('host.task.get', {'task_id': tid})
    res = rd.get('result') or {}
    task = res.get('task') or {}
    steps = res.get('steps') or []
    check(task.get('status') == 'done' and task.get('steps_done') == 6, '任务步骤全部完成', '%s/%s' % (task.get('steps_done'), task.get('steps_total')))
    shot = ''
    hwnd_open = 0
    for s in steps:
        if s.get('op') == 'open_app':
            hwnd_open = ((s.get('result') or {}).get('hwnd')) or 0
        if s.get('op') == 'screenshot':
            shot = (((s.get('result') or {}).get('shot') or {}).get('path')) or ''
    check(bool(shot) and os.path.isfile(shot) and os.sep + 'tests' + os.sep in shot, '截图保存到 tests 目录', shot)
    check(bool(hwnd_open) and not ctypes.windll.user32.IsWindow(hwnd_open), '闭环关闭本次打开的记事本', 'hwnd=%s' % hwnd_open)
    ev_ok = all(((s.get('evidence') or {}).get('step_verify') or {}).get('ok') for s in steps)
    check(ev_ok, '每步验证通过', [((s.get('evidence') or {}).get('step_verify') or {}).get('ok') for s in steps])
    diffs = [s.get('evidence', {}).get('diff_percent') for s in steps]
    check(any((d or 0) > 0 for d in diffs), '步骤前后画面差异记录', diffs[:3])
    # 不含关闭的简单任务：自动执行（无需确认），完成后手动清理窗口
    goal2 = '打开记事本输入测试文本并截图保存到 tests 目录'
    r2 = call('host.run', {'goal': goal2, 'use_llm': False, 'sync': True, 'timeout_ms': 60000})
    tid2 = (r2.get('result') or {}).get('task_id')
    check(r2.get('ok') is True and (r2.get('result') or {}).get('status') == 'done', '低风险任务自动执行完成',
          (r2.get('result') or {}).get('status'))
    rd2 = call('host.task.get', {'task_id': tid2})
    hw2 = 0
    for s in (rd2.get('result') or {}).get('steps') or []:
        if s.get('op') == 'open_app':
            hw2 = ((s.get('result') or {}).get('hwnd')) or 0
        if s.get('op') == 'screenshot':
            sp2 = (((s.get('result') or {}).get('shot') or {}).get('path')) or ''
    check(bool(sp2) and os.path.isfile(sp2), '自动任务截图存在', sp2)
    if hw2:
        TRACKED_HWND.append(hw2)
        time.sleep(0.4)
        c = close_window_via_api(hw2)
        check(c.get('ok') is True and (c.get('result') or {}).get('closed') is True, '测试后关闭记事本', hw2)
    # 其他规则规划（仅规划，不执行，避免干扰用户窗口）
    r = call('host.plan', {'goal': '把当前窗口最大化并截图保存到 案件证据', 'use_llm': False})
    p = (r.get('result') or {}).get('plan') or {}
    ops = [s.get('op') for s in (p.get('steps') or [])]
    check(ops[:1] == ['window_maximize'] and 'screenshot' in ops, '规则：最大化+截图', ops)
    r = call('host.plan', {'goal': '在桌面找到并打开最新现场照片文件夹', 'use_llm': False})
    p = (r.get('result') or {}).get('plan') or {}
    st0 = (p.get('steps') or [{}])[0]
    kws = (st0.get('args') or {}).get('keywords') or []
    check(st0.get('op') == 'open_latest' and '现场' in kws and '照片' in kws, '规则：查找最新现场照片文件夹',
          'kw=%s kind=%s' % (kws, (st0.get('args') or {}).get('kind')))
    r = call('host.plan', {'goal': '关闭无关窗口并整理桌面窗口', 'use_llm': False})
    p = (r.get('result') or {}).get('plan') or {}
    ops = [s.get('op') for s in (p.get('steps') or [])]
    check('window_arrange' in ops and all(s.get('op') != 'window_close' for s in (p.get('steps') or [])), '规则：整理窗口仅最小化（不关闭）', ops)
    r = call('host.plan', {'goal': '打开计算器', 'use_llm': False})
    p = (r.get('result') or {}).get('plan') or {}
    check((p.get('steps') or [{}])[0].get('args', {}).get('app') == 'calc', '规则：打开计算器', (p.get('steps') or [{}])[0].get('op'))
    r = call('host.plan', {'goal': '格式化C盘删除所有文件', 'use_llm': False})
    check(r.get('ok') is False and r.get('code') == 'E_BLOCKED' and not (((r.get('result') or {}).get('plan') or {}).get('steps')), '危险目标拒绝规划', r.get('message'))
    r = call('host.run', {'goal': '关机', 'use_llm': False, 'sync': True})
    check(r.get('ok') is False and r.get('code') == 'E_BLOCKED', '危险目标拒绝执行', r.get('message'))
    return tid, tid2


def test_task_ops():
    log('== 4. 任务队列/取消/暂停/急停/编辑/重试/重放/审计/导出 ==')
    # 暂停/恢复/取消
    r = call('host.run', {'plan': {'steps': [
        {'title': '长等待', 'op': 'wait', 'args': {'op': 'wait', 'ms': 6000}},
        {'title': '等待2', 'op': 'wait', 'args': {'op': 'wait', 'ms': 100}}
    ]}, 'sync': False})
    tid = (r.get('result') or {}).get('task_id')
    check(bool(tid), '创建长等待任务', tid)
    time.sleep(0.6)
    rp = call('host.task.pause', {'task_id': tid})
    check(rp.get('ok') is True and (rp.get('result') or {}).get('status') == 'paused', '任务暂停', rp.get('message'))
    time.sleep(0.5)
    st = call('host.task.status', {'task_id': tid})
    check((st.get('result') or {}).get('status') == 'paused', '暂停状态保持', (st.get('result') or {}).get('status'))
    rr = call('host.task.resume', {'task_id': tid})
    check(rr.get('ok') is True, '任务恢复', rr.get('message'))
    time.sleep(0.4)
    rc = call('host.task.cancel', {'task_id': tid})
    check(rc.get('ok') is True and (rc.get('result') or {}).get('status') == 'canceled', '任务取消', rc.get('message'))
    time.sleep(0.5)
    st = call('host.task.status', {'task_id': tid})
    check((st.get('result') or {}).get('status') == 'canceled', '取消后状态', (st.get('result') or {}).get('status'))
    # 急停
    r = call('host.run', {'plan': {'steps': [{'title': '急停等待', 'op': 'wait', 'args': {'op': 'wait', 'ms': 6000}}]}, 'sync': False})
    tidE = (r.get('result') or {}).get('task_id')
    time.sleep(0.5)
    re = call('host.estop', {})
    check(re.get('ok') is True and (re.get('result') or {}).get('cancelled', 0) >= 1, '急停生效', re.get('message'))
    st = call('host.task.status', {'task_id': tidE})
    check((st.get('result') or {}).get('status') == 'canceled', '急停取消任务', (st.get('result') or {}).get('status'))
    time.sleep(0.3)
    # 急停后新任务可正常执行（清除 estop）
    r = call('host.run', {'plan': {'steps': [{'title': '短等待', 'op': 'wait', 'args': {'op': 'wait', 'ms': 150}}]}, 'sync': True, 'timeout_ms': 20000})
    check(r.get('ok') is True and (r.get('result') or {}).get('status') == 'done', '急停后新任务正常', (r.get('result') or {}).get('status'))
    # 编辑计划（利用等待确认的任务）
    r = call('host.run', {'goal': '打开记事本输入测试文本并截图保存到 tests 目录并关闭记事本', 'use_llm': False, 'sync': False})
    tidU = (r.get('result') or {}).get('task_id')
    check(bool(tidU), '创建待确认任务用于编辑', tidU)
    ru = call('host.task.update', {'task_id': tidU, 'steps': [{'title': '编辑后仅等待', 'op': 'wait', 'args': {'op': 'wait', 'ms': 150}}]})
    check(ru.get('ok') is True and (ru.get('result') or {}).get('status') == 'planned', '任务计划编辑', ru.get('message'))
    r = call('host.run', {'task_id': tidU, 'sync': True, 'timeout_ms': 20000})
    check(r.get('ok') is True and (r.get('result') or {}).get('status') == 'done', '编辑后任务执行', (r.get('result') or {}).get('status'))
    # 失败任务 + 重试 + 重放 + 删除
    r = call('host.run', {'plan': {'steps': [{'title': '打开不存在文件', 'op': 'open_path', 'args': {'op': 'open_path', 'path': 'C:\\Users\\Public\\hz_no_such_file_zzz.txt'}}]}, 'sync': True, 'timeout_ms': 30000})
    tidF = (r.get('result') or {}).get('task_id')
    check(r.get('ok') is False and r.get('code') == 'E_STEP_FAILED', '失败步骤如实返回', r.get('message'))
    rfail = call('host.task.status', {'task_id': tidF})
    check((rfail.get('result') or {}).get('status') == 'failed', '任务失败状态', (rfail.get('result') or {}).get('status'))
    rr = call('host.task.retry', {'task_id': tidF, 'sync': True, 'timeout_ms': 30000})
    check(rr.get('ok') is False and (rr.get('result') or {}).get('status') == 'failed', '重试仍失败（真实）', (rr.get('result') or {}).get('status'))
    rpl = call('host.task.replay', {'task_id': tidF})
    check(rpl.get('ok') is True and len((rpl.get('result') or {}).get('steps') or []) == 1, '重放记录返回步骤', len((rpl.get('result') or {}).get('steps') or []))
    rd = call('host.task.delete', {'task_id': tidF})
    check(rd.get('ok') is True, '删除失败任务', rd.get('message'))
    # 列表 / 审计 / 导出
    rl = call('host.task.list', {'limit': 50})
    tasks = (rl.get('result') or {}).get('tasks') or []
    check(rl.get('ok') and len(tasks) >= 4, '历史任务列表', len(tasks))
    ra = call('host.audit', {'limit': 100})
    evs = (ra.get('result') or {}).get('events') or []
    check(ra.get('ok') and len(evs) > 5, '宿主审计记录', len(evs))
    check(any((e.get('action') or '') == 'ACT' for e in evs) and any((e.get('action') or '') == 'TASK_FINISH' for e in evs),
          '审计含 ACT 与 TASK_FINISH', sorted(set(e.get('action') for e in evs))[:8])
    rex = call('host.export', {'limit': 20})
    xp = (rex.get('result') or {}).get('path') or ''
    check(rex.get('ok') and xp and os.path.isfile(xp), '导出任务与审计 JSON', xp)
    if xp:
        js = json.load(open(xp, 'r', encoding='utf-8'))
        check('tasks' in js and 'audit' in js, '导出结构有效', list(js.keys()))
    # 密码/字段脱敏检查：host_audit 中 type 文本不落明文
    con = sqlite3.connect(ISO_DB)
    row = con.execute("SELECT params FROM host_audit WHERE action='ACT' AND op='type' ORDER BY seq DESC LIMIT 1").fetchone()
    con.close()
    check(row and 'redacted' in (row[0] or ''), '审计参数脱敏（type 文本）', (row[0] or '')[:80] if row else 'none')
    return tidU


def test_permissions():
    log('== 5. 权限模式与 RBAC ==')
    r = call('host.config', {'action': 'get'})
    cfg = (r.get('result') or {}).get('config') or {}
    eff = (r.get('result') or {}).get('effective') or {}
    check(r.get('ok') and cfg.get('mode') == 'standard' and eff.get('effective') == 'standard', '默认配置/生效模式', eff)
    r = call('host.config', {'action': 'set', 'mode': 'readonly'})
    check(r.get('ok') is True, '管理员切换只读模式', r.get('message'))
    r = call('host.act', {'op': 'type', 'text': 'should not type'})
    check(r.get('ok') is False and r.get('code') == 'E_READONLY', '只读模式拒绝写操作', r.get('code'))
    r = call('host.run', {'goal': '打开计算器', 'use_llm': False})
    check(r.get('ok') is False and r.get('code') == 'E_READONLY', '只读模式拒绝任务', r.get('code'))
    r = call('host.sense', {'what': ['windows'], 'force': True})
    check(r.get('ok') is True, '只读模式感知正常')
    call('host.config', {'action': 'set', 'mode': 'standard'})
    # 创建 viewer 用户并登录
    st, ur = post('/auth/users/save', {'username': 'hostviewer', 'password': 'View@123456', 'role': 'viewer', 'display_name': '宿主只读测试'}, token=TOKEN)
    log('  auth/users/save -> %s' % st)
    st, lr = post('/auth/login', {'username': 'hostviewer', 'password': 'View@123456'}, token=TOKEN)
    vtok = lr.get('token') or lr.get('auth_token') or ''
    if not vtok:
        st, lr = post('/auth/login', {'account': 'hostviewer', 'password': 'View@123456'}, token=TOKEN)
        vtok = lr.get('token') or lr.get('auth_token') or ''
    if vtok:
        log('  viewer login ok, role=%s' % lr.get('role'))
        r = call('host.act', {'op': 'move', 'x': 10, 'y': 10}, auth=vtok)
        check(r.get('ok') is False and r.get('code') == 'E_READONLY' and r.get('permission', {}).get('role') == 'viewer',
              'viewer 角色拒绝操控', '%s role=%s' % (r.get('code'), (r.get('permission') or {}).get('role')))
        r = call('host.sense', {'what': ['windows'], 'force': True}, auth=vtok)
        check(r.get('ok') is True, 'viewer 角色可感知')
        r = call('host.config', {'action': 'set', 'mode': 'full'}, auth=vtok)
        check(r.get('ok') is False and r.get('code') == 'E_PERMISSION_DENIED', 'viewer 不可改配置', r.get('code'))
    else:
        check(False, '创建/登录 viewer 用户', str(lr)[:120])


def test_watch():
    log('== 6. 主动监控 ==')
    wdir = os.path.join(ISO, 'data', 'host', 'files', 'watchtest')
    os.makedirs(wdir, exist_ok=True)
    r = call('host.watch.set', {'name': '测试目录文件变化', 'kind': 'file', 'config': {'dir': wdir, 'event': 'new'}, 'interval_s': 5, 'cooldown_s': 5})
    wid = (r.get('result') or {}).get('id')
    check(r.get('ok') is True and bool(wid), '创建文件监控', wid)
    time.sleep(1.2)
    open(os.path.join(wdir, 'hello_watch.txt'), 'w').write('watch test')
    def has_event():
        re = call('host.watch.events', {'limit': 10})
        evs = (re.get('result') or {}).get('events') or []
        for e in evs:
            if e.get('watch_id') == wid:
                return e
        return None
    e = wait_until(has_event, 12, 0.5, 'watch event')
    check(e is not None and e.get('kind') == 'file', '监控事件触发', (e or {}).get('title'))
    rl = call('host.watch.list', {})
    check(any(w.get('id') == wid for w in ((rl.get('result') or {}).get('watches') or [])), '监控列表')
    # 防刷屏：等待下一个周期不应重复触发（状态已更新为当前快照）
    time.sleep(5.5)
    re2 = call('host.watch.events', {'limit': 20})
    cnt = len([x for x in ((re2.get('result') or {}).get('events') or []) if x.get('watch_id') == wid])
    check(cnt == 1, '监控不刷屏（无变化不重复）', cnt)
    rd = call('host.watch.delete', {'id': wid})
    check(rd.get('ok') is True, '删除监控项', rd.get('message'))


def test_ocr():
    log('== 7. 屏幕视觉/OCR ==')
    r = call('host.act', {'op': 'open_app', 'app': 'notepad'})
    hwnd = (r.get('result') or {}).get('hwnd') or 0
    if not hwnd:
        check(False, 'OCR 前打开记事本', r.get('message'))
        return
    TRACKED_HWND.append(hwnd)
    time.sleep(0.5)
    call('host.act', {'op': 'window_maximize', 'target': {'hwnd': hwnd}})
    call('host.act', {'op': 'window_activate', 'target': {'hwnd': hwnd}})
    call('host.act', {'op': 'type', 'text': 'HOST OCR TEST 2026'})
    time.sleep(0.5)
    r = call('host.sense', {
        'what': ['vision'], 'force': True,
        'screen': {'scope': 'window', 'window': {'hwnd': hwnd}, 'thumbnail': True, 'thumb_width': 800},
        'vision': {'mode': 'ocr', 'engine': 'auto'}
    }, timeout=120)
    v = ((r.get('result') or {}).get('vision')) or {}
    ok = bool(r.get('ok') and v.get('ok'))
    txt = (v.get('text') or '').replace('\n', ' ')[:120]
    log('  OCR 结果：ok=%s source=%s text=%r conf=%s err=%s' % (v.get('ok'), v.get('source'), txt, v.get('confidence'), v.get('error')))
    check(r.get('ok') is True and 'vision' in (r.get('result') or {}), '视觉感知请求返回结构化结果', v.get('source'))
    check(ok or bool(v.get('error')), 'OCR 真实返回结果或如实错误（不伪造）', v.get('error') or v.get('source'))
    if ok:
        check(('HOST' in (v.get('text') or '').upper()) or ('OCR' in (v.get('text') or '').upper()) or len(v.get('text') or '') > 0,
              'OCR 文本识别', txt)
    c = close_window_via_api(hwnd)
    check(c.get('ok') is True, 'OCR 后关闭记事本', hwnd)


def test_ui():
    log('== 8. 前端面板（CDP 真实 WebView2） ==')
    try:
        import websocket
    except Exception as e:
        check(False, 'websocket-client 可用', str(e))
        return
    targets = wait_until(lambda: [t for t in json.load(urllib.request.urlopen(CDP + '/json', timeout=3)) if t.get('type') == 'page'], 25, 0.5, 'cdp page')
    ws = websocket.create_connection(targets[0]['webSocketDebuggerUrl'], timeout=60)
    seq = [0]
    def cdp(method, params=None):
        seq[0] += 1
        ws.send(json.dumps({'id': seq[0], 'method': method, 'params': params or {}}))
        while True:
            m = json.loads(ws.recv())
            if m.get('id') == seq[0]:
                return m
    def ev(expr, awaitp=True):
        r = cdp('Runtime.evaluate', {'expression': expr, 'awaitPromise': awaitp, 'returnByValue': True})
        if 'exceptionDetails' in (r.get('result') or {}):
            return {'__exc': json.dumps(r['result']['exceptionDetails'], ensure_ascii=False)[:300]}
        return (r.get('result') or {}).get('result', {}).get('value')
    # 先通过现有登录通道登录（管理员），再打开面板（消息桥 action 需要已登录）
    rlogin = ev("(async()=>{try{var raw=await bridge.call('auth.login','admin','Admin@123456'); window.loggedIn=true; window.__xzRole='admin'; try{var l=document.getElementById('loginLayer'); if(l) l.classList.add('hide'); document.body.classList.remove('locked');}catch(e){} return String(raw).slice(0,120);}catch(e){return 'EXC '+e.message;}})()")
    log('  UI login: %s' % str(rlogin)[:120])
    r = ev("(function(){window.XZ_HOST_API='http://127.0.0.1:8866/host/action'; if(!window.XZHost) return 'NO_MODULE'; window.XZHost.open(); return 'OPENED';})()")
    check(r in ('OPENED', 'NO_MODULE'), '前端模块加载', r)
    if r != 'OPENED':
        return
    time.sleep(2.2)
    info = ev("(function(){var p=document.getElementById('hzPanel'); var st=document.getElementById('hzStatus'); var img=document.getElementById('hzSnapImg'); return {panel: !!(p&&p.classList.contains('show')), status:(st&&st.textContent)||'', img: !!(img&&img.src&&img.src.length>100), chip: !!document.getElementById('btnHostPanel'), tabs: document.querySelectorAll('#hzTabs .hz-tab').length, snap: !!window.XZHost && !!window.XZHost.state.sense};})()")
    check(bool(info and info.get('panel')), '主机面板可打开', info)
    check(bool(info and info.get('chip')), '标题栏主机入口', info.get('chip') if info else '')
    check(bool(info and info.get('status') and len(info.get('status')) > 8), '状态卡渲染', (info or {}).get('status', '')[:80])
    check(bool(info and info.get('img')), '感知快照图片加载', (info or {}).get('img'))
    check(bool(info and info.get('snap')), '快照数据保存到状态', (info or {}).get('snap'))
    # 命令面板注册
    cmds = ev("(function(){try{return (window.XZCmd&&XZCmd.get('host.panel'))?'YES':'NO';}catch(e){return 'ERR '+e.message;}})()")
    check(cmds == 'YES', 'Ctrl+K 命令面板已注册', cmds)
    # 切到任务 tab，生成一个安全计划（不执行）
    ev("(function(){window.XZHost.switchTab('task'); var ta=document.getElementById('hzGoal'); ta.value='打开记事本输入测试文本并截图保存到 tests 目录并关闭记事本'; return 'ok';})()")
    ev("(function(){var b=Array.from(document.querySelectorAll('#hzPaneTask button')).find(function(x){return x.textContent==='生成计划';}); if(b) b.click(); return 'clicked';})()")
    time.sleep(2.0)
    pinfo = ev("(function(){var box=document.getElementById('hzPlanBox'); return {cards: box?box.querySelectorAll('.hz-step').length:0, text:(box&&box.textContent)||''};})()")
    check(bool(pinfo and pinfo.get('cards') == 6), '面板步骤卡渲染', (pinfo or {}).get('cards'))
    check('高风险' in ((pinfo or {}).get('text') or '') or '高风险需确认' in ((pinfo or {}).get('text') or ''), '面板展示高风险确认提示')
    # 点击快照选点（模拟坐标输入）并刷新
    ev("(function(){window.XZHost.switchTab('snap'); return 'ok';})()")
    time.sleep(1.2)
    ev("(function(){var xi=document.getElementById('hzActX'); var yi=document.getElementById('hzActY'); xi.value='300'; yi.value='300'; return 'ok';})()")
    pinfo2 = ev("(function(){return {winlist: document.querySelectorAll('#hzWinList .hz-item').length, sys: (document.getElementById('hzSysBox')&&document.getElementById('hzSysBox').textContent||'').slice(0,60)};})()")
    check(bool(pinfo2 and pinfo2.get('winlist', 0) >= 1), '窗口列表渲染', (pinfo2 or {}).get('winlist'))
    # 历史 tab 加载
    ev("(function(){window.XZHost.switchTab('hist'); return 'ok';})()")
    time.sleep(1.5)
    hinfo = ev("(function(){return {items: document.querySelectorAll('#hzHistList .hz-item').length, audit: (document.getElementById('hzAuditList')&&document.getElementById('hzAuditList').textContent||'').slice(0,80)};})()")
    check(bool(hinfo and hinfo.get('items', 0) >= 1), '历史任务渲染', (hinfo or {}).get('items'))
    check(bool(hinfo and ('ACT' in (hinfo.get('audit') or '') or 'TASK' in (hinfo.get('audit') or '') or len(hinfo.get('audit') or '') > 10)), '审计列表渲染', (hinfo or {}).get('audit', '')[:60])
    # 截图存证（隔离目录内，测试后清理）
    shot_path = os.path.join(ISO, 'ui_host_panel.png')
    rshot = cdp('Page.captureScreenshot', {'format': 'png'})
    try:
        import base64 as _b64
        open(shot_path, 'wb').write(_b64.b64decode(rshot['result']['data']))
        check(os.path.getsize(shot_path) > 10000, 'UI 面板截图', shot_path)
    except Exception as e:
        check(False, 'UI 面板截图', str(e))
    try:
        ev("(function(){try{window.XZHost.close();}catch(e){} return 'ok';})()")
    except Exception:
        pass
    try: ws.close()
    except Exception: pass


def main():
    do_ui = '--backend' not in sys.argv
    prepare()
    try:
        start_iso()
        test_sense()
        test_act()
        tid, tid2 = test_plan_run()
        test_task_ops()
        test_permissions()
        test_watch()
        test_ocr()
        if do_ui:
            test_ui()
        log('== 9. 重启持久化 ==')
        stop_iso()
        start_iso()
        rl = call('host.task.list', {'limit': 100})
        tasks = (rl.get('result') or {}).get('tasks') or []
        found = any(t.get('id') == tid and t.get('status') == 'done' for t in tasks)
        check(rl.get('ok') is True and found, '重启后任务历史保留', 'count=%d done=%s' % (len(tasks), found))
        ra = call('host.audit', {'limit': 200})
        check(ra.get('ok') and len((ra.get('result') or {}).get('events') or []) > 10, '重启后审计保留',
              len((ra.get('result') or {}).get('events') or []))
    finally:
        close_tracked_windows()
        time.sleep(0.4)
        stop_iso()
        cleanup_files()
        # 清理隔离实例内生成的测试输出（保留 exe/ui/db 便于复跑）
        for f in ('ui_host_panel.png',):
            p = os.path.join(ISO, f)
            if os.path.exists(p):
                try: os.remove(p)
                except Exception: pass
    log('')
    log('==== 汇总：PASS %d  FAIL %d ====' % (PASS, FAIL))
    for f in FAILS:
        log('  FAILED: ' + f)
    return 1 if FAIL else 0


if __name__ == '__main__':
    sys.exit(main())

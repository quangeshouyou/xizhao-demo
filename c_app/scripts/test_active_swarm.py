# -*- coding: utf-8 -*-
"""主动蜂群后台调度与巡检 第一阶段 真实端到端验证。
启动 XizhaoC.exe（XIZHAO_DEBUG=1，缩短轮询/巡检间隔，并设置步骤延迟测试钩子），
通过真实 HTTP 接口、真实数据库与 CDP 消息桥验证全部功能；结束时清理测试数据。
"""
import json, os, sys, time, sqlite3, subprocess, threading, urllib.request, urllib.error, datetime

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DB = os.path.join(ROOT, 'data', 'xizhao.db')
EXE = os.path.join(ROOT, 'XizhaoC.exe')
BASE = 'http://127.0.0.1:8766'
CDP = 'http://127.0.0.1:9223'
TS = str(int(time.time()))
CASE_ID = 'case_swarm_' + TS
TOKEN = ''

def now_local(delta_sec=0):
    return (datetime.datetime.now() + datetime.timedelta(seconds=delta_sec)).strftime('%Y-%m-%d %H:%M:%S')

def db():
    con = sqlite3.connect(DB, timeout=10)
    con.row_factory = sqlite3.Row
    return con

def http(method, path, body=None, timeout=60, token=None):
    h = {'Content-Type': 'application/json'}
    tk = TOKEN if token is None else token
    if tk:
        h['X-Sync-Token'] = tk
    data = json.dumps(body, ensure_ascii=False).encode('utf-8') if body is not None else None
    r = urllib.request.Request(BASE + path, data=data, headers=h, method=method)
    try:
        with urllib.request.urlopen(r, timeout=timeout) as resp:
            b = resp.read()
            return resp.status, json.loads(b.decode('utf-8')) if b else {}
    except urllib.error.HTTPError as e:
        b = e.read()
        try:
            return e.code, json.loads(b.decode('utf-8'))
        except Exception:
            return e.code, b.decode('utf-8', 'replace')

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
    raise AssertionError('timeout waiting: %s (last=%r)' % (desc, last))

def cleanup(case_id, health_code):
    con = db()
    try:
        run_ids = [r['run_id'] for r in con.execute('SELECT run_id FROM agent_runs WHERE case_id=?', (case_id,))]
        for rid in run_ids:
            con.execute('DELETE FROM agent_run_steps WHERE run_id=?', (rid,))
        con.execute('DELETE FROM agent_runs WHERE case_id=?', (case_id,))
        con.execute("DELETE FROM agent_suggestions WHERE case_id=? OR content LIKE ?", (case_id, '%' + case_id + '%'))
        con.execute('DELETE FROM patrol_state WHERE case_id=?', (case_id,))
        con.execute('DELETE FROM agent_budget WHERE case_id=?', (case_id,))
        con.execute('DELETE FROM agent_tasks WHERE case_id=?', (case_id,))
        con.execute('DELETE FROM agent_blackboard WHERE case_id=?', (case_id,))
        con.execute('DELETE FROM scene_annotations WHERE case_id=?', (case_id,))
        con.execute('DELETE FROM case_events WHERE case_id=?', (case_id,))
        con.execute('DELETE FROM evidence WHERE case_id=?', (case_id,))
        con.execute('DELETE FROM deadlines WHERE case_id=?', (case_id,))
        con.execute('DELETE FROM orch_state WHERE case_id=?', (case_id,))
        con.execute('DELETE FROM kg_nodes WHERE case_id=?', (case_id,))
        con.execute('DELETE FROM kg_edges WHERE case_id=?', (case_id,))
        con.execute('DELETE FROM kg_facts WHERE case_id=?', (case_id,))
        con.execute('DELETE FROM kg_conflicts WHERE case_id=?', (case_id,))
        con.execute("DELETE FROM event_stream WHERE payload LIKE ?", ('%' + case_id + '%',))
        con.execute('DELETE FROM agent_health WHERE agent_code=?', (health_code,))
        con.execute('DELETE FROM cases WHERE id=?', (case_id,))
        mx = con.execute('SELECT COALESCE(MAX(seq),0) FROM event_stream').fetchone()[0]
        con.execute("UPDATE agent_event_offsets SET seq=? WHERE consumer='orchestrator' AND seq>?", (mx, mx))
        con.commit()
    finally:
        con.close()

def cdp_targets():
    with urllib.request.urlopen(CDP + '/json', timeout=5) as r:
        return json.load(r)

def cdp_action(c, name, args):
    expr = ("(async()=>{try{const raw=await bridge.call('action',%s,JSON.stringify(%s));"
            "return typeof raw==='string'?raw:JSON.stringify(raw);}catch(e){return JSON.stringify({ok:false,message:String(e)});}})()"
            % (json.dumps(name), json.dumps(args, ensure_ascii=False)))
    r = c.call('Runtime.evaluate', {'expression': expr, 'returnByValue': True, 'awaitPromise': True, 'userGesture': True})
    if 'exceptionDetails' in r:
        raise RuntimeError('CDP JS error: ' + json.dumps(r['exceptionDetails'], ensure_ascii=False)[:400])
    val = r.get('result', {}).get('value')
    return json.loads(val)

def main():
    global TOKEN
    proc = None
    health_code = 'bogus_swarm_agent'
    try:
        print('== fixture setup ==')
        con = db()
        now = now_local()
        due = now_local(3600)
        con.execute("INSERT INTO cases(id,case_no,type,title,status,severity,org_id,owner,summary,occurred_at,created_at) "
                    "VALUES(?,?,?,?,?,?,?,?,?,?,?)",
                    (CASE_ID, 'SWARM-' + TS, 'OTHER', '蜂群后调测试案件', 'OPEN', 'MEDIUM', 'test', 'admin', 'active swarm test', now, now))
        dl_id = 'dl_swarm_' + TS
        con.execute("INSERT INTO deadlines(id,case_id,measure_id,node_type,due_at,status,legal_basis) VALUES(?,?,?,?,?,?,?)",
                    (dl_id, CASE_ID, '', '测试到期节点', due, 'PENDING', '测试法条'))
        ev_id = 'ev_swarm_' + TS
        con.execute("INSERT INTO evidence(id,case_id,code,type,status,source,hash,description,collected_at) VALUES(?,?,?,?,?,?,?,?,?)",
                    (ev_id, CASE_ID, 'EV-SWARM-' + TS, '物证', 'EXTRACTED', 'test', '0' * 64, '巡检测试证据', now))
        con.commit()
        con.close()
        print('  case=%s deadline=%s due=%s evidence=%s' % (CASE_ID, dl_id, due, ev_id))

        env = dict(os.environ)
        env['XIZHAO_DEBUG'] = '1'
        env['XIZHAO_ORCH_POLL_MS'] = '400'
        env['XIZHAO_PATROL_INTERVAL_MS'] = '1500'
        env['XIZHAO_DAG_STEP_DELAY_MS'] = '300'
        print('== launch XizhaoC.exe ==')
        proc = subprocess.Popen([EXE], cwd=ROOT, env=env)
        print('  pid=%d' % proc.pid)
        wait_until(lambda: urllib.request.urlopen(BASE + '/ping', timeout=2).status == 200, 40, 0.5, 'ping')
        con = db()
        TOKEN = con.execute("SELECT v FROM app_settings WHERE k='sync_token'").fetchone()[0]
        con.close()
        print('  token loaded len=%d' % len(TOKEN))

        print('== 1. startup patrol: deadline/case_missing/evidence_unanalyzed ==')
        pats = wait_until(lambda: (lambda j: j if any(p['patrol_type'] == 'deadline' for p in j.get('patrols', [])) and
                                   any(p['patrol_type'] == 'case_missing' for p in j.get('patrols', [])) and
                                   any(p['patrol_type'] == 'evidence_unanalyzed' for p in j.get('patrols', [])) else None)
                                   (http('GET', '/agent/patrols?case_id=' + CASE_ID)[1]), 20, 0.3, 'startup patrol')
        types = sorted(p['patrol_type'] for p in pats['patrols'])
        print('  patrols:', types)
        st, sug = http('GET', '/agent/suggestions?case_id=' + CASE_ID + '&limit=100')
        sug_types = sorted(s['type'] for s in sug.get('suggestions', []))
        print('  suggestions:', sug_types)
        for t in ('deadline_near', 'case_missing', 'evidence_unanalyzed'):
            assert t in sug_types, 'missing suggestion type %s' % t
        assert any(dl_id in s['content'] and due in s['content'] for s in sug['suggestions'] if s['type'] == 'deadline_near')
        dl_sug = [s for s in sug['suggestions'] if s['type'] == 'deadline_near' and dl_id in s['content']]
        assert len(dl_sug) == 1, dl_sug
        n_before = len(sug['suggestions'])
        time.sleep(3.2)  # > 2 patrol intervals
        st, sug2 = http('GET', '/agent/suggestions?case_id=' + CASE_ID + '&limit=100')
        assert len(sug2['suggestions']) == n_before, (n_before, len(sug2['suggestions']))
        print('  dedupe ok (no new suggestions after extra patrol cycles): %d' % n_before)
        con = db()
        a = con.execute("SELECT COUNT(*) FROM audit_events WHERE action='PATROL_RUN'").fetchone()[0]
        con.close()
        assert a > 0
        print('  PATROL_RUN audit count=%d' % a)

        print('== 2. event consumer advances offset and auto-creates run ==')
        st, off0 = http('GET', '/agent/events/offset?consumer=orchestrator')
        print('  offset before:', off0)
        annot = {'case_id': CASE_ID, 'kind': 'footprint', 'label': 'swarm event footprint', 'x': 1.2, 'y': 2.3, 'z': 0.1,
                 'uid': 'ann_swarm_' + TS}
        st, ar = http('POST', '/scene/annotation', annot)
        print('  POST /scene/annotation ->', st, ar.get('ok'))
        assert st == 200 and ar.get('ok'), ar
        off1 = wait_until(lambda: (lambda o: o if o['seq'] > off0['seq'] else None)
                          (http('GET', '/agent/events/offset?consumer=orchestrator')[1]), 20, 0.3, 'event offset advance')
        print('  offset after:', off1)
        ev_run = wait_until(lambda: (lambda runs: next((r for r in runs if r['trigger'].startswith('event:') and r['status'] in ('done', 'failed')), None))
                            (http('GET', '/agent/runs?case_id=' + CASE_ID + '&limit=30')[1].get('runs', [])), 30, 0.4, 'event DAG run')
        print('  event run:', ev_run['run_id'], ev_run['trigger'], ev_run['status'], 'steps=%d' % len(ev_run.get('steps', [])))
        assert ev_run['status'] == 'done', ev_run
        assert ev_run['trigger'] == 'event:scene.annotation'
        assert len(ev_run['steps']) >= 1

        print('== 3. trigger_key idempotency ==')
        body = {'case_id': CASE_ID, 'agents': ['deadline'], 'reason': 'idem test',
                'trigger': 'test_idem', 'key': 'idem-' + TS}
        st, r1 = http('POST', '/agent/run', body)
        assert st == 200 and r1.get('ok') and not r1.get('idempotent'), r1
        st, r2 = http('POST', '/agent/run', body)
        assert st == 200 and r2.get('ok') and r2.get('idempotent'), r2
        assert r2['run_id'] == r1['run_id'], (r1['run_id'], r2['run_id'])
        con = db()
        cnt = con.execute("SELECT COUNT(*) FROM agent_runs WHERE trigger_key=?", (r1['trigger_key'],)).fetchone()[0]
        con.close()
        assert cnt == 1
        print('  idempotent ok run_id=%s status=%s' % (r1['run_id'], r2['status']))

        print('== 4. cancel a running DAG run ==')
        cbody = {'case_id': CASE_ID,
                 'agents': ['intake', 'filing', 'scene', 'portrait', 'evidence', 'deadline', 'document', 'dossier'],
                 'reason': 'cancel test', 'trigger': 'test_cancel', 'key': 'cancel-' + TS, 'budget_ms': 120000}
        holder = {}
        def run_long():
            try:
                holder['resp'] = http('POST', '/agent/run', cbody, timeout=120)
            except Exception as e:
                holder['err'] = repr(e)
        th = threading.Thread(target=run_long)
        th.start()
        running = wait_until(lambda: (lambda runs: next((r for r in runs if r['trigger'] == 'test_cancel' and r['status'] in ('running', 'done', 'failed')), None))
                             (http('GET', '/agent/runs?case_id=' + CASE_ID + '&limit=20')[1].get('runs', [])), 10, 0.08, 'cancel target run')
        rid_cancel = running['run_id']
        cancel_ok = False
        if running['status'] == 'running':
            st, cr = http('POST', '/agent/run/cancel', {'run_id': rid_cancel})
            print('  cancel response:', st, cr)
            assert st == 200 and cr.get('ok') and cr.get('canceled'), cr
            cancel_ok = True
        th.join(timeout=60)
        assert not th.is_alive(), 'run thread stuck'
        if 'err' in holder:
            raise AssertionError(holder['err'])
        st, rr = holder.get('resp', (0, {}))
        assert cancel_ok, 'run finished before cancel could be issued (test hook not effective?)'
        final = http('GET', '/agent/runs?case_id=' + CASE_ID + '&limit=20')[1]
        crun = next(r for r in final['runs'] if r['run_id'] == rid_cancel)
        print('  canceled run final status=%s steps=%d (%s)' % (crun['status'], len(crun['steps']),
              ','.join(s['status'] for s in crun['steps'])))
        assert crun['status'] == 'canceled', crun
        done_steps = [s for s in crun['steps'] if s['status'] == 'done']
        assert len(crun['steps']) < 8 or any(s['status'] != 'done' for s in crun['steps']), crun['steps']

        print('== 4b. same-case concurrency: second run queued then dispatched ==')
        qa = {'case_id': CASE_ID,
              'agents': ['intake', 'filing', 'scene', 'evidence', 'deadline', 'document'],
              'reason': 'queue blocker', 'trigger': 'test_queue_a', 'key': 'queue-a-' + TS, 'budget_ms': 120000}
        qb = {'case_id': CASE_ID, 'agents': ['deadline'], 'reason': 'queue waiter',
              'trigger': 'test_queue_b', 'key': 'queue-b-' + TS, 'budget_ms': 120000}
        holder2 = {}
        def run_a():
            holder2['resp'] = http('POST', '/agent/run', qa, timeout=120)
        tha = threading.Thread(target=run_a)
        tha.start()
        wait_until(lambda: (lambda runs: next((r for r in runs if r['trigger'] == 'test_queue_a' and r['status'] == 'running'), None))
                   (http('GET', '/agent/runs?case_id=' + CASE_ID + '&limit=20')[1].get('runs', [])), 10, 0.08, 'queue blocker running')
        st, qbr = http('POST', '/agent/run', qb)
        print('  queued submit:', {k: qbr.get(k) for k in ('ok', 'run_id', 'status', 'queued')})
        assert st == 200 and qbr.get('ok') and qbr.get('status') == 'queued' and qbr.get('queued'), qbr
        rid_b = qbr['run_id']
        tha.join(timeout=60)
        assert not tha.is_alive() and holder2.get('resp', (0, {}))[1].get('status') == 'done', holder2
        qdone = wait_until(lambda: (lambda runs: next((r for r in runs if r['run_id'] == rid_b and r['status'] == 'done'), None))
                           (http('GET', '/agent/runs?case_id=' + CASE_ID + '&limit=20')[1].get('runs', [])), 20, 0.3, 'queued run dispatched')
        print('  queued run dispatched -> done:', qdone['run_id'], 'steps=%d' % len(qdone['steps']))
        assert qdone['steps'] and qdone['steps'][0]['status'] == 'done'

        print('== 5. health circuit breaker (3 consecutive failures -> open) ==')
        for i in range(3):
            st, hr = http('POST', '/agent/run', {'case_id': CASE_ID, 'agents': [health_code],
                                                 'reason': 'health fail %d' % i, 'trigger': 'health_test',
                                                 'key': 'health-fail-%d-%s' % (i, TS)})
            assert st == 200 and hr.get('status') == 'failed', hr
            assert hr['steps'][0]['status'] == 'failed', hr['steps']
        st, h4 = http('POST', '/agent/run', {'case_id': CASE_ID, 'agents': [health_code],
                                             'reason': 'health open', 'trigger': 'health_test',
                                             'key': 'health-open-%s' % TS})
        assert st == 200 and h4.get('status') == 'failed', h4
        print('  4th step:', h4['steps'][0]['status'], h4['steps'][0]['error'])
        assert h4['steps'][0]['status'] == 'skipped' and 'circuit_open_until' in h4['steps'][0]['error'], h4['steps']
        st, hj = http('GET', '/agent/health')
        assert st == 200 and hj.get('ok')
        hrow = next((x for x in hj['health'] if x['agent_code'] == health_code), None)
        print('  health row:', hrow)
        assert hrow and hrow['fails'] == 3 and hrow['circuit_open'] and hrow['open_until'], hrow

        print('== 6. daily budget limit (per case/agent/day) ==')
        win = datetime.datetime.now().strftime('%Y-%m-%d')
        con = db()
        con.execute("INSERT INTO agent_budget(case_id,agent_code,window,used) VALUES(?,?,?,200) "
                    "ON CONFLICT(case_id,agent_code,window) DO UPDATE SET used=200", (CASE_ID, 'deadline', win))
        con.commit(); con.close()
        st, br = http('POST', '/agent/run', {'case_id': CASE_ID, 'agents': ['deadline'],
                                             'reason': 'budget test', 'trigger': 'budget_test',
                                             'key': 'budget-' + TS})
        print('  budget run:', br.get('status'), br.get('steps')[0].get('status'), br.get('steps')[0].get('error'))
        assert st == 200 and br['steps'][0]['status'] == 'skipped' and 'budget_exceeded' in br['steps'][0]['error'], br

        print('== 7. /agent/tick uses DAG and is idempotent ==')
        st, t1 = http('GET', '/agent/tick')
        print('  tick1:', {k: t1.get(k) for k in ('ok', 'case_id', 'run_id', 'status', 'idempotent', 'orchestrated')})
        assert st == 200 and t1.get('ok') and t1.get('run_id') and t1.get('status') == 'done', t1
        st, t2 = http('GET', '/agent/tick')
        print('  tick2:', {k: t2.get(k) for k in ('ok', 'case_id', 'run_id', 'status', 'idempotent', 'orchestrated')})
        assert st == 200 and t2.get('run_id') == t1['run_id'] and t2.get('idempotent'), t2

        print('== 8. data_cmds actions via CDP WebView2 bridge ==')
        import websocket
        tgt = wait_until(lambda: next((t for t in cdp_targets() if t.get('type') == 'page'), None), 20, 0.5, 'cdp page')
        ws = websocket.create_connection(tgt['webSocketDebuggerUrl'], timeout=20)
        mid = [0]
        def ccall(method, params):
            mid[0] += 1
            ws.send(json.dumps({'id': mid[0], 'method': method, 'params': params or {}}))
            while True:
                m = json.loads(ws.recv())
                if m.get('id') == mid[0]:
                    if 'error' in m:
                        raise RuntimeError(str(m['error']))
                    return m.get('result', {})
        class C:
            def call(self, method, params):
                return ccall(method, params)
        c = C()
        ccall('Runtime.enable', {})
        w = wait_until(lambda: (lambda ok: ok if ok else None)
                       (cdp_eval(c, "typeof bridge !== 'undefined' && typeof bridge.call === 'function'")), 15, 0.4, 'bridge ready')
        lg = cdp_eval(c, "(async()=>await bridge.call('login','admin','Admin@123456'))()")
        print('  UI bridge login:', lg)
        assert lg == 'ok', lg
        ar = cdp_action(c, 'agent.runs', {'case_id': CASE_ID, 'limit': 5})
        print('  action agent.runs ok=%s count=%s' % (ar.get('ok'), ar.get('count')))
        assert ar.get('ok') and ar.get('count', 0) >= 1, ar
        ac = cdp_action(c, 'agent.run.cancel', {'run_id': t1['run_id']})
        print('  action agent.run.cancel ->', {k: ac.get(k) for k in ('ok', 'found', 'canceled', 'status')})
        assert ac.get('ok') and ac.get('found') and not ac.get('canceled'), ac
        ws.close()

        print('== 9. audit entries / evidence of scheduler actions ==')
        con = db()
        acts = {r[0]: r[1] for r in con.execute("SELECT action,COUNT(*) FROM audit_events WHERE action IN "
                "('PATROL_RUN','DAG_RUN_STARTED','DAG_RUN_FINISHED','DAG_RUN_CANCELED','AGENT_STEP_SKIPPED') GROUP BY action")}
        con.close()
        print('  audit:', acts)
        for k in ('PATROL_RUN', 'DAG_RUN_STARTED', 'DAG_RUN_FINISHED', 'DAG_RUN_CANCELED', 'AGENT_STEP_SKIPPED'):
            assert acts.get(k, 0) > 0, (k, acts)
        print('ALL SWARM TESTS PASSED')
        return proc.pid
    finally:
        try:
            if TOKEN:
                cleanup(CASE_ID, health_code)
                print('cleanup done for', CASE_ID)
        except Exception as e:
            print('cleanup error:', e)

def cdp_eval(c, expr):
    r = c.call('Runtime.evaluate', {'expression': expr, 'returnByValue': True, 'awaitPromise': True})
    if 'exceptionDetails' in r:
        return None
    return r.get('result', {}).get('value')

if __name__ == '__main__':
    pid = main()
    print('app pid:', pid)

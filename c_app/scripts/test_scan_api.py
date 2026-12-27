# -*- coding: utf-8 -*-
import json, hashlib, urllib.request, urllib.error, os, time, sys

BASE = 'http://127.0.0.1:8767'
FIX = os.path.join('scripts', 'fixtures_tmp')

def req(method, path, body=None, headers=None, raw=False):
    h = {'Content-Type': 'application/json'}
    if headers:
        h.update(headers)
    if raw:
        data = body if body is not None else b''
    else:
        data = json.dumps(body).encode('utf-8') if body is not None else (b'' if method == 'POST' else None)
    r = urllib.request.Request(BASE + path, data=data, headers=h, method=method)
    try:
        with urllib.request.urlopen(r, timeout=180) as resp:
            b = resp.read()
            return resp.status, json.loads(b.decode('utf-8')) if b else {}
    except urllib.error.HTTPError as e:
        b = e.read()
        try:
            return e.code, json.loads(b.decode('utf-8'))
        except Exception:
            return e.code, b.decode('utf-8', 'replace')

def upload(dev_token, session_id, path, frag_id=None, chunk_size=65536, bad_sha=False, reuse_test=False):
    data = open(path, 'rb').read()
    sha = hashlib.sha256(data).hexdigest()
    if bad_sha:
        sha = '0' * 64
    hdr = {'X-Device-Token': dev_token} if dev_token else {}
    body = {'session_id': session_id, 'name': os.path.basename(path), 'bytes': len(data),
            'sha256': sha, 'chunk_size': chunk_size, 'meta': {'device': 'test'}}
    if frag_id:
        body['fragment_id'] = frag_id
    st, r = req('POST', '/scan/fragment_begin', body, hdr)
    print('  begin', st, {k: r.get(k) for k in ('ok', 'upload_id', 'chunk_size', 'chunks_total', 'received', 'code', 'message')})
    assert st == 200 and r['ok'], r
    uid = r['upload_id']; cs = r['chunk_size']; total = r['chunks_total']
    for i in range(total):
        piece = data[i * cs:(i + 1) * cs]
        st, rr = req('POST', '/scan/chunk?upload_id=%s&index=%d' % (uid, i), piece,
                     dict(hdr, **{'Content-Type': 'application/octet-stream'}), raw=True)
        if i == 0:
            print('  chunk0', st, rr)
            if reuse_test:
                rbody = dict(body)
                rbody['fragment_id'] = uid
                st2, r2 = req('POST', '/scan/fragment_begin', rbody, hdr)
                print('  reuse begin', st2, {k: r2.get(k) for k in ('ok', 'upload_id', 'received', 'reused', 'code', 'message')})
                assert st2 == 200 and r2.get('reused') and 0 in r2.get('received', []), r2
        assert st == 200 and rr.get('ok'), (st, rr)
    st, fin = req('POST', '/scan/fragment_finish', {'upload_id': uid}, hdr)
    print('  finish', st, {k: fin.get(k) for k in ('ok', 'status', 'kind', 'merge_queued', 'code', 'message')})
    return st, fin, uid, data, sha

def main():
    print('== create 404 ==')
    st, r = req('POST', '/scan/session/create', {'case_id': 'no_such_case_xyz'})
    print(st, r); assert st == 404

    print('== create ==')
    st, r = req('POST', '/scan/session/create', {'case_id': 'case_demo_1', 'title': 'api-test-session', 'anchors': []})
    print(st, r)
    assert st == 201 and r['ok'] and len(r['join_code']) == 6 and r['chunk_size'] == 4194304 and r['max_fragment_mb'] == 256
    sid = r['session_id']; jc = r['join_code']

    print('== bad join ==')
    st, r = req('POST', '/scan/session/join', {'join_code': 'ZZZZZZ', 'device_name': 'bad'})
    print(st, r); assert st in (400, 401)

    print('== join A/B ==')
    st, ja = req('POST', '/scan/session/join', {'join_code': jc, 'device_name': '设备A', 'caps': {'platform': 'harmony'}})
    print(st, {k: ja.get(k) for k in ('ok', 'device_id', 'slice_label', 'session_rev', 'upload')})
    assert st == 200 and len(ja['device_token']) == 32 and ja['slice_label'] == '区域1'
    st, jb = req('POST', '/scan/session/join', {'join_code': jc.lower(), 'device_name': '设备B'})
    print(st, {k: jb.get(k) for k in ('ok', 'device_id', 'slice_label')})
    assert st == 200 and jb['slice_label'] == '区域2'
    ta, tb = ja['device_token'], jb['device_token']

    print('== heartbeat ==')
    st, r = req('POST', '/scan/session/heartbeat', {'session_id': sid, 'progress': {'pct': 12}, 'qc': {'ok': True}},
                {'X-Device-Token': ta})
    print(st, {k: r.get(k) for k in ('ok', 'merge_status', 'session_rev')}, 'participants', len(r.get('participants', [])))
    assert st == 200 and len(r['participants']) == 2 and r['participants'][0]['progress']['pct'] == 12

    print('== upload a (small chunks, reuse begin test) ==')
    a_path = os.path.join(FIX, 'scan_fusion_a.ply')
    b_path = os.path.join(FIX, 'scan_fusion_b.ply')
    st, fin, uid_a, data_a, sha_a = upload(ta, sid, a_path, chunk_size=32768, reuse_test=True)
    assert st == 200 and fin['status'] == 'verified'

    print('== upload b ==')
    st, fin, uid_b, data_b, sha_b = upload(tb, sid, b_path, chunk_size=65536)
    assert st == 200 and fin['status'] == 'verified'

    print('== bad sha finish reject ==')
    st, br = req('POST', '/scan/fragment_begin',
                 {'session_id': sid, 'name': 'bad.ply', 'bytes': len(data_a), 'sha256': '1' * 64,
                  'chunk_size': 65536, 'meta': {}}, {'X-Device-Token': ta})
    print('  bad begin', st, {k: br.get(k) for k in ('ok', 'upload_id', 'chunks_total')})
    assert st == 200
    buid = br['upload_id']; bcs = br['chunk_size']; btot = br['chunks_total']
    # index out of range test while uploading
    st, oor = req('POST', '/scan/chunk?upload_id=%s&index=%d' % (buid, btot), b'x',
                  {'X-Device-Token': ta, 'Content-Type': 'application/octet-stream'}, raw=True)
    print('  out-of-range chunk', st, oor); assert st == 416
    for i in range(btot):
        piece = data_a[i * bcs:(i + 1) * bcs]
        st, rr = req('POST', '/scan/chunk?upload_id=%s&index=%d' % (buid, i), piece,
                     {'X-Device-Token': ta, 'Content-Type': 'application/octet-stream'}, raw=True)
        assert st == 200 and rr.get('ok'), (st, rr)
    st, bfin = req('POST', '/scan/fragment_finish', {'upload_id': buid}, {'X-Device-Token': ta})
    print('  bad finish', st, bfin); assert st == 400 and not bfin.get('ok')

    print('== different sha same fragment_id 409 ==')
    # reuse uid_b (verified) with different sha -> 409
    st, r = req('POST', '/scan/fragment_begin',
                {'session_id': sid, 'fragment_id': uid_b, 'name': 'x.ply', 'bytes': len(data_a),
                 'sha256': sha_a, 'meta': {}}, {'X-Device-Token': tb})
    print('  conflict', st, r); assert st == 409

    print('== status before merge ==')
    st, r = req('GET', '/scan/session/status?session_id=%s' % sid)
    print(st, 'session status=', r['session']['status'], 'frags=',
          [(f['id'], f['status'], f['bytes'], f['received_count'], f['chunks_total']) for f in r['fragments']])
    assert st == 200 and len(r['fragments']) == 3

    print('== merge ==')
    t0 = time.time()
    st, mr = req('POST', '/scan/session/merge', {'session_id': sid})
    print('merge', st, 'elapsed %.2fs' % (time.time() - t0))
    print(json.dumps(mr, ensure_ascii=False, indent=1)[:1600])
    assert st == 200 and mr.get('ok') and mr['merged_points'] > 0
    assert mr.get('conflicts') == 0, mr
    assert os.path.exists(mr['result_path']), mr['result_path']
    print('result file size', os.path.getsize(mr['result_path']))
    fr_by_id = {f['id']: f for f in mr['fragments']}
    print('uid_a', fr_by_id[uid_a])
    print('uid_b', fr_by_id[uid_b])
    assert fr_by_id[uid_a]['status'] == 'aligned' and fr_by_id[uid_b]['status'] == 'merged'

    print('== status after merge ==')
    st, r = req('GET', '/scan/session/status?session_id=%s' % sid)
    print(st, r['session']['status'], 'merge_rev', r['session']['merge_rev'], 'result ok', r['session']['result'].get('ok'))
    for f in r['fragments']:
        print('  ', f['id'], f['status'], 'report keys', list((f.get('report') or {}).keys())[:6], 'metrics', f.get('metrics'))
    assert r['session']['status'] == 'done' and r['session']['merge_rev'] == 1
    for f in r['fragments']:
        assert 'token' not in json.dumps(f)

    print('== sessions list ==')
    st, r = req('GET', '/scan/sessions?case_id=case_demo_1')
    found = [s for s in r['sessions'] if s['id'] == sid]
    print(st, 'count', len(r['sessions']), 'found', found[:1])
    assert st == 200 and found and found[0]['status'] == 'done'

    with open(os.path.join(FIX, '_state.json'), 'w', encoding='utf-8') as f:
        json.dump({'sid': sid, 'uid_a': uid_a, 'uid_b': uid_b, 'buid': buid, 'tokens': [ta, tb], 'jc': jc}, f)
    print('ALL BASIC TESTS PASSED', sid, jc)

if __name__ == '__main__':
    main()

#!/usr/bin/env python3
"""通用 photo3dgs 重建冒烟测试脚本（双用途：直接调用 Python 管线，或调用后端 HTTP 动作）。

示例：
  1) 直接跑 Python 管线（需要带 torch+gsplat 的 python 运行本脚本）：
     python test_photo3d_recon.py --mode cli --python <venv_python> \
         --photos-dir <照片目录> --output-dir <输出目录> --quality fast \
         --colmap-exe <colmap.exe> [--use-video-frames] [--target-ply <扫描.ply>] [--timeout 2400]
  2) 调桌面 API 真实训练（默认测试后自动删除任务/模型/世界）：
     python test_photo3d_recon.py --mode api --case-id case_demo_1 --photos-dir <照片目录> \
         --quality fast [--reuse-images-dir ...] [--reuse-sparse-dir ...] [--reuse-train-dir ...]
  3) 调鸿蒙后端验证远程协同（mode=remote + method=photo3dgs）：
     python test_photo3d_recon.py --mode remote --api-url http://<鸿蒙IP>:8766 \
         --case-id case_demo_1 --photos-json <照片清单.json> ...
"""
import argparse, json, os, sqlite3, subprocess, sys, time, urllib.request


def read_token(args):
    if args.token:
        return args.token
    db = args.db or os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'data', 'xizhao.db')
    if os.path.exists(db):
        try:
            c = sqlite3.connect(db)
            r = c.execute("SELECT v FROM app_settings WHERE k='sync_token'").fetchone()
            if r and r[0]:
                return r[0]
        except Exception:
            pass
    return ''


def api_call(base, token, name, args, timeout=60):
    req = urllib.request.Request(base.rstrip('/') + '/data/action',
                                 data=json.dumps({'name': name, 'args': args}, ensure_ascii=False).encode('utf-8'),
                                 headers={'Content-Type': 'application/json', 'X-Sync-Token': token})
    return json.loads(urllib.request.urlopen(req, timeout=timeout).read().decode('utf-8'))


def load_photos(photos_dir, photos_json):
    items = []
    if photos_dir:
        if not os.path.isdir(photos_dir):
            raise SystemExit('照片目录不存在：' + photos_dir)
        for fn in sorted(os.listdir(photos_dir)):
            if fn.lower().rsplit('.', 1)[-1] in ('jpg', 'jpeg', 'png', 'webp', 'bmp'):
                items.append({'name': fn, 'path': os.path.abspath(os.path.join(photos_dir, fn))})
    if photos_json:
        data = json.load(open(photos_json, encoding='utf-8'))
        if isinstance(data, dict):
            data = data.get('photos') or []
        items.extend(data)
    return items


def mode_cli(args):
    script = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'photo3d_recon.py')
    py = args.python or sys.executable
    output_dir = args.output_dir or os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', 'data', 'photo3d', 'smoke_out'))
    cmd = [py, script, '--photos-dir', args.photos_dir or '', '--output-dir', output_dir,
           '--quality', args.quality, '--timeout-s', str(args.timeout)]
    if args.photos_json:
        cmd += ['--photos-json', args.photos_json]
    if args.steps > 0:
        cmd += ['--steps', str(args.steps)]
    if args.colmap_exe:
        cmd += ['--colmap-exe', args.colmap_exe]
    if args.target_ply:
        cmd += ['--target-ply', args.target_ply]
    if args.target_model_id:
        cmd += ['--target-model-id', args.target_model_id]
    if args.use_video_frames:
        cmd += ['--use-video-frames']
    if args.reuse_images_dir:
        cmd += ['--reuse-images-dir', args.reuse_images_dir]
    if args.reuse_sparse_dir:
        cmd += ['--reuse-sparse-dir', args.reuse_sparse_dir]
    if args.reuse_train_dir:
        cmd += ['--reuse-train-dir', args.reuse_train_dir]
    print('[cli]', ' '.join(cmd), flush=True)
    t0 = time.time()
    rc = subprocess.call(cmd)
    res_path = os.path.join(output_dir, 'result.json')
    ok = False
    if os.path.exists(res_path):
        try:
            r = json.load(open(res_path, encoding='utf-8'))
            ok = bool(r.get('ok'))
            print('[cli] result:', json.dumps({k: r.get(k) for k in ('ok', 'error', 'ply_path', 'model', 'stats', 'alignment')}, ensure_ascii=False)[:1600], flush=True)
        except Exception as e:
            print('[cli] 读取 result.json 失败：', e, flush=True)
    print('[cli] exit=%s ok=%s elapsed=%.1fs output=%s' % (rc, ok, time.time() - t0, output_dir), flush=True)
    return 0 if (rc == 0 and ok) else 1


def mode_api(args):
    base = args.api_url
    tok = read_token(args)
    if not tok:
        raise SystemExit('缺少 X-Sync-Token（用 --token 或 --db 指定含 app_settings 的数据库）')
    eng = api_call(base, tok, 'scene.photo3d.engines', {'case_id': args.case_id})
    print('[api] platform=%s train_available=%s peer=%s' % (
        eng.get('platform'), (eng.get('local') or {}).get('train_available'),
        ((eng.get('remote') or {}).get('peer_url'))), flush=True)
    if not os.path.isdir(args.photos_dir or '') and not args.photos_json:
        raise SystemExit('请提供 --photos-dir 或 --photos-json')
    payload = {'case_id': args.case_id, 'quality': args.quality,
               'apply': 1 if args.apply_world else 0, 'create_world': 1 if args.apply_world else 0,
               'timeout_s': args.timeout, 'title': args.title or '照片3DGS通用管线测试'}
    if args.photos_dir:
        payload['photos_dir'] = os.path.abspath(args.photos_dir)
    if args.photos_json:
        items = load_photos(None, args.photos_json)
        payload['photos'] = items
    if args.use_video_frames:
        payload['use_video_frames'] = 1
    if args.steps > 0:
        payload['steps'] = args.steps
    if args.target_ply:
        payload['target_ply'] = args.target_ply
    if args.target_model_id:
        payload['target_model_id'] = args.target_model_id
    if args.reuse_images_dir:
        payload['reuse_images_dir'] = args.reuse_images_dir
    if args.reuse_sparse_dir:
        payload['reuse_sparse_dir'] = args.reuse_sparse_dir
    if args.reuse_train_dir:
        payload['reuse_train_dir'] = args.reuse_train_dir
    if args.remote:
        # 鸿蒙端远程协同入口：reconstruct mode=remote + method=photo3dgs
        payload['mode'] = 'remote'
        payload['engine'] = 'photo3dgs'
        payload['method'] = 'photo3dgs'
        if args.desktop_url:
            payload['desktop_url'] = args.desktop_url
        r = api_call(base, tok, 'scene.photo3d.reconstruct', payload)
    else:
        r = api_call(base, tok, 'scene.photo3d.train', payload)
    print('[api] submit:', json.dumps(r, ensure_ascii=False)[:400], flush=True)
    if not r.get('job_id'):
        return 1
    jid = r['job_id']
    s = None
    last = ''
    t0 = time.time()
    while time.time() - t0 < args.wait_limit:
        s = api_call(base, tok, 'scene.photo3d.job_status', {'job_id': jid})
        line = '%s/%s/%s %s' % (s.get('status'), s.get('stage'), s.get('progress'), (s.get('message') or '')[:100])
        if line != last:
            print('[api]', line, flush=True)
            last = line
        if s.get('status') in ('done', 'failed', 'cancelled'):
            break
        time.sleep(1.0)
    ok = bool(s and s.get('status') == 'done')
    res = (s or {}).get('result') or {}
    print('[api] final status=%s model=%s world=%s remote_job=%s elapsed=%.1fs' % (
        (s or {}).get('status'), res.get('model_id'), res.get('applied_world_id'),
        ((res.get('remote') or {}).get('remote_job_id')), time.time() - t0), flush=True)
    if not args.keep and jid:
        try:
            d = api_call(base, tok, 'scene.photo3d.delete', {'job_id': jid})
            print('[api] cleanup local job:', json.dumps(d, ensure_ascii=False)[:200], flush=True)
            rj = (res.get('remote') or {}).get('remote_job_id')
            if rj and args.desktop_url:
                d2 = api_call(args.desktop_url, tok, 'scene.photo3d.delete', {'job_id': rj})
                print('[api] cleanup desktop job:', json.dumps(d2, ensure_ascii=False)[:200], flush=True)
        except Exception as e:
            print('[api] cleanup warning:', e, flush=True)
    return 0 if ok else 1


def main():
    ap = argparse.ArgumentParser(description='通用 photo3dgs 重建测试脚本')
    ap.add_argument('--mode', choices=['cli', 'api', 'remote'], default='cli')
    ap.add_argument('--api-url', default='http://127.0.0.1:8766')
    ap.add_argument('--desktop-url', default='')
    ap.add_argument('--token', default='')
    ap.add_argument('--db', default='')
    ap.add_argument('--case-id', default='case_demo_1')
    ap.add_argument('--photos-dir', default='')
    ap.add_argument('--photos-json', default='')
    ap.add_argument('--output-dir', default='')
    ap.add_argument('--python', default='')
    ap.add_argument('--colmap-exe', default='')
    ap.add_argument('--quality', default='fast', choices=['fast', 'standard', 'high'])
    ap.add_argument('--steps', type=int, default=0)
    ap.add_argument('--timeout', type=int, default=2400)
    ap.add_argument('--wait-limit', type=int, default=7200)
    ap.add_argument('--use-video-frames', action='store_true')
    ap.add_argument('--target-ply', default='')
    ap.add_argument('--target-model-id', default='')
    ap.add_argument('--reuse-images-dir', default='')
    ap.add_argument('--reuse-sparse-dir', default='')
    ap.add_argument('--reuse-train-dir', default='')
    ap.add_argument('--apply-world', action='store_true')
    ap.add_argument('--keep', action='store_true')
    ap.add_argument('--title', default='')
    ap.add_argument('--remote', action='store_true', help='api 模式下调用 scene.photo3d.reconstruct mode=remote method=photo3dgs')
    args = ap.parse_args()
    if args.mode == 'cli':
        sys.exit(mode_cli(args))
    if args.mode == 'remote':
        args.remote = True
    sys.exit(mode_api(args))


if __name__ == '__main__':
    main()

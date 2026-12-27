#!/usr/bin/env python3
"""犀照 · 通用多角度照片 → 真实 3D 房间 / 场景 重建管线（产品级，不绑定具体案件或路径）。

流程：整理照片/可选取视频抽帧 → COLMAP SfM（SIFT 特征/穷举匹配/增量 mapper/PINHOLE）
      → gsplat 3DGS 训练（MCMC，6GB 显存安全，支持断点/超时/取消）
      → 对齐导出（有 target_ply：24 旋转候选+ICP 对齐案件 3DGS 扫描；无 target：Y-up 地面归一化 + 自动尺度估计）
      → 输出 photo_3dgs.ply + alignment_report.json + result.json（进度写 progress.json）。

常用参数：
  python photo3d_recon.py --case-id <案件> --photos-dir <照片目录> --output-dir <输出目录>
         [--photos-json <清单JSON>] [--quality fast|standard|high]
         [--target-ply <案件3DGS扫描.ply>] [--target-model-id <模型id>]
         [--use-video-frames] [--steps N] [--width W] [--height H] [--cap-max N] [--max-images N]
         [--colmap-exe <colmap.exe>] [--timeout-s 秒] [--resume]
         [--reuse-sparse-dir <已有COLMAP TXT>] [--reuse-train-dir <已有训练目录>] [--reuse-images-dir <已有图片目录>]
         [--progress-file ...] [--result-file ...] [--cancel-file ...]
运行解释器需安装 torch+gsplat（桌面训练节点 venv）；COLMAP 用 --colmap-exe/环境变量/PATH 指定。
"""
import argparse, json, os, sys, time, subprocess, threading, traceback

HERE = os.path.dirname(os.path.abspath(__file__))
LIB = os.path.join(HERE, 'photo3d_recon_lib')
if LIB not in sys.path:
    sys.path.insert(0, LIB)

QUALITY = {
    'fast':     {'steps': 6000,  'width': 960,  'height': 720,  'cap_max': 200000, 'refine_stop': 5000,  'refine_start': 300, 'max_images': 120, 'max_side': 1600},
    'standard': {'steps': 18000, 'width': 1280, 'height': 960,  'cap_max': 450000, 'refine_stop': 15000, 'refine_start': 500, 'max_images': 180, 'max_side': 1600},
    'high':     {'steps': 30000, 'width': 1440, 'height': 1080, 'cap_max': 500000, 'refine_stop': 24000, 'refine_start': 500, 'max_images': 240, 'max_side': 1600},
}


class AbortError(Exception):
    def __init__(self, reason, message, code=2):
        super().__init__(message)
        self.reason = reason
        self.code = code


def main():
    ap = argparse.ArgumentParser(description='通用照片 3DGS 重建管线')
    ap.add_argument('--case-id', '--case_id', dest='case_id', default='')
    ap.add_argument('--photos-dir', '--photos_dir', dest='photos_dir', default='')
    ap.add_argument('--photos-json', '--photos_json', '--manifest', dest='manifest', default='')
    ap.add_argument('--output-dir', '--output_dir', dest='output_dir', required=True)
    ap.add_argument('--quality', default='standard', choices=['fast', 'standard', 'high'])
    ap.add_argument('--target-ply', '--target_ply', dest='target_ply', default='')
    ap.add_argument('--target-model-id', '--target_model_id', dest='target_model_id', default='')
    ap.add_argument('--use-video-frames', '--use_video_frames', dest='use_video_frames', action='store_true')
    ap.add_argument('--frames-per-video', type=int, default=5)
    ap.add_argument('--max-side', type=int, default=0, help='输入图片最长边（0=按质量档）')
    ap.add_argument('--max-images', type=int, default=0, help='视角数上限（0=按质量档）')
    ap.add_argument('--steps', type=int, default=0)
    ap.add_argument('--width', type=int, default=0)
    ap.add_argument('--height', type=int, default=0)
    ap.add_argument('--cap-max', '--cap_max', dest='cap_max', type=int, default=0)
    ap.add_argument('--refine-stop', type=int, default=0)
    ap.add_argument('--colmap-exe', '--colmap_exe', dest='colmap_exe', default='')
    ap.add_argument('--venv-python', '--venv_python', dest='venv_python', default='')
    ap.add_argument('--assumed-height-m', type=float, default=2.6)
    ap.add_argument('--timeout-s', '--timeout_s', dest='timeout_s', type=float, default=0.0)
    ap.add_argument('--resume', action='store_true')
    ap.add_argument('--reuse-sparse-dir', dest='reuse_sparse_dir', default='')
    ap.add_argument('--reuse-train-dir', dest='reuse_train_dir', default='')
    ap.add_argument('--reuse-images-dir', dest='reuse_images_dir', default='')
    ap.add_argument('--no-icp', action='store_true')
    ap.add_argument('--max-points', type=int, default=448000)
    ap.add_argument('--progress-file', dest='progress_file', default='')
    ap.add_argument('--result-file', dest='result_file', default='')
    ap.add_argument('--cancel-file', dest='cancel_file', default='')
    ap.add_argument('--keep-work', action='store_true')
    # 智能选帧 / 质量检测 / 估算 / 自动缓存复用
    ap.add_argument('--select-mode', '--select_mode', dest='select_mode', default='auto', choices=['auto', 'uniform'],
                    help='视频抽帧方式：auto=清晰度+时间覆盖+去重智能选帧，uniform=均匀抽帧')
    ap.add_argument('--min-sharpness', '--min_sharpness', dest='min_sharpness', type=float, default=20.0,
                    help='清晰度阈值（480×360 灰度 Laplacian 方差），低于视为模糊')
    ap.add_argument('--drop-low-quality', '--drop_low_quality', dest='drop_low_quality', action='store_true',
                    help='自动剔除模糊/过曝/欠曝照片（默认仅提示并记录报告）')
    ap.add_argument('--estimate-only', '--estimate_only', dest='estimate_only', action='store_true',
                    help='只做输入质量检测与耗时/显存估算，不运行 SfM/训练')
    ap.add_argument('--no-auto-reuse', '--no_auto_reuse', dest='no_auto_reuse', action='store_true',
                    help='禁用同一输出目录/同参数下的自动缓存复用')
    ap.add_argument('--operator', default='', help='操作者（写入结果与审计字段）')
    args = ap.parse_args()

    t_start = time.time()
    out_dir = os.path.abspath(args.output_dir)
    os.makedirs(out_dir, exist_ok=True)
    progress_file = args.progress_file or os.path.join(out_dir, 'progress.json')
    result_file = args.result_file or os.path.join(out_dir, 'result.json')
    cancel_file = args.cancel_file or os.path.join(out_dir, 'cancel.flag')
    work_dir = os.path.join(out_dir, 'work')
    images_dir = os.path.join(work_dir, 'images')
    log_path = os.path.join(out_dir, 'pipeline.log')
    deadline = (t_start + args.timeout_s) if args.timeout_s and args.timeout_s > 0 else None

    state = {'stage': 'init', 'progress': 0.0}
    stage_times = {}

    def log(msg):
        line = '[%s] %s' % (time.strftime('%H:%M:%S'), msg)
        print(line, flush=True)

    def write_progress(stage, progress, message):
        state['stage'] = stage
        state['progress'] = max(0.0, min(1.0, float(progress)))
        try:
            obj = {'stage': stage, 'progress': round(state['progress'], 4), 'message': message,
                   'elapsed_s': round(time.time() - t_start, 1), 'updated_at': time.time()}
            tmp = progress_file + '.tmp'
            with open(tmp, 'w', encoding='utf-8') as f:
                json.dump(obj, f, ensure_ascii=False)
            os.replace(tmp, progress_file)
        except Exception:
            pass

    def check_abort():
        if os.path.exists(cancel_file):
            raise AbortError('cancelled', '任务已取消', 2)
        if deadline and time.time() > deadline:
            raise AbortError('timeout', '任务超时（超过 %.0f 秒）' % args.timeout_s, 3)

    def write_result(obj):
        try:
            tmp = result_file + '.tmp'
            with open(tmp, 'w', encoding='utf-8') as f:
                json.dump(obj, f, ensure_ascii=False, indent=1)
            os.replace(tmp, result_file)
        except Exception as e:
            log('写结果 JSON 失败：%s' % e)

    result = None
    try:
        q = dict(QUALITY.get(args.quality, QUALITY['standard']))
        if args.steps > 0: q['steps'] = args.steps
        if args.width > 0: q['width'] = args.width
        if args.height > 0: q['height'] = args.height
        if args.cap_max > 0: q['cap_max'] = args.cap_max
        if args.refine_stop > 0: q['refine_stop'] = min(args.refine_stop, q['steps'])
        else: q['refine_stop'] = min(q['refine_stop'], q['steps'])
        if args.max_images > 0: q['max_images'] = args.max_images
        if args.max_side > 0: q['max_side'] = args.max_side
        log('===== 通用照片 3DGS 重建开始 =====')
        log('案件=%s 质量=%s 步数=%d 分辨率=%dx%d 高斯上限=%d 视角上限=%d 目标=%s' % (
            args.case_id or '(未指定)', args.quality, q['steps'], q['width'], q['height'], q['cap_max'], q['max_images'],
            args.target_ply or '(无，自动估计尺度/朝向)'))
        write_progress('init', 0.02, '初始化重建管线…')

        # ---------- 1) 整理输入图片 / 视频抽帧 + 质量检测 ----------
        t_stage = time.time()
        quality_report_path = ''
        if args.reuse_images_dir:
            images_dir = os.path.abspath(args.reuse_images_dir)
            if not os.path.isdir(images_dir):
                raise RuntimeError('复用图片目录不存在：%s' % images_dir)
            img_names = sorted([f for f in os.listdir(images_dir) if f.lower().endswith(('.jpg', '.jpeg', '.png'))])
            if len(img_names) < 3:
                raise RuntimeError('复用图片目录中图片不足 3 张')
            info = {'images': img_names, 'image_count': len(img_names), 'photo_count': len(img_names),
                    'video_count': 0, 'video_frames': 0, 'videos_used': 0, 'skipped_images': 0,
                    'reused_images': True, 'max_side': q['max_side'], 'max_images': q['max_images'],
                    'low_quality_images': [], 'dropped_low_quality': 0, 'quality_report': {}, 'estimate': {}}
            log('[整理] 复用已有图片目录：%d 张（%s）' % (len(img_names), images_dir))
        else:
            write_progress('stage', 0.04, '正在整理照片/视频抽帧并做质量检测（缩放至最长边 %d）…' % q['max_side'])
            from colmap_runner import stage_media
            info = stage_media(work_dir, images_dir, manifest_path=args.manifest, photos_dir=args.photos_dir,
                               use_video_frames=args.use_video_frames, max_side=q['max_side'],
                               max_images=q['max_images'], frames_per_video=args.frames_per_video,
                               log=log, smart=(args.select_mode == 'auto'),
                               min_sharpness=args.min_sharpness, drop_low_quality=args.drop_low_quality,
                               quality_level=args.quality)
            qr_src = os.path.join(work_dir, 'quality_report.json')
            if os.path.exists(qr_src):
                quality_report_path = os.path.join(out_dir, 'quality_report.json')
                try:
                    import shutil as _sh
                    _sh.copyfile(qr_src, quality_report_path)
                except Exception:
                    quality_report_path = qr_src
        stage_times['stage_s'] = round(time.time() - t_stage, 2)
        # 输入指纹（用于缓存复用/防重复判断）：图片名 + 文件大小
        import hashlib
        h = hashlib.sha256()
        for nm in sorted(info.get('images', [])):
            p = os.path.join(images_dir, nm)
            try:
                sz = os.path.getsize(p)
            except Exception:
                sz = 0
            h.update((nm + ':' + str(sz) + '\n').encode('utf-8'))
        input_hash = h.hexdigest()
        log('[整理] 输入指纹 %s' % input_hash[:16])

        # ---------- 1.5) 仅估算模式（不训练） ----------
        if args.estimate_only:
            est = dict(info.get('estimate') or {})
            qr = info.get('quality_report') or {}
            result = {
                'ok': True, 'estimate_only': True, 'case_id': args.case_id,
                'quality': args.quality, 'input_hash': input_hash,
                'operator': args.operator or '',
                'estimate': {
                    'views': info['image_count'],
                    'usable_views': est.get('views', info['image_count']),
                    'photo_count': info.get('photo_count', 0),
                    'video_frames': info.get('video_frames', 0),
                    'low_quality': len(info.get('low_quality_images', [])),
                    'blurry': qr.get('blurry', 0), 'overexposed': qr.get('overexposed', 0),
                    'underexposed': qr.get('underexposed', 0),
                    'unique_view_estimate': qr.get('unique_view_estimate', 0),
                    'time': est,
                    'vram_note': '6GB 显存安全：%s 档高斯上限 %d / 分辨率 %dx%d' % (
                        args.quality, q['cap_max'], q['width'], q['height']),
                },
                'quality_report': qr,
                'quality_report_path': quality_report_path,
                'params': {'quality': args.quality, 'steps': q['steps'], 'width': q['width'], 'height': q['height'],
                           'cap_max': q['cap_max'], 'max_images': q['max_images'], 'select_mode': args.select_mode},
                'stats': {'photos_input': info['image_count'], 'elapsed_ms': int((time.time() - t_start) * 1000),
                          'elapsed_s': round(time.time() - t_start, 2)},
                'output_dir': out_dir, 'elapsed_s': round(time.time() - t_start, 2),
            }
            write_result(result)
            write_progress('done', 1.0, '估算完成：%d 视角，预计 %.0fs（%s 档）' % (
                info['image_count'], float(est.get('total_s', 0) or 0), args.quality))
            log('[估算] %d 视角（低质量 %d，模糊 %d，过曝 %d），预计耗时 %.0fs' % (
                info['image_count'], len(info.get('low_quality_images', [])), qr.get('blurry', 0),
                qr.get('overexposed', 0), float(est.get('total_s', 0) or 0)))
            log('RESULT_JSON ' + result_file)
            sys.exit(0)
        check_abort()
        write_progress('stage_done', 0.12, '输入整理完成：%d 个视角（照片 %d，视频帧 %d，低质量提示 %d）' % (
            info['image_count'], info.get('photo_count', 0), info.get('video_frames', 0),
            len(info.get('low_quality_images', []) or [])))

        # ---------- 2) COLMAP SfM（同目录自动缓存复用） ----------
        colmap_exe = args.colmap_exe
        reuse_sparse_dir = args.reuse_sparse_dir
        auto_reused_sparse = False
        train_fp_file = os.path.join(out_dir, 'train', 'train_fingerprint.json')
        train_fp_params = {'quality': args.quality, 'steps': q['steps'], 'width': q['width'], 'height': q['height'],
                           'cap_max': q['cap_max'], 'refine_stop': q['refine_stop'], 'input_hash': input_hash}
        reuse_train_dir = args.reuse_train_dir
        auto_reused_train = False
        if not args.no_auto_reuse and not reuse_sparse_dir:
            cand = os.path.join(work_dir, 'sparse_txt')
            if os.path.isdir(cand) and os.path.exists(os.path.join(cand, 'images.txt')):
                try:
                    from colmap_runner import _check_sparse_matches
                    _check_sparse_matches(cand, images_dir)
                    reuse_sparse_dir = cand
                    auto_reused_sparse = True
                    log('[SfM] 检测到本任务历史稀疏模型缓存，自动复用：%s' % cand)
                except Exception as e:
                    log('[SfM] 历史稀疏缓存不可用，将重新运行 SfM：%s' % str(e)[:120])
        if not args.no_auto_reuse and not reuse_train_dir:
            cand = os.path.join(out_dir, 'train')
            if os.path.exists(os.path.join(cand, 'train_meta.json')) and os.path.exists(os.path.join(cand, 'ckpt_final.pt')):
                fp_ok = False
                try:
                    if os.path.exists(train_fp_file):
                        oldfp = json.load(open(train_fp_file, encoding='utf-8'))
                        fp_ok = (oldfp.get('input_hash') == train_fp_params['input_hash'] and
                                 oldfp.get('steps') == train_fp_params['steps'] and
                                 oldfp.get('width') == train_fp_params['width'] and
                                 oldfp.get('height') == train_fp_params['height'] and
                                 oldfp.get('cap_max') == train_fp_params['cap_max'])
                except Exception:
                    fp_ok = False
                if fp_ok:
                    reuse_train_dir = cand
                    auto_reused_train = True
                    log('[训练] 检测到同指纹历史训练缓存，自动复用：%s' % cand)
        if not reuse_sparse_dir:
            if not colmap_exe or not os.path.exists(colmap_exe):
                raise RuntimeError('未找到 COLMAP 可执行文件（请通过 --colmap-exe 或设置 photo3d_colmap 指定）')
        t_sfm = time.time()
        from colmap_runner import run_colmap
        sfm = run_colmap(work_dir, images_dir, colmap_exe,
                         progress=lambda st, p, msg: write_progress(st, p, msg),
                         cancel_check=lambda: os.path.exists(cancel_file),
                         deadline=deadline, reuse_sparse_dir=reuse_sparse_dir or None, log=log)
        sparse_txt = sfm['sparse_txt']
        sfm_elapsed = time.time() - t_sfm
        stage_times['sfm_s'] = round(sfm_elapsed, 2)
        check_abort()

        # ---------- 3) 3DGS 训练 ----------
        t_train = time.time()
        train_meta = {}
        train_elapsed = 0.0
        if reuse_train_dir:
            train_dir = os.path.abspath(reuse_train_dir)
            if not os.path.isdir(train_dir):
                raise RuntimeError('复用训练目录不存在：%s' % train_dir)
            mp = os.path.join(train_dir, 'train_meta.json')
            if os.path.exists(mp):
                try:
                    train_meta = json.load(open(mp, encoding='utf-8'))
                except Exception:
                    train_meta = {}
            log('[训练] 复用已有训练结果：%s' % train_dir)
            write_progress('train_reuse', 0.88, '复用已有 3DGS 训练结果（跳过训练）…')
        else:
            train_dir = os.path.join(out_dir, 'train')
            os.makedirs(train_dir, exist_ok=True)
            python_exe = args.venv_python or sys.executable
            trainer_py = os.path.join(LIB, 'trainer.py')
            train_prog = os.path.join(train_dir, 'train_progress.json')
            os.makedirs(train_dir, exist_ok=True)
            cmd = [python_exe, trainer_py, '--images', images_dir, '--sparse_txt', sparse_txt, '--outdir', train_dir,
                   '--steps', str(q['steps']), '--width', str(q['width']), '--height', str(q['height']),
                   '--cap_max', str(q['cap_max']), '--refine_stop', str(q['refine_stop']),
                   '--refine_start', str(q['refine_start']), '--refine_every', '100',
                   '--eval_every', str(min(2000, q['steps'])), '--save_every', str(min(2000, max(500, q['steps'] // 3))),
                   '--progress_file', train_prog]
            if args.resume:
                ck_last = os.path.join(train_dir, 'ckpt_last.pt')
                if os.path.exists(ck_last):
                    cmd += ['--resume', ck_last]
                    log('[训练] 检测到断点，从 ckpt_last.pt 续训')
            else:
                ck_last = os.path.join(train_dir, 'ckpt_last.pt')
                if os.path.exists(ck_last) and not os.path.exists(os.path.join(train_dir, 'ckpt_final.pt')):
                    cmd += ['--resume', ck_last]
                    log('[训练] 检测到未完成的 ckpt_last.pt，自动断点续训')
            if deadline:
                cmd += ['--timeout_s', '%.1f' % max(1.0, deadline - time.time())]
            write_progress('train', 0.42, '启动 3DGS 训练（%d 步，%dx%d，高斯上限 %d）…' % (
                q['steps'], q['width'], q['height'], q['cap_max']))
            log('[训练] ' + ' '.join(cmd))
            proc = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                                    encoding='utf-8', errors='replace', bufsize=1)

            def pump():
                try:
                    for line in proc.stdout:
                        print(line.rstrip('\n'), flush=True)
                except Exception:
                    pass
            th = threading.Thread(target=pump, daemon=True)
            th.start()
            last_prog = None
            aborted = None
            while True:
                rc = proc.poll()
                if rc is not None:
                    break
                if os.path.exists(cancel_file):
                    aborted = ('cancelled', '任务已取消', 2)
                elif deadline and time.time() > deadline:
                    aborted = ('timeout', '任务超时（超过 %.0f 秒）' % args.timeout_s, 3)
                if aborted:
                    log('[训练] %s，正在终止训练进程…' % aborted[1])
                    try:
                        proc.terminate()
                        try:
                            proc.wait(timeout=8)
                        except Exception:
                            proc.kill()
                    except Exception:
                        pass
                    break
                try:
                    if os.path.exists(train_prog):
                        tp = json.load(open(train_prog, encoding='utf-8'))
                        key = (tp.get('step'), tp.get('stage'))
                        if key != last_prog:
                            last_prog = key
                            p = float(tp.get('progress', 0.0) or 0.0)
                            msg = tp.get('message') or ('3DGS 训练中 %d/%d 步' % (tp.get('step', 0), q['steps']))
                            write_progress('train', 0.42 + min(1.0, max(0.0, p)) * 0.46, msg)
                except Exception:
                    pass
                time.sleep(0.4)
            th.join(timeout=2)
            if aborted:
                raise AbortError(*aborted)
            if proc.returncode != 0:
                raise RuntimeError('3DGS 训练进程失败（退出码 %s），请查看日志 %s' % (proc.returncode, log_path))
            train_elapsed = time.time() - t_train
            mp = os.path.join(train_dir, 'train_meta.json')
            if os.path.exists(mp):
                train_meta = json.load(open(mp, encoding='utf-8'))
            try:
                json.dump(train_fp_params, open(train_fp_file, 'w', encoding='utf-8'), indent=1, ensure_ascii=False)
            except Exception:
                pass
            write_progress('train_done', 0.88, '3DGS 训练完成（%d 高斯）' % int(train_meta.get('num_gaussians', 0)))
        stage_times['train_s'] = round(time.time() - t_train, 2)
        check_abort()

        # ---------- 4) 对齐 + 导出 ----------
        write_progress('align', 0.90, '正在对齐%s并导出标准 3DGS PLY…' % ('案件 3DGS 扫描' if args.target_ply else '（无扫描目标，自动 Y-up/尺度估计）'))
        from aligner import run_alignment
        out_ply = os.path.join(out_dir, 'photo_3dgs.ply')
        align_report = os.path.join(out_dir, 'alignment_report.json')
        t_align = time.time()
        target_ply = args.target_ply
        if target_ply and not os.path.exists(target_ply):
            log('[对齐] 警告：目标 PLY 不存在，转为无目标自动归一化：%s' % target_ply)
            target_ply = ''
        al = run_alignment(train_dir, sparse_txt, out_ply, align_report,
                           target_ply=target_ply or None, target_model_id=args.target_model_id or None,
                           assumed_height_m=args.assumed_height_m, max_points=args.max_points,
                           no_icp=args.no_icp)
        align_elapsed = time.time() - t_align
        stage_times['align_s'] = round(align_elapsed, 2)
        check_abort()

        # ---------- 5) 汇总结果 ----------
        total = time.time() - t_start
        dims = al['dims_m']
        bmin = al['bbox_min']; bmax = al['bbox_max']
        center = [(bmin[i] + bmax[i]) * 0.5 for i in range(3)]
        reg = int(sfm.get('images', 0))
        gauss = int(train_meta.get('num_gaussians', al.get('total_gaussians', al['points'])))
        psnr = train_meta.get('psnr')
        ssim = train_meta.get('ssim')
        if psnr is None:
            # 兼容旧 train_meta 中仅 test_psnr 字段
            psnr = train_meta.get('test_psnr')
        if ssim is None:
            ssim = train_meta.get('test_ssim')
        qr = info.get('quality_report') or {}
        try:
            from quality import estimate_time_seconds
            estimate = estimate_time_seconds(info['image_count'], args.quality, has_target=bool(target_ply))
        except Exception:
            estimate = info.get('estimate') or {}
        name = '照片3DGS·%d视角真实重建' % info['image_count']
        result = {
            'ok': True,
            'case_id': args.case_id,
            'title': '',
            'operator': args.operator or '',
            'engine': {'name': 'xizhao-photo3dgs', 'version': '2.1',
                       'method': 'colmap-sfm+gsplat-3dgs+icp-align' if target_ply else 'colmap-sfm+gsplat-3dgs+auto-normalize',
                       'local': 1},
            'quality': args.quality,
            'input_hash': input_hash,
            'model': {
                'name': name,
                'name_short': 'photo3dgs',
                'ply_path': out_ply,
                'points': al['points'],
                'gaussians': gauss,
                'dims_m': dims,
                'bbox_min': bmin,
                'bbox_max': bmax,
                'center': center,
                'psnr': psnr,
                'ssim': ssim,
                'psnr_kind': train_meta.get('eval_kind', ''),
                'target_model_id': args.target_model_id or '',
                'target_ply': target_ply or '',
                'alignment_method': al['alignment_method'],
            },
            'stats': {
                'photos_input': info['image_count'],
                'photos_matched': reg,
                'images_input': info['image_count'],
                'images_registered': reg,
                'photo_count': info.get('photo_count', 0),
                'video_frames': info.get('video_frames', 0),
                'video_count': info.get('video_count', 0),
                'cameras': int(sfm.get('cameras', 0)),
                'sparse_points': int(sfm.get('points3D', 0)),
                'views_total': info['image_count'],
                'coverage': (float(reg) / float(max(1, info['image_count']))),
                'gaussians': gauss,
                'points': al['points'],
                'opacity_median': None,
                'psnr': psnr,
                'ssim': ssim,
                'export_keep_ratio': al.get('export_keep_ratio', 0),
                'elapsed_ms': int(total * 1000),
                'elapsed_s': round(total, 2),
                'stage_elapsed_s': stage_times,
                'sfm_elapsed_s': round(sfm_elapsed, 2),
                'train_elapsed_s': round(train_elapsed, 2),
                'align_elapsed_s': round(align_elapsed, 2),
                'reused_sparse': bool(sfm.get('reused')),
                'reused_train': bool(reuse_train_dir),
                'reused_images': bool(args.reuse_images_dir),
                'auto_reused_sparse': bool(auto_reused_sparse),
                'auto_reused_train': bool(auto_reused_train),
                'low_quality_images': int(len(info.get('low_quality_images', []) or [])),
                'dropped_low_quality': int(info.get('dropped_low_quality', 0) or 0),
                'blurry': int(qr.get('blurry', 0) or 0),
                'overexposed': int(qr.get('overexposed', 0) or 0),
                'unique_view_estimate': int(qr.get('unique_view_estimate', 0) or 0),
                'selected_video_frames': int(info.get('video_frames', 0) or 0),
            },
            'quality_report': {'path': quality_report_path, 'usable_views': info['image_count'],
                               'unique_view_estimate': qr.get('unique_view_estimate', 0),
                               'blurry': qr.get('blurry', 0), 'overexposed': qr.get('overexposed', 0),
                               'underexposed': qr.get('underexposed', 0),
                               'low_quality_names': qr.get('low_quality_names', []),
                               'video_selection': [{'video': v.get('video'), 'frames_total': v.get('frames_total'),
                                                    'candidates': v.get('candidates'), 'selected': v.get('selected'),
                                                    'filtered_blurry': v.get('filtered_blurry'),
                                                    'filtered_duplicate': v.get('filtered_duplicate')}
                                                   for v in (qr.get('videos') or [])]},
            'estimate': estimate,
            'quality_report_path': quality_report_path,
            'room': {
                'dimensions_3dgs_m': dims,
                'dimensions_m': {'width_x': dims[0], 'height_y': dims[1], 'depth_z': dims[2]},
                'center_3dgs_m': center,
                'bbox_3dgs_min': bmin,
                'bbox_3dgs_max': bmax,
                'volume_m3': dims[0] * dims[1] * dims[2],
                'floor_area_m2': dims[0] * dims[2],
                'has_3dgs_alignment': bool(target_ply),
            },
            'alignment': {
                'method': al['alignment_method'],
                'mode': al['alignment_mode'],
                'target_model_id': args.target_model_id or '',
                'target_ply': target_ply or '',
                'scale_estimation': al.get('scale_estimation'),
                'transform': al.get('transform'),
                'residual_sym_nn_m': al.get('residual_sym_nn_m'),
                'report_path': align_report,
            },
            'params': {'quality': args.quality, 'steps': q['steps'], 'width': q['width'], 'height': q['height'],
                       'cap_max': q['cap_max'], 'max_images': q['max_images'], 'use_video_frames': bool(args.use_video_frames),
                       'assumed_height_m': args.assumed_height_m, 'select_mode': args.select_mode,
                       'min_sharpness': args.min_sharpness, 'drop_low_quality': bool(args.drop_low_quality)},
            'ply_path': out_ply,
            'output_dir': out_dir,
            'log_path': log_path,
            'elapsed_s': round(total, 2),
            'finished_at': time.strftime('%Y-%m-%d %H:%M:%S'),
        }
        write_result(result)
        write_progress('done', 1.0, '重建完成：%d 视角 / %d 高斯 / %d 导出点，耗时 %.1fs' % (
            info['image_count'], gauss, al['points'], total))
        log('===== 重建完成：ply=%s 点数=%d 高斯=%d 尺寸=%.2fx%.2fx%.2f m 耗时=%.1fs（SfM %.1fs / 训练 %.1fs / 对齐 %.1fs）' % (
            out_ply, al['points'], gauss, dims[0], dims[1], dims[2], total, sfm_elapsed, train_elapsed, align_elapsed))
        log('RESULT_JSON ' + result_file)
        try:
            if os.path.exists(cancel_file):
                os.remove(cancel_file)
        except Exception:
            pass
        sys.exit(0)
    except AbortError as ae:
        log('管线中止（%s）：%s' % (ae.reason, ae))
        write_result({'ok': False, 'error': str(ae), 'reason': ae.reason, 'cancelled': ae.reason == 'cancelled',
                      'timeout': ae.reason == 'timeout', 'stage': state['stage'], 'case_id': args.case_id,
                      'error_category': ae.reason, 'retryable': True,
                      'hint': '可点击重试/断点续训继续（已完成的 COLMAP/训练缓存会保留）',
                      'elapsed_s': round(time.time() - t_start, 2)})
        write_progress('cancelled' if ae.reason == 'cancelled' else 'timeout', state['progress'], str(ae))
        sys.exit(ae.code)
    except Exception as e:
        msg = str(e)
        log('管线失败：%s' % msg)
        traceback.print_exc()
        cat, hint, retryable = 'other', '', True
        low = msg.lower()
        if 'colmap' in low and ('未找到' in msg or 'not found' in low):
            cat, hint, retryable = 'colmap_missing', '请安装/配置 COLMAP 路径（设置项 photo3d_colmap 或任务参数 colmap_exe）', False
        elif 'cuda' in low:
            cat, hint, retryable = 'cuda_unavailable', '需要可用 NVIDIA GPU 与 CUDA 环境（gsplat）', False
        elif 'colmap' in low:
            cat, hint, retryable = 'sfm_failed', '视角重叠不足/画面过糊或纯色会导致 SfM 失败，请补充有重叠的清晰照片后重试', True
        elif '图片不足' in msg or '没有找到可用' in msg or '解码' in msg:
            cat, hint, retryable = 'invalid_input', '请检查照片是否可正常解码且至少包含 3 张不同视角', False
        elif '训练' in msg:
            cat, hint, retryable = 'training_failed', '训练失败，可查看日志后重试（支持断点续训）', True
        write_result({'ok': False, 'error': msg, 'stage': state['stage'], 'case_id': args.case_id,
                      'error_category': cat, 'hint': hint, 'retryable': retryable,
                      'elapsed_s': round(time.time() - t_start, 2)})
        write_progress('failed', state['progress'], msg)
        sys.exit(1)


if __name__ == '__main__':
    main()

"""通用图片/视频整理 + COLMAP SfM 运行器。

- stage_media：把任意来源（目录/文件清单/视频抽帧）整理成统一命名、最长边受限的图片目录，
  供 COLMAP 与 3DGS 训练共用；保留原始文件名（ASCII 安全且不冲突时），从而可复用已有稀疏模型缓存。
- run_colmap：feature_extractor → exhaustive_matcher → mapper → model_converter(TXT)，
  或复用传入的已有 sparse_txt 目录（校验 images.txt 中每张图片都存在）。
"""
import os, sys, time, json, math, re, shutil, subprocess

IMG_EXT = ('.jpg', '.jpeg', '.png', '.bmp', '.webp', '.tif', '.tiff')
VID_EXT = ('.mp4', '.mov', '.avi', '.mkv', '.m4v')


def _safe_stem(name, fallback_idx):
    stem = os.path.splitext(os.path.basename(name or ''))[0]
    if not stem:
        return 'photo_%04d' % fallback_idx
    if re.fullmatch(r'[A-Za-z0-9._-]+', stem) and stem not in ('.', '..'):
        return stem
    # 非 ASCII / 特殊字符统一改成 photo_序号，避免 COLMAP 路径/名称问题
    return 'photo_%04d' % fallback_idx


def _unique_name(base, used):
    name = base + '.jpg'
    k = 1
    while name.lower() in used:
        k += 1
        name = '%s_%d.jpg' % (base, k)
    used.add(name.lower())
    return name


def _load_scaled_image(src_path, max_side):
    """按 EXIF 方向纠正并缩放到最长边 <= max_side，返回 (PIL RGB 图像, 质量指标 dict)。"""
    from PIL import Image, ImageOps
    from quality import analyze_pil
    im = Image.open(src_path)
    try:
        im = ImageOps.exif_transpose(im)
    except Exception:
        pass
    im = im.convert('RGB')
    q = None
    try:
        q = analyze_pil(im)
    except Exception:
        q = None
    w, h = im.size
    ms = max(w, h)
    if max_side and ms > max_side:
        sc = float(max_side) / float(ms)
        nw = max(1, int(round(w * sc))); nh = max(1, int(round(h * sc)))
        im = im.resize((nw, nh), Image.LANCZOS)
    return im, q


def _save_scaled_image(src_path, dst_path, max_side):
    """按 EXIF 方向纠正并缩放到最长边 <= max_side，保存为 JPEG(q95, 4:4:4)。"""
    im, _q = _load_scaled_image(src_path, max_side)
    im.save(dst_path, 'JPEG', quality=95, subsampling=0)


def _save_bgr_scaled(bgr, dst_path, max_side):
    from PIL import Image
    import numpy as np
    rgb = bgr[:, :, ::-1].copy()  # BGR -> RGB
    im = Image.fromarray(rgb)
    w, h = im.size
    ms = max(w, h)
    if max_side and ms > max_side:
        sc = float(max_side) / float(ms)
        nw = max(1, int(round(w * sc))); nh = max(1, int(round(h * sc)))
        im = im.resize((nw, nh), Image.LANCZOS)
    im.save(dst_path, 'JPEG', quality=95, subsampling=0)


def _extract_video_frames(video_path, out_dir, base_stem, target_n, used, max_side, log,
                          min_sharpness=20.0, smart=True):
    """智能抽帧（清晰度过滤 + 时间覆盖 + 感知哈希去重）并保存为 <stem>_v0.jpg ..；
    返回 (生成文件名列表, 统计字典)。smart=False 时回退为按时间比例均匀选取。"""
    try:
        import cv2
        import numpy as np
        from quality import select_frames_smart, video_frame_candidates, analyze_bgr
    except Exception as e:
        print(f'[抽帧] 跳过 {os.path.basename(video_path)}：缺少 opencv/numpy（{e}）', flush=True)
        return [], {'error': str(e)}
    target_n = max(1, int(target_n))
    cands, total, fps = video_frame_candidates(video_path, max_candidates=360 if smart else 240)
    if not cands:
        print(f'[抽帧] 跳过 {os.path.basename(video_path)}：无法解码帧', flush=True)
        return [], {'frames_total': 0}
    meta = {}
    if smart:
        picks, meta = select_frames_smart(cands, total, target_n, min_sharpness=min_sharpness, log=log)
        if not picks:
            picks = []
    else:
        picks = []
        for k in range(target_n):
            frac = (0.12 + 0.76 * k / max(1, target_n - 1)) if target_n > 1 else 0.5
            c = int(round(frac * (len(cands) - 1)))
            lo, hi = max(0, c - 3), min(len(cands) - 1, c + 3)
            picks.append(max(range(lo, hi + 1), key=lambda i: cands[i].get('q', {}).get('sharpness', 0.0)))
        picks = sorted(set(picks))
    names = []
    frame_stats = []
    for fi, ci in enumerate(picks):
        c = cands[ci]
        name = _unique_name(f'{base_stem}_v{fi}', used)
        dst = os.path.join(out_dir, name)
        try:
            _save_bgr_scaled(c['frame'], dst, max_side)
        except Exception as e:
            print(f'[抽帧] 保存失败 {os.path.basename(video_path)} frame {c["idx"]}: {e}', flush=True)
            used.discard(name.lower())
            continue
        q = c.get('q')
        if not q:
            try:
                q = analyze_bgr(c['frame'])
            except Exception:
                q = {}
        names.append(name)
        frame_stats.append({'name': name, 'frame_index': c['idx'], 'frame_total': total,
                            'sharpness': q.get('sharpness'), 'brightness': q.get('brightness')})
    meta = dict(meta)
    meta.update({'video': os.path.basename(video_path), 'frames_total': total, 'fps': round(fps, 2),
                 'selected': len(names), 'selected_detail': frame_stats})
    print(f'[抽帧] {os.path.basename(video_path)} 共 {total} 帧（候选 {meta.get("candidates", len(cands))}）→ '
          f'智能选取 {len(names)} 帧（过滤模糊 {meta.get("filtered_blurry", 0)}，去重 {meta.get("filtered_duplicate", 0)}）',
          flush=True)
    return names, meta


def stage_media(work_dir, images_dir, manifest_path=None, photos_dir=None, use_video_frames=False,
                max_side=1600, max_images=180, frames_per_video=5, log=print,
                smart=True, min_sharpness=20.0, drop_low_quality=False, quality_level='standard'):
    """整理输入媒体到 images_dir，返回信息字典（含照片质量检测与视频智能选帧报告）。

    manifest 可为 [{name,path}] / [{name,data_url}] / [{name,b64,mime}] / [{name,path}] / [{name,path}] / 字符串路径列表。
    也支持 photos_dir 与 manifest 同时存在（合并后去重路径）。
    - 照片：自动检测清晰度/过曝/欠曝/近重复，记录在 quality_report；drop_low_quality=True 时剔除明显低质量照片。
    - 视频：清晰度过滤 + 时间覆盖 + 感知哈希去重智能抽帧（smart=False 回退均匀选帧）。
    """
    os.makedirs(work_dir, exist_ok=True)
    os.makedirs(images_dir, exist_ok=True)
    raw_dir = os.path.join(work_dir, 'raw_inputs')
    os.makedirs(raw_dir, exist_ok=True)

    image_sources = []   # (path, original_name)
    video_sources = []
    source_paths = set()

    def add_source(path, name=None):
        if not path or not os.path.exists(path):
            log(f'[整理] 跳过不存在的文件：{path}')
            return
        ap = os.path.abspath(path)
        if ap in source_paths:
            return
        source_paths.add(ap)
        ext = os.path.splitext(path)[1].lower()
        if ext in IMG_EXT:
            image_sources.append((ap, name or os.path.basename(path)))
        elif ext in VID_EXT:
            video_sources.append((ap, name or os.path.basename(path)))
        else:
            log(f'[整理] 忽略不支持的文件类型：{os.path.basename(path)}')

    if photos_dir:
        if not os.path.isdir(photos_dir):
            raise RuntimeError(f'照片目录不存在：{photos_dir}')
        for fn in sorted(os.listdir(photos_dir)):
            add_source(os.path.join(photos_dir, fn), fn)

    if manifest_path and os.path.exists(manifest_path):
        import base64
        raw = open(manifest_path, encoding='utf-8').read().strip()
        data = json.loads(raw) if raw else []
        if isinstance(data, dict):
            data = data.get('photos') or data.get('items') or []
        if isinstance(data, str):
            data = [data]
        for i, it in enumerate(data):
            if isinstance(it, str):
                if it.startswith('data:'):
                    it = {'name': f'item_{i+1}.jpg', 'data_url': it}
                else:
                    add_source(it)
                    continue
            if not isinstance(it, dict):
                continue
            nm = it.get('name') or it.get('filename') or f'item_{i+1}'
            p = it.get('path') or it.get('file')
            if p and os.path.exists(p):
                add_source(p, nm)
                continue
            du = it.get('data_url') or it.get('dataUrl')
            b64 = it.get('b64') or it.get('base64')
            mime = it.get('mime') or ''
            if du and isinstance(du, str) and du.startswith('data:'):
                try:
                    head, payload = du.split(',', 1)
                    if ';' in head and 'base64' in head:
                        mime2 = head[5:].split(';')[0]
                        if not mime:
                            mime = mime2
                    b64 = payload
                except Exception:
                    continue
            if b64:
                ext = os.path.splitext(nm)[1].lower()
                if ext not in IMG_EXT and ext not in VID_EXT:
                    if 'png' in (mime or ''):
                        ext = '.png'
                    elif 'video' in (mime or ''):
                        ext = '.mp4'
                    else:
                        ext = '.jpg'
                safe = re.sub(r'[^A-Za-z0-9._-]', '_', os.path.splitext(nm)[0])[:60] or f'item_{i+1}'
                outp = os.path.join(raw_dir, f'{i+1:03d}_{safe}{ext}')
                try:
                    with open(outp, 'wb') as f:
                        f.write(base64.b64decode(b64))
                    add_source(outp, nm)
                except Exception as e:
                    log(f'[整理] 解码清单第 {i+1} 项失败：{e}')
                continue
            log(f'[整理] 清单第 {i+1} 项缺少可用路径/数据，已跳过')

    if not image_sources and not video_sources:
        raise RuntimeError('没有找到可用的照片或视频（请检查 photos_dir / 清单内容）')

    # 照片优先，超过视角上限时按排序截断
    if max_images and len(image_sources) > max_images:
        log(f'[整理] 图片 {len(image_sources)} 张超过上限 {max_images}，仅保留前 {max_images} 张')
        image_sources = image_sources[:max_images]

    used = set()
    staged = []          # {'name','source','type'}
    image_map = []
    skipped = 0
    total_imgs = len(image_sources)
    photo_quality = []   # 每张照片的质量检测明细
    low_quality_names = []
    blurry_count = 0
    overexposed_count = 0
    underexposed_count = 0
    dropped_lowq = 0
    try:
        from quality import quality_flags
    except Exception:
        quality_flags = None
    for idx, (path, orig_name) in enumerate(image_sources):
        stem = _safe_stem(orig_name, idx + 1)
        name = _unique_name(stem, used)
        dst = os.path.join(images_dir, name)
        q = None
        try:
            im, q = _load_scaled_image(path, max_side)
        except Exception as e:
            used.discard(name.lower())
            skipped += 1
            log(f'[整理] 跳过无法解码的图片 {os.path.basename(path)}：{e}')
            continue
        flags = quality_flags(q, min_sharpness) if (q and quality_flags) else []
        if 'blurry' in flags:
            blurry_count += 1
        if 'overexposed' in flags:
            overexposed_count += 1
        if 'underexposed' in flags:
            underexposed_count += 1
        keep = True
        reason = ''
        if drop_low_quality and flags:
            keep = False
            reason = ','.join(flags)
            dropped_lowq += 1
        photo_quality.append({
            'name': name, 'source': orig_name, 'kept': keep, 'flags': flags, 'reason': reason,
            'sharpness': q.get('sharpness') if q else None,
            'brightness': q.get('brightness') if q else None,
            'overexposed_ratio': q.get('overexposed_ratio') if q else None,
            'dhash': q.get('dhash') if q else None,
            'w': q.get('w') if q else None, 'h': q.get('h') if q else None,
        })
        if not keep:
            used.discard(name.lower())
            log(f"[质量检测] 剔除低质量照片 {orig_name}（{reason}，清晰度 {q.get('sharpness') if q else '?'}）")
            continue
        if flags:
            low_quality_names.append(name)
            log(f"[质量检测] 提示：{orig_name} 质量偏低（{','.join(flags)}，清晰度 {q.get('sharpness') if q else '?'}，亮度 {q.get('brightness') if q else '?'}）")
        try:
            im.save(dst, 'JPEG', quality=95, subsampling=0)
        except Exception as e:
            used.discard(name.lower())
            skipped += 1
            log(f'[整理] 跳过无法保存的图片 {os.path.basename(path)}：{e}')
            continue
        staged.append({'name': name, 'source': path, 'type': 'photo'})
        image_map.append({'staged': name, 'original': orig_name, 'source': path})
        if (idx + 1) % 10 == 0 and total_imgs > 10:
            log(f'[整理] 已处理照片 {idx+1}/{total_imgs}')

    video_frames = 0
    videos_used = 0
    video_reports = []
    if use_video_frames and video_sources:
        remaining = (max_images - len(staged)) if max_images else 10 ** 9
        if remaining <= 0:
            log(f'[抽帧] 已达视角上限 {max_images}，跳过全部 {len(video_sources)} 个视频')
        else:
            nvid = len(video_sources)
            fps_eff = max(1, min(frames_per_video, max(1, remaining // max(1, nvid))))
            if fps_eff < frames_per_video:
                log(f'[抽帧] 视角数上限约束：每段视频抽 {fps_eff} 帧（原 {frames_per_video}）')
            for vi, (vpath, vname) in enumerate(video_sources):
                if max_images and len(staged) >= max_images:
                    break
                stem = _safe_stem(vname, 1000 + vi + 1)
                before = len(staged)
                names, vmeta = _extract_video_frames(vpath, images_dir, stem, fps_eff, used, max_side, log,
                                                     min_sharpness=min_sharpness, smart=smart)
                video_reports.append(vmeta)
                for nm in names:
                    staged.append({'name': nm, 'source': vpath, 'type': 'video_frame'})
                    image_map.append({'staged': nm, 'original': vname, 'source': vpath, 'frame': nm})
                if len(staged) > before:
                    videos_used += 1
                    video_frames += len(staged) - before
                if max_images and len(staged) >= max_images:
                    break
    elif use_video_frames and not video_sources:
        log('[抽帧] 输入中没有视频文件，跳过抽帧')

    if len(staged) < 3:
        raise RuntimeError(f'可用于重建的图片不足（当前 {len(staged)} 张，至少需要 3 张不同视角照片）')

    # 汇总质量报告：可用视角/低质量提示/近重复估计/预计耗时
    dashes = [p['dhash'] for p in photo_quality if p.get('kept') and p.get('dhash') is not None]
    unique_views = 0
    reps = []
    try:
        from quality import hamming
        for h in dashes:
            if all(hamming(h, r) >= 10 for r in reps):
                reps.append(h)
                unique_views += 1
    except Exception:
        unique_views = len(dashes)
    usable = len(staged)
    est = {}
    try:
        from quality import estimate_time_seconds
        est = estimate_time_seconds(usable, quality_level)
    except Exception:
        est = {}
    quality_report = {
        'smart_select': bool(smart),
        'min_sharpness': float(min_sharpness),
        'drop_low_quality': bool(drop_low_quality),
        'photos_total': total_imgs,
        'photos_kept': int(sum(1 for p in photo_quality if p.get('kept'))),
        'photos_dropped_low_quality': dropped_lowq,
        'photos_skipped': skipped,
        'blurry': blurry_count,
        'overexposed': overexposed_count,
        'underexposed': underexposed_count,
        'low_quality_names': low_quality_names,
        'unique_view_estimate': unique_views + int(video_frames),
        'video_frames': video_frames,
        'videos': video_reports,
        'usable_views': usable,
        'estimate': est,
        'photos': [{k: p.get(k) for k in ('name', 'source', 'kept', 'flags', 'reason', 'sharpness', 'brightness', 'w', 'h')} for p in photo_quality],
    }
    try:
        json.dump(quality_report, open(os.path.join(work_dir, 'quality_report.json'), 'w', encoding='utf-8'),
                  indent=1, ensure_ascii=False)
    except Exception:
        pass
    if est:
        log(f'[质量报告] 可用视角 {usable}（照片 {sum(1 for s in staged if s["type"] == "photo")}，视频帧 {video_frames}）；'
            f'偏低质量 {len(low_quality_names)} 张（模糊 {blurry_count} / 过曝 {overexposed_count} / 欠曝 {underexposed_count}）；'
            f'去重后独特视角约 {unique_views}；预计耗时约 {est.get("total_s", "?")}s（SfM {est.get("sfm_s", "?")}s + 训练 {est.get("train_s", "?")}s）')
    info = {
        'images': [s['name'] for s in staged],
        'image_count': len(staged),
        'photo_count': int(sum(1 for s in staged if s['type'] == 'photo')),
        'video_count': len(video_sources),
        'videos_used': videos_used,
        'video_frames': video_frames,
        'skipped_images': skipped,
        'max_side': max_side,
        'max_images': max_images,
        'staged': staged,
        'low_quality_images': low_quality_names,
        'dropped_low_quality': dropped_lowq,
        'quality_report': quality_report,
        'estimate': est,
    }
    try:
        json.dump({'images': image_map, 'info': {k: v for k, v in info.items() if k not in ('staged',)}},
                  open(os.path.join(work_dir, 'image_map.json'), 'w', encoding='utf-8'), indent=1, ensure_ascii=False)
        json.dump(quality_report, open(os.path.join(work_dir, 'quality_report.json'), 'w', encoding='utf-8'),
                  indent=1, ensure_ascii=False)
    except Exception:
        pass
    log(f'[整理] 完成：共 {len(staged)} 个视角（照片 {info["photo_count"]}，视频帧 {video_frames}），跳过 {skipped} 张')
    return info


def _parse_colmap_counts(sparse_txt):
    cams, imgs, pts = 0, 0, 0
    try:
        for l in open(os.path.join(sparse_txt, 'cameras.txt'), encoding='utf-8', errors='ignore'):
            if l.strip() and not l.startswith('#'):
                cams += 1
        lines = [l for l in open(os.path.join(sparse_txt, 'images.txt'), encoding='utf-8', errors='ignore').read().splitlines() if l.strip() and not l.startswith('#')]
        imgs = len(lines) // 2
        for l in open(os.path.join(sparse_txt, 'points3D.txt'), encoding='utf-8', errors='ignore'):
            if l.strip() and not l.startswith('#'):
                pts += 1
    except Exception:
        pass
    return cams, imgs, pts


def _check_sparse_matches(sparse_txt, images_dir):
    missing = []
    names = []
    try:
        lines = open(os.path.join(sparse_txt, 'images.txt'), encoding='utf-8').read().splitlines()
        i = 0
        while i < len(lines):
            l = lines[i].strip(); i += 1
            if not l or l.startswith('#'):
                continue
            t = l.split()
            nm = ' '.join(t[9:])
            names.append(nm)
            i += 1  # POINTS2D
    except Exception as e:
        raise RuntimeError(f'读取 sparse images.txt 失败：{e}')
    for nm in names:
        if not os.path.exists(os.path.join(images_dir, nm)):
            missing.append(nm)
    if missing:
        raise RuntimeError(f'复用的稀疏模型与当前图片不匹配：缺少 {len(missing)} 张图片（如 {missing[0]}）；请去掉复用参数或使用同一批照片')
    return names


def run_colmap(work_dir, images_dir, colmap_exe, progress=None, cancel_check=None, deadline=None,
               reuse_sparse_dir=None, log=print):
    """运行（或复用）COLMAP，返回 {sparse_txt, cameras, images, points3D, reused, log}。"""
    def emit(stage, p, msg):
        log(f'[SfM] {msg}')
        if progress:
            progress(stage, p, msg)

    def check_abort():
        if cancel_check and cancel_check():
            raise RuntimeError('任务已取消')
        if deadline and time.time() > deadline:
            raise RuntimeError('任务超时')

    if reuse_sparse_dir:
        if not os.path.isdir(reuse_sparse_dir):
            raise RuntimeError(f'复用的稀疏模型目录不存在：{reuse_sparse_dir}')
        names = _check_sparse_matches(reuse_sparse_dir, images_dir)
        cams, imgs, pts = _parse_colmap_counts(reuse_sparse_dir)
        emit('colmap_reuse', 0.42, f'复用已有 COLMAP 稀疏模型：{len(names)} 视角 / {cams} 相机 / {pts} 3D 点')
        return {'sparse_txt': reuse_sparse_dir, 'cameras': cams, 'images': len(names), 'points3D': pts, 'reused': True}

    os.makedirs(work_dir, exist_ok=True)
    db_path = os.path.join(work_dir, 'database.db')
    sparse_root = os.path.join(work_dir, 'sparse')
    if os.path.exists(sparse_root):
        shutil.rmtree(sparse_root, ignore_errors=True)
    os.makedirs(sparse_root, exist_ok=True)
    if os.path.exists(db_path):
        try:
            os.remove(db_path)
        except Exception:
            pass

    # 统一相机模型为 PINHOLE（训练器只支持 PINHOLE）；同尺寸图片共享单相机，否则按尺寸自动分相机
    dims = set()
    try:
        from PIL import Image
        for fn in sorted(os.listdir(images_dir)):
            if fn.lower().endswith(IMG_EXT):
                with Image.open(os.path.join(images_dir, fn)) as im:
                    dims.add(im.size)
    except Exception:
        pass
    single = '1' if len(dims) <= 1 else '0'
    log_path = os.path.join(work_dir, 'colmap.log')

    def run_cmd(step_name, args, timeout_s=None):
        check_abort()
        cmd = [colmap_exe] + args
        log(f'[SfM] 执行 {step_name}: ' + ' '.join(args[:4]) + ' …')
        with open(log_path, 'a', encoding='utf-8', errors='replace') as lf:
            lf.write('\n=== %s: %s ===\n' % (step_name, ' '.join(cmd)))
            lf.flush()
            p = subprocess.Popen(cmd, stdout=lf, stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL)
            t0 = time.time()
            while True:
                rc = p.poll()
                if rc is not None:
                    break
                check_abort()
                if timeout_s and (time.time() - t0) > timeout_s:
                    try:
                        p.kill()
                    except Exception:
                        pass
                    raise RuntimeError(f'COLMAP {step_name} 超时（>{timeout_s:.0f}s）')
                time.sleep(0.3)
            if p.returncode != 0:
                tail = ''
                try:
                    tail = open(log_path, encoding='utf-8', errors='replace').read()[-1200:]
                except Exception:
                    pass
                raise RuntimeError(f'COLMAP {step_name} 失败（退出码 {p.returncode}）：{tail[-400:]}')

    emit('colmap_feature', 0.13, f'正在提取 SIFT 特征（{len([f for f in os.listdir(images_dir) if f.lower().endswith(IMG_EXT)])} 张，PINHOLE，single_camera={single}）…')
    run_cmd('feature_extractor', ['feature_extractor', '--database_path', db_path, '--image_path', images_dir,
                                  '--ImageReader.single_camera', single, '--ImageReader.camera_model', 'PINHOLE'])
    emit('colmap_match', 0.20, '正在进行穷举特征匹配…')
    run_cmd('exhaustive_matcher', ['exhaustive_matcher', '--database_path', db_path])
    emit('colmap_mapper', 0.30, '正在增量式重建 SfM 相机位姿（mapper）…')
    run_cmd('mapper', ['mapper', '--database_path', db_path, '--image_path', images_dir, '--output_path', sparse_root])

    # 选取注册图像最多的模型
    sparse_txt_root = os.path.join(work_dir, 'sparse_txt')
    if os.path.exists(sparse_txt_root):
        shutil.rmtree(sparse_txt_root, ignore_errors=True)
    os.makedirs(sparse_txt_root, exist_ok=True)
    models = []
    for sub in sorted(os.listdir(sparse_root)):
        d = os.path.join(sparse_root, sub)
        if os.path.isdir(d):
            tmp_txt = os.path.join(work_dir, 'sparse_try_' + sub)
            if os.path.exists(tmp_txt):
                shutil.rmtree(tmp_txt, ignore_errors=True)
            os.makedirs(tmp_txt, exist_ok=True)
            try:
                run_cmd('model_converter_' + sub, ['model_converter', '--input_path', d, '--output_path', tmp_txt, '--output_type', 'TXT'])
                c, n, p3 = _parse_colmap_counts(tmp_txt)
                if n > 0:
                    models.append((n, p3, sub, tmp_txt))
            except Exception as e:
                log(f'[SfM] 模型 {sub} 转换失败：{e}')
    if not models:
        raise RuntimeError('COLMAP mapper 未得到任何有效稀疏模型（常见原因：视角重叠不足/画面过糊/全是纯色或反光表面）')
    models.sort(key=lambda x: (-x[0], -x[1]))
    n_imgs, p3, best_sub, best_txt = models[0]
    shutil.rmtree(sparse_txt_root, ignore_errors=True)
    shutil.copytree(best_txt, sparse_txt_root)
    cams, imgs, pts = _parse_colmap_counts(sparse_txt_root)
    log(f'[SfM] 选择模型 {best_sub}：注册 {imgs} 张 / {cams} 相机 / {pts} 个 3D 点（共产生 {len(models)} 个模型）')
    if imgs < 3:
        raise RuntimeError(f'COLMAP 注册视角不足（仅 {imgs} 张，至少 3 张），请补充视角重叠的照片')
    emit('colmap_done', 0.42, f'COLMAP 完成：注册 {imgs} 张视角，{cams} 相机，{pts} 个稀疏三维点')
    return {'sparse_txt': sparse_txt_root, 'cameras': cams, 'images': imgs, 'points3D': pts, 'reused': False}

"""通用照片 3DGS 训练器（gsplat，MCMC 致密化，SH 阶数 0）。

改编自 recon_research/photo3dgs/scripts/train_3dgs.py（已验证参数保持：L1+0.2*SSIM、Adam 学习率、
MCMC cap_max/noise_lr/refine 策略），增加：
  - 进度文件（progress_file，供 C 端与前端读取）与断点续训
  - 全量训练（默认 all_train）+ 结束时抽样评估 PSNR/SSIM（可计算时输出）
  - 6GB 显存安全：分辨率/高斯上限由参数控制，评估后释放缓存
  - 训练中途不写死测试分组（小于 10 张图时自动不分组）

输入：COLMAP TXT 模型（cameras.txt / images.txt / points3D.txt）与按 images.txt 文件名排布的图片目录。
输出：outdir/ckpt_final.pt / train_meta.json / train_log.json / train_meta 中记录训练与评估指标。
"""
import argparse, json, math, os, random, time
import numpy as np
from PIL import Image
import torch
import torch.nn.functional as F

from gsplat import rasterization, MCMCStrategy


def read_cameras(path):
    cams = {}
    for line in open(path, encoding='utf-8'):
        line = line.strip()
        if not line or line.startswith('#'):
            continue
        t = line.split()
        cid = int(t[0]); model = t[1]; w = int(t[2]); h = int(t[3]); params = [float(x) for x in t[4:]]
        if model != 'PINHOLE':
            # 兼容非 PINHOLE 模型不可直接使用（管线侧已强制 COLMAP 相机模型为 PINHOLE）
            raise ValueError(f'不支持的相机模型 {model}（需要 PINHOLE）')
        fx, fy, cx, cy = params[:4]
        cams[cid] = (w, h, fx, fy, cx, cy)
    return cams


def qvec2rotmat(q):
    w, x, y, z = q
    return np.array([
        [1 - 2 * y * y - 2 * z * z, 2 * x * y - 2 * w * z, 2 * x * z + 2 * w * y],
        [2 * x * y + 2 * w * z, 1 - 2 * x * x - 2 * z * z, 2 * y * z - 2 * w * x],
        [2 * x * z - 2 * w * y, 2 * y * z + 2 * w * x, 1 - 2 * x * x - 2 * y * y],
    ], dtype=np.float64)


def read_images(path):
    imgs = []
    lines = open(path, encoding='utf-8').read().splitlines()
    i = 0
    while i < len(lines):
        line = lines[i].strip()
        i += 1
        if not line or line.startswith('#'):
            continue
        t = line.split()
        iid = int(t[0]); q = [float(x) for x in t[1:5]]; tr = [float(x) for x in t[5:8]]
        cid = int(t[8]); name = ' '.join(t[9:])
        R = qvec2rotmat(q)
        C = -R.T @ np.array(tr)
        imgs.append({'id': iid, 'name': name, 'cam': cid, 'R': R, 't': np.array(tr), 'C': C})
        i += 1  # 跳过 POINTS2D 行
    return imgs


def read_points(path):
    pts, rgb, err, tl = [], [], [], []
    for line in open(path, encoding='utf-8'):
        line = line.strip()
        if not line or line.startswith('#'):
            continue
        t = line.split()
        pts.append([float(t[1]), float(t[2]), float(t[3])])
        rgb.append([int(t[4]), int(t[5]), int(t[6])])
        err.append(float(t[7])); tl.append((len(t) - 8) // 2)
    return np.array(pts, np.float32), np.array(rgb, np.float32), np.array(err), np.array(tl)


def robust_filter(points, rgb, err, tl):
    mask = (err <= 2.0) & (tl >= 3)
    if mask.sum() < 800:
        mask = (err <= 4.0) & (tl >= 2)
    if mask.sum() < 200:
        mask = np.ones(len(points), bool)
    P = points[mask].astype(np.float64); C = rgb[mask]
    for _ in range(3):
        med = np.median(P, 0)
        q1, q3 = np.percentile(P, [5, 95], axis=0)
        iqr = np.maximum(q3 - q1, 1e-3)
        d = np.abs(P - med) / iqr
        keep = np.all(d < 2.5, axis=1)
        if keep.sum() < 200:
            break
        P = P[keep]; C = C[keep]
    return P.astype(np.float32), C.astype(np.float32)


def group_stem(name):
    s = os.path.splitext(os.path.basename(name))[0]
    if '_v' in s:
        s = s.rsplit('_v', 1)[0]
    return s


def ssim_torch(x, y):
    """快速 SSIM：5x5 盒窗，H>=600 时降半分辨率（与已验证训练器一致）。"""
    if x.shape[-2] >= 600:
        x = F.interpolate(x, scale_factor=0.5, mode='bilinear', align_corners=False)
        y = F.interpolate(y, scale_factor=0.5, mode='bilinear', align_corners=False)
    C1, C2 = 0.01 ** 2, 0.03 ** 2
    w = torch.ones(3, 1, 5, 5, device=x.device, dtype=x.dtype) / 25.0

    def blur(z):
        return F.conv2d(z, w, padding=2, groups=3)

    mx = blur(x); my = blur(y)
    sx = blur(x * x) - mx * mx; sy = blur(y * y) - my * my; sxy = blur(x * y) - mx * my
    s = ((2 * mx * my + C1) * (2 * sxy + C2)) / ((mx * mx + my * my + C1) * (sx + sy + C2))
    return s.mean()


def load_image(path, W, H):
    im = Image.open(path).convert('RGB')
    if im.size != (W, H):
        im = im.resize((W, H), Image.LANCZOS)
    arr = np.asarray(im, dtype=np.uint8).copy()
    return torch.from_numpy(arr)  # H,W,3 uint8


def render_one(means, quats, scales, opacities, colors, viewmat, K, W, H, sh_degree=0, bg=None):
    out = rasterization(
        means=means, quats=quats, scales=scales, opacities=opacities, colors=colors,
        viewmats=viewmat[None], Ks=K[None], width=W, height=H,
        near_plane=0.01, far_plane=100.0, sh_degree=sh_degree, packed=True,
        backgrounds=None if bg is None else bg[None], render_mode='RGB', absgrad=False,
    )
    return out  # render_colors [1,H,W,3], render_alphas [1,H,W,1], info


def write_progress(path, stage, progress, message, **extra):
    """原子写入进度 JSON（供父进程/前端读取）。"""
    if not path:
        return
    try:
        obj = {'stage': stage, 'progress': round(float(progress), 4), 'message': message, 'updated_at': time.time()}
        obj.update(extra)
        tmp = path + '.tmp'
        with open(tmp, 'w', encoding='utf-8') as f:
            json.dump(obj, f, ensure_ascii=False)
        os.replace(tmp, path)
    except Exception:
        pass


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--images', required=True)
    ap.add_argument('--sparse_txt', required=True)
    ap.add_argument('--outdir', required=True)
    ap.add_argument('--steps', type=int, default=18000)
    ap.add_argument('--width', type=int, default=1280)
    ap.add_argument('--height', type=int, default=960)
    ap.add_argument('--cap_max', type=int, default=450000)
    ap.add_argument('--refine_stop', type=int, default=15000)
    ap.add_argument('--refine_start', type=int, default=500)
    ap.add_argument('--refine_every', type=int, default=100)
    ap.add_argument('--test_groups', default='3,8,13,18')
    ap.add_argument('--holdout', action='store_true', help='启用分组留出测试；默认全部参与训练')
    ap.add_argument('--all_train', action='store_true', help='兼容参数（当前默认即全量训练）')
    ap.add_argument('--eval_every', type=int, default=2000)
    ap.add_argument('--save_every', type=int, default=2000)
    ap.add_argument('--ssim_weight', type=float, default=0.2)
    ap.add_argument('--seed', type=int, default=42)
    ap.add_argument('--resume', default='')
    ap.add_argument('--noise_lr', type=float, default=5e5)
    ap.add_argument('--jpg_prob', type=float, default=0.0)
    ap.add_argument('--const_means_lr', type=float, default=0.0)
    ap.add_argument('--progress_file', default='')
    ap.add_argument('--max_eval_views', type=int, default=6)
    ap.add_argument('--timeout_s', type=float, default=0.0, help='训练自身超时秒数（0=不限，父进程也会监控）')
    args = ap.parse_args()
    os.makedirs(args.outdir, exist_ok=True)
    random.seed(args.seed); np.random.seed(args.seed); torch.manual_seed(args.seed)
    torch.backends.cudnn.deterministic = False
    torch.set_float32_matmul_precision('high')
    device = 'cuda'
    t_start = time.time()
    write_progress(args.progress_file, 'train_init', 0.0, '初始化训练环境（torch/gsplat/CUDA）…')
    if not torch.cuda.is_available():
        raise RuntimeError('CUDA 不可用：3DGS 训练需要 NVIDIA GPU')
    print('torch', torch.__version__, 'cuda', torch.version.cuda, 'gpu', torch.cuda.get_device_name(0), flush=True)

    cams = read_cameras(os.path.join(args.sparse_txt, 'cameras.txt'))
    imgs = read_images(os.path.join(args.sparse_txt, 'images.txt'))
    points, rgb, err, tl = read_points(os.path.join(args.sparse_txt, 'points3D.txt'))
    print(f'colmap: {len(cams)} cameras, {len(imgs)} images, {len(points)} sparse points', flush=True)
    if len(imgs) == 0:
        raise RuntimeError('COLMAP 稀疏模型为空（images.txt 无图像）')
    P0, C0 = robust_filter(points, rgb, err, tl)
    print(f'init points after robust filter: {len(P0)}', flush=True)
    if len(P0) < 20:
        raise RuntimeError(f'COLMAP 稀疏点过少（{len(P0)}），无法初始化高斯')

    # 训练/测试分组：少于 10 组或未启用 holdout 时全量训练
    stems = sorted({group_stem(im['name']) for im in imgs})
    test_stems = set()
    if args.holdout and len(stems) >= 8:
        for k in args.test_groups.split(','):
            k = k.strip()
            if k == '':
                continue
            try:
                ki = int(k)
            except ValueError:
                continue
            if 0 <= ki < len(stems):
                test_stems.add(stems[ki])
    for s in sorted(test_stems):
        print('TEST GROUP', s, flush=True)
    W, H = args.width, args.height
    train_items, test_items = [], []
    for im in imgs:
        ipath = os.path.join(args.images, im['name'])
        if not os.path.exists(ipath):
            print('MISSING IMAGE', ipath, flush=True)
            continue
        w0, h0, fx, fy, cx, cy = cams[im['cam']]
        K = torch.tensor([[fx * W / w0, 0, cx * W / w0], [0, fy * H / h0, cy * H / h0], [0, 0, 1]], dtype=torch.float32)
        item = {'name': im['name'], 'path': ipath, 'R': im['R'], 'C': im['C'], 'K': K, 'group': group_stem(im['name'])}
        (test_items if item['group'] in test_stems else train_items).append(item)
    print(f'train images {len(train_items)}, test images {len(test_items)}', flush=True)
    if len(train_items) == 0:
        raise RuntimeError('没有可用于训练的图片（文件缺失）')

    # 归一化：X_norm = s_norm * (X_world - center)
    center = np.median(P0.astype(np.float64), 0)
    Cw = np.array([im['C'] for im in imgs])
    allc = np.concatenate([P0.astype(np.float64), Cw], 0) - center
    radius = float(np.percentile(np.linalg.norm(allc, axis=1), 97.0))
    if radius <= 1e-9 or not np.isfinite(radius):
        raise RuntimeError('SfM 场景尺度退化（点云/相机中心分布异常）')
    s_norm = 1.0 / radius
    Pn = (P0.astype(np.float64) - center) * s_norm
    keep = np.linalg.norm(Pn, axis=1) < 1.35
    Pn = Pn[keep]; C0 = C0[keep]
    if len(Pn) < 20:
        raise RuntimeError('归一化后稀疏点不足')
    print(f'normalization: center={np.round(center,4).tolist()} radius={radius:.4f} s_norm={s_norm:.5f} kept={len(Pn)}', flush=True)

    viewmats, Ks, imgs_u8 = {}, {}, {}
    for split, items in (('train', train_items), ('test', test_items)):
        for it in items:
            Cn = (it['C'] - center) * s_norm
            R = it['R']
            V = np.eye(4, dtype=np.float32); V[:3, :3] = R; V[:3, 3] = -R @ Cn
            viewmats[it['name']] = torch.from_numpy(V)
            Ks[it['name']] = it['K']
            imgs_u8[it['name']] = load_image(it['path'], W, H)

    # 初始高斯
    pts_t = torch.tensor(Pn, dtype=torch.float32, device=device)
    cols = (C0 / 255.0)
    SH_C0 = 0.28209479177387814
    dc = (cols - 0.5) / SH_C0
    N0 = len(pts_t)
    with torch.no_grad():
        d4 = torch.full((N0, 4), 1e9, device=device)
        bs = 4096
        for a in range(0, N0, bs):
            d = torch.cdist(pts_t[a:a + bs], pts_t)
            d[torch.arange(d.shape[0], device=device), torch.arange(a, a + d.shape[0], device=device)] = 1e9
            v, _ = torch.topk(d, 4, dim=1, largest=False)
            d4[a:a + bs] = v
        init_dist = d4[:, 0].mean().item()
        init_scale = max(init_dist * 0.5, 1e-4)
    print(f'init nn dist {init_dist:.5f} -> init scale {init_scale:.5f} (normalized units)', flush=True)
    params = {
        'means': torch.nn.Parameter(pts_t.clone()),
        'scales': torch.nn.Parameter(torch.full((N0, 3), math.log(init_scale), device=device)),
        'quats': torch.nn.Parameter(torch.tensor([1.0, 0.0, 0.0, 0.0], device=device).repeat(N0, 1)),
        'opacities': torch.nn.Parameter(torch.logit(torch.full((N0,), 0.1, device=device))),
        'sh0': torch.nn.Parameter(torch.tensor(dc, dtype=torch.float32, device=device).view(N0, 1, 3)),
    }
    lrs = {'means': 1.6e-4, 'scales': 5e-3, 'quats': 1e-3, 'opacities': 5e-2, 'sh0': 2.5e-3}
    optimizers = {}
    for k, p in params.items():
        optimizers[k] = torch.optim.Adam([{'params': p, 'lr': lrs[k]}], eps=1e-15 if k == 'means' else 1e-8)
    strategy = MCMCStrategy(cap_max=args.cap_max, noise_lr=args.noise_lr, refine_start_iter=args.refine_start,
                            refine_stop_iter=args.refine_stop, refine_every=args.refine_every,
                            min_opacity=0.005, verbose=False)
    strategy.check_sanity(params, optimizers)
    state = strategy.initialize_state()

    start_step = 0
    if args.resume and os.path.exists(args.resume):
        ck = torch.load(args.resume, map_location=device)
        if ck.get('s_norm') is not None and abs(ck['s_norm'] - s_norm) > 1e-6:
            raise RuntimeError('断点续训失败：归一化参数与当前数据不一致（请删除旧 checkpoint 后重训）')
        for k in params:
            params[k] = torch.nn.Parameter(ck['params'][k].to(device))
        optimizers = {}
        lrs2 = ck.get('lrs', lrs)
        for k, p in params.items():
            optimizers[k] = torch.optim.Adam([{'params': p, 'lr': lrs2[k]}], eps=1e-15 if k == 'means' else 1e-8)
        try:
            for k in optimizers:
                optimizers[k].load_state_dict(ck['optim'][k]); optimizers[k].param_groups[0]['lr'] = lrs2[k]
        except Exception as e:
            print('optimizer state not restored:', e, flush=True)
        strategy.check_sanity(params, optimizers)
        state = strategy.initialize_state()
        start_step = int(ck.get('step', 0))
        if args.const_means_lr > 0:
            lrs['means'] = args.const_means_lr
            for g in optimizers['means'].param_groups:
                g['lr'] = args.const_means_lr
        print('resumed from', args.resume, 'step', start_step, 'N', len(params['means']), flush=True)

    log = []
    metrics_path = os.path.join(args.outdir, 'train_log.json')
    if start_step > 0 and os.path.exists(metrics_path):
        try:
            log = json.load(open(metrics_path, encoding='utf-8'))
        except Exception:
            log = []

    def get_colors():
        return params['sh0']

    @torch.no_grad()
    def evaluate(items):
        psnrs, ssims = [], []
        for it in items:
            name = it['name']
            gt = imgs_u8[name].to(device).float().permute(2, 0, 1)[None] / 255.0
            rc, ra, info = render_one(params['means'], params['quats'], torch.exp(params['scales']), torch.sigmoid(params['opacities']),
                                      get_colors(), viewmats[name].to(device), Ks[name].to(device), W, H, sh_degree=0, bg=None)
            pred = rc[0].clamp(0, 1).permute(2, 0, 1)[None]
            mse = F.mse_loss(pred, gt).item()
            psnr = -10.0 * math.log10(max(mse, 1e-10))
            psnrs.append(psnr); ssims.append(ssim_torch(pred, gt).item())
            del rc, ra, info, gt, pred
        torch.cuda.empty_cache()
        return (float(np.mean(psnrs)) if psnrs else float('nan'), float(np.mean(ssims)) if ssims else float('nan'))

    train_names = [it['name'] for it in train_items]
    train_jpgs = [it for it in train_items if '_v' not in os.path.splitext(it['name'])[0]]
    print('training...', flush=True)
    last_log_t = time.time()
    last_prog_step = -1
    prog_base = start_step / max(1, args.steps)
    for step in range(start_step, args.steps):
        if args.timeout_s > 0 and (time.time() - t_start) > args.timeout_s:
            raise TimeoutError(f'训练超时（>{args.timeout_s:.0f}s），已停在 step {step}/{args.steps}')
        if args.jpg_prob > 0 and train_jpgs and random.random() < args.jpg_prob:
            it = train_jpgs[random.randrange(len(train_jpgs))]
        else:
            it = train_items[random.randrange(len(train_items))]
        name = it['name']
        gt = imgs_u8[name].to(device, non_blocking=True).float().permute(2, 0, 1)[None] / 255.0
        vm = viewmats[name].to(device, non_blocking=True); K = Ks[name].to(device, non_blocking=True)
        rc, ra, info = render_one(params['means'], params['quats'], torch.exp(params['scales']), torch.sigmoid(params['opacities']),
                                  get_colors(), vm, K, W, H, sh_degree=0, bg=None)
        pred = rc.permute(0, 3, 1, 2).clamp(0, 1)
        if args.ssim_weight > 0:
            loss = (1.0 - args.ssim_weight) * F.l1_loss(pred, gt) + args.ssim_weight * (1.0 - ssim_torch(pred, gt))
        else:
            loss = F.l1_loss(pred, gt)
        loss.backward()
        with torch.no_grad():
            mse = F.mse_loss(pred, gt).item()
        strategy.step_post_backward(params, optimizers, state, step, info, lr=optimizers['means'].param_groups[0]['lr'])
        for k in optimizers:
            optimizers[k].step(); optimizers[k].zero_grad(set_to_none=True)
        if args.const_means_lr > 0:
            new_lr = args.const_means_lr
        else:
            new_lr = lrs['means'] * (0.01 ** ((step + 1) / max(1, args.steps)))
        for g in optimizers['means'].param_groups:
            g['lr'] = new_lr
        del rc, ra, info, gt, pred, loss

        if (step + 1) % 100 == 0:
            dt = time.time() - last_log_t; last_log_t = time.time()
            n = len(params['means'])
            mem = torch.cuda.max_memory_allocated() / 1024 ** 2
            print(f'step {step+1}/{args.steps} N={n} loss={float(mse):.4f}mse lr={new_lr:.2e} {dt:.1f}s/100 mem={mem:.0f}MB elapsed={time.time()-t_start:.0f}s', flush=True)
            prog = (step + 1) / max(1, args.steps)
            write_progress(args.progress_file, 'train', prog,
                           f'3DGS 训练中 {step+1}/{args.steps} 步（高斯 {n}，MSE {float(mse):.4f}，显存 {mem:.0f}MB）',
                           step=step + 1, steps=args.steps, num_gaussians=n, mse=float(mse), elapsed_s=round(time.time() - t_start, 1))
        done = (step + 1) == args.steps
        if (step + 1) % max(1, args.eval_every) == 0 or done:
            if test_items:
                p, s = evaluate(test_items)
            elif done:
                rng = random.Random(args.seed)
                sample = rng.sample(train_items, min(args.max_eval_views, len(train_items)))
                p, s = evaluate(sample)
            else:
                p, s = float('nan'), float('nan')
            entry = {'step': step + 1, 'num_gaussians': len(params['means']), 'test_psnr': p, 'test_ssim': s,
                     'elapsed_s': round(time.time() - t_start, 1),
                     'gpu_mem_max_mb': round(torch.cuda.max_memory_allocated() / 1024 ** 2, 1)}
            log.append(entry)
            try:
                json.dump(log, open(metrics_path, 'w', encoding='utf-8'), indent=1)
            except Exception:
                pass
            print(f'EVAL step {step+1}: N={len(params["means"])} PSNR={p:.2f} SSIM={s:.4f} elapsed={time.time()-t_start:.0f}s', flush=True)
        if (step + 1) % max(1, args.save_every) == 0:
            torch.save({'step': step + 1, 'params': {k: v.detach().cpu() for k, v in params.items()},
                        'optim': {k: o.state_dict() for k, o in optimizers.items()}, 'lrs': lrs,
                        's_norm': s_norm, 'center': center, 'radius': radius},
                       os.path.join(args.outdir, 'ckpt_last.pt'))

    ck = {'step': args.steps, 'params': {k: v.detach().cpu() for k, v in params.items()},
          'optim': {k: o.state_dict() for k, o in optimizers.items()}, 'lrs': lrs,
          's_norm': s_norm, 'center': center, 'radius': radius}
    torch.save(ck, os.path.join(args.outdir, 'ckpt_final.pt'))

    # 最终评估（可计算时输出 PSNR/SSIM）
    if test_items:
        final_psnr, final_ssim = evaluate(test_items)
        eval_kind = 'holdout'
    else:
        rng = random.Random(args.seed)
        sample = rng.sample(train_items, min(args.max_eval_views, len(train_items)))
        final_psnr, final_ssim = evaluate(sample)
        eval_kind = 'train_sample'
    if not np.isfinite(final_psnr):
        final_psnr = float('nan')
    if not np.isfinite(final_ssim):
        final_ssim = float('nan')
    meta = {'center': [float(x) for x in center], 'radius': float(radius), 's_norm': float(s_norm),
            'steps': args.steps, 'width': W, 'height': H, 'cap_max': args.cap_max,
            'refine_start': args.refine_start, 'refine_stop': args.refine_stop,
            'train_images': [it['name'] for it in train_items], 'test_images': [it['name'] for it in test_items],
            'test_groups': sorted(test_stems), 'elapsed_s': round(time.time() - t_start, 1),
            'gpu_mem_max_mb': round(torch.cuda.max_memory_allocated() / 1024 ** 2, 1),
            'num_gaussians': len(params['means']), 'seed': args.seed, 'ssim_weight': args.ssim_weight,
            'eval_kind': eval_kind, 'psnr': (None if not np.isfinite(final_psnr) else float(final_psnr)),
            'ssim': (None if not np.isfinite(final_ssim) else float(final_ssim)),
            'start_step': start_step}
    try:
        json.dump(meta, open(os.path.join(args.outdir, 'train_meta.json'), 'w', encoding='utf-8'), indent=1, ensure_ascii=False)
    except Exception:
        pass
    write_progress(args.progress_file, 'train_done', 1.0,
                   f'3DGS 训练完成：{meta["num_gaussians"]} 高斯，PSNR={final_psnr:.2f}',
                   num_gaussians=meta['num_gaussians'], psnr=meta['psnr'], ssim=meta['ssim'], elapsed_s=meta['elapsed_s'])
    print('DONE', json.dumps({k: meta[k] for k in ('num_gaussians', 'elapsed_s', 'gpu_mem_max_mb', 's_norm')}), flush=True)


if __name__ == '__main__':
    main()

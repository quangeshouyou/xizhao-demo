"""I/O + rigid transform helpers for standard 3DGS PLY files (SH degree 0, binary little endian)."""
import numpy as np
import torch

SH_C0 = 0.28209479177387814


def write_3dgs_ply(path, means, scales, quats, opacities, dc, extra_comment=None, dtype=np.float32):
    """means [N,3] world positions, scales [N,3] LINEAR positive (stored as log), quats [N,4] w,x,y,z,
    opacities [N] LINEAR 0..1 (stored as logit, standard 3DGS PLY convention), dc [N,3] SH DC coefficients."""
    means = np.asarray(means, dtype=dtype)
    scales = np.asarray(scales, dtype=dtype)
    quats = np.asarray(quats, dtype=dtype)
    opacities = np.asarray(opacities, dtype=dtype)
    dc = np.asarray(dc, dtype=dtype)
    n = len(means)
    header = [
        'ply',
        'format binary_little_endian 1.0',
    ]
    if extra_comment:
        header.append(f'comment {extra_comment}')
    header += [
        f'element vertex {n}',
        'property float x', 'property float y', 'property float z',
        'property float f_dc_0', 'property float f_dc_1', 'property float f_dc_2',
        'property float opacity',
        'property float scale_0', 'property float scale_1', 'property float scale_2',
        'property float rot_0', 'property float rot_1', 'property float rot_2', 'property float rot_3',
        'end_header',
    ]
    hbytes = ('\n'.join(header) + '\n').encode('ascii')
    # Standard 3DGS encoding: opacity = logit(p), scale = log(linear scale).
    p = np.clip(np.asarray(opacities, dtype=np.float64), 1e-6, 1.0 - 1e-6)
    opacity_logit = np.log(p / (1.0 - p)).astype(np.float32)
    scales_log = np.log(np.maximum(np.asarray(scales, dtype=np.float64), 1e-12)).astype(np.float32)
    data = np.concatenate([means, dc, opacity_logit[:, None], scales_log, quats], axis=1).astype('<f4')
    with open(path, 'wb') as f:
        f.write(hbytes)
        f.write(data.tobytes())
    return n


def read_3dgs_ply(path):
    f = open(path, 'rb')
    hdr = b''
    while b'end_header' not in hdr:
        chunk = f.read(1)
        if not chunk:
            raise RuntimeError('bad ply')
        hdr += chunk
    hdr += f.readline()
    txt = hdr.decode('ascii')
    lines = txt.splitlines()
    n = int([l for l in lines if l.startswith('element vertex')][0].split()[-1])
    props = []
    for l in lines:
        if l.startswith('property'):
            p = l.split()
            if p[1] != 'float':
                raise RuntimeError('only float32 PLY supported')
            props.append(p[-1])
    data = np.frombuffer(f.read(), dtype='<f4', count=n * len(props)).reshape(n, len(props))
    f.close()
    c = {k: i for i, k in enumerate(props)}
    out = {
        'means': data[:, [c['x'], c['y'], c['z']]].astype(np.float64),
        'dc': data[:, [c['f_dc_0'], c['f_dc_1'], c['f_dc_2']]].astype(np.float64),
        'opacity_logit': data[:, c['opacity']].astype(np.float64),
        'scale_log': data[:, [c['scale_0'], c['scale_1'], c['scale_2']]].astype(np.float64),
        'quats': data[:, [c['rot_0'], c['rot_1'], c['rot_2'], c['rot_3']]].astype(np.float64),
    }
    return out


def rotmat_to_quat_wxyz(R):
    """3x3 (or N,3,3) rotation matrix -> w,x,y,z quaternion(s), robust branchless."""
    R = np.asarray(R, dtype=np.float64)
    single = R.ndim == 2
    if single:
        R = R[None]
    N = R.shape[0]
    q = np.zeros((N, 4), np.float64)
    tr = R[:, 0, 0] + R[:, 1, 1] + R[:, 2, 2]
    for i in range(N):
        r = R[i]
        t = tr[i]
        if t > 0:
            s = np.sqrt(t + 1.0) * 2
            w = 0.25 * s
            x = (r[2, 1] - r[1, 2]) / s
            y = (r[0, 2] - r[2, 0]) / s
            z = (r[1, 0] - r[0, 1]) / s
        elif r[0, 0] > r[1, 1] and r[0, 0] > r[2, 2]:
            s = np.sqrt(1.0 + r[0, 0] - r[1, 1] - r[2, 2]) * 2
            w = (r[2, 1] - r[1, 2]) / s
            x = 0.25 * s
            y = (r[0, 1] + r[1, 0]) / s
            z = (r[0, 2] + r[2, 0]) / s
        elif r[1, 1] > r[2, 2]:
            s = np.sqrt(1.0 + r[1, 1] - r[0, 0] - r[2, 2]) * 2
            w = (r[0, 2] - r[2, 0]) / s
            x = (r[0, 1] + r[1, 0]) / s
            y = 0.25 * s
            z = (r[1, 2] + r[2, 1]) / s
        else:
            s = np.sqrt(1.0 + r[2, 2] - r[0, 0] - r[1, 1]) * 2
            w = (r[1, 0] - r[0, 1]) / s
            x = (r[0, 2] + r[2, 0]) / s
            y = (r[1, 2] + r[2, 1]) / s
            z = 0.25 * s
        q[i] = [w, x, y, z]
        q[i] /= np.linalg.norm(q[i])
    return q[0] if single else q


def quat_mul_wxyz(a, b):
    """Hamilton product a*b for (...,4) wxyz arrays."""
    aw, ax, ay, az = a[..., 0], a[..., 1], a[..., 2], a[..., 3]
    bw, bx, by, bz = b[..., 0], b[..., 1], b[..., 2], b[..., 3]
    return np.stack([
        aw * bw - ax * bx - ay * by - az * bz,
        aw * bx + ax * bw + ay * bz - az * by,
        aw * by - ax * bz + ay * bw + az * bx,
        aw * bz + ax * by - ay * bx + az * bw,
    ], axis=-1)


def transform_gaussians(means, log_scales, quats, R, s, t):
    """Apply p' = s R p + t to standard 3DGS parameters (R proper rotation).
    Returns new means, log_scales, quats (wxyz)."""
    R = np.asarray(R, dtype=np.float64); t = np.asarray(t, dtype=np.float64)
    new_means = (s * (means @ R.T)) + t
    new_log_scales = np.asarray(log_scales, np.float64) + np.log(s)
    qR = rotmat_to_quat_wxyz(R)
    qnew = quat_mul_wxyz(np.broadcast_to(qR, quats.shape), quats)
    qnew /= np.maximum(np.linalg.norm(qnew, axis=1, keepdims=True), 1e-12)
    # canonical sign w>=0 for readability
    qnew[qnew[:, 0] < 0] *= -1.0
    return new_means, new_log_scales, qnew


def transform_viewmats(viewmats, R, t):
    """Apply world transform p' = R p + t to camera viewmats (world->cam), returns new viewmats."""
    Rinv = R.T
    tnew = -Rinv @ t
    out = []
    for V in viewmats:
        Vn = np.eye(4); Vn[:3, :3] = V[:3, :3] @ Rinv; Vn[:3, 3] = V[:3, :3] @ tnew + V[:3, 3]
        out.append(Vn)
    return out

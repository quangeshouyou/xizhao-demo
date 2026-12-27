# -*- coding: utf-8 -*-
"""犀照本地写实画像引擎（离线，照片级写实）

基于开源 Stable Diffusion 1.5 写实模型（Realistic Vision V5.1 + sd-vae-ft-mse），
在本地 GPU（CUDA）上由文本提示词生成照片级写实仿真画像 / 现场还原图，或对本地拼图做图生图精修。
由犀照后端按需自动拉起（`python portrait_engine.py --port 8779`），仅监听 127.0.0.1。

HTTP 接口：
  GET  /health   -> {ok, loaded, cuda, device, pid}
  POST /render   {prompt, negative_prompt?, width?, height?, steps?, guidance?, seed?, init_image_b64?, strength?}
                 -> {ok, image_b64(PNG), seed, width, height, steps, guidance, mode, model, elapsed_ms}

环境变量：PORTRAIT_SD_MODEL（默认 SG161222/Realistic_Vision_V5.1_noVAE）、
          PORTRAIT_SD_VAE（默认 stabilityai/sd-vae-ft-mse）、HF_ENDPOINT（默认 https://hf-mirror.com）。
模型权重仅首次从镜像站下载并缓存于本机（HF 缓存目录），之后完全离线运行。
"""
import argparse
import base64
import io
import json
import os
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

os.environ.setdefault('HF_ENDPOINT', 'https://hf-mirror.com')
os.environ.setdefault('PYTORCH_CUDA_ALLOC_CONF', 'expandable_segments:True')

DEFAULT_MODEL = 'SG161222/Realistic_Vision_V5.1_noVAE'
DEFAULT_VAE = 'stabilityai/sd-vae-ft-mse'
DEFAULT_NEG = (
    'cartoon, illustration, painting, drawing, sketch, anime, 3d render, cgi, doll, plastic, '
    'lowres, blurry, out of focus, deformed, disfigured, bad anatomy, bad proportions, '
    'extra limbs, extra fingers, mutated hands, malformed face, cross-eyed, '
    'watermark, text, letters, signs, logo, border, frame, signature, child, toddler, kid, anime, cartoon, 3d render, cgi, doll, plastic skin, airbrushed'
)

_state = {
    'pipe': None, 'i2i': None, 'loaded': False, 'load_err': '',
    'lock': threading.Lock(), 'load_lock': threading.Lock(),
    'model': DEFAULT_MODEL, 'model_name': 'RealisticVision_V5.1', 'device': 'cpu', 'cuda': False
}


def _snapshot(repo, allow=None):
    # 优先直接使用本机 HF 缓存快照目录（离线可用，不依赖 Hub 联网校验）
    hub = os.environ.get('HF_HOME') or os.path.join(os.path.expanduser('~'), '.cache', 'huggingface')
    base = os.path.join(hub, 'hub', 'models--' + repo.replace('/', '--'), 'snapshots')
    if os.path.isdir(base):
        for d in sorted(os.listdir(base)):
            full = os.path.join(base, d)
            if not os.path.isdir(full):
                continue
            if allow:
                if all(os.path.exists(os.path.join(full, p)) for p in allow):
                    return full
            elif os.path.exists(os.path.join(full, 'model_index.json')) or os.path.exists(os.path.join(full, 'config.json')):
                return full
    from huggingface_hub import snapshot_download
    try:
        return snapshot_download(repo, local_files_only=True, allow_patterns=allow)
    except Exception:
        return snapshot_download(repo, allow_patterns=allow)


def load_pipe(model_id=None, vae_id=None):
    with _state['load_lock']:
        if _state['loaded'] and _state['pipe'] is not None:
            return _state['pipe']
        import torch
        from diffusers import StableDiffusionPipeline, StableDiffusionImg2ImgPipeline, AutoencoderKL, DPMSolverMultistepScheduler

        model_id = model_id or os.environ.get('PORTRAIT_SD_MODEL', DEFAULT_MODEL)
        vae_id = vae_id or os.environ.get('PORTRAIT_SD_VAE', DEFAULT_VAE)
        mpath = _snapshot(model_id)
        vpath = _snapshot(vae_id, ['config.json', 'diffusion_pytorch_model.safetensors'])
        vae = AutoencoderKL.from_pretrained(vpath, torch_dtype=torch.float16, local_files_only=True)
        kw = dict(vae=vae, torch_dtype=torch.float16, safety_checker=None, feature_extractor=None, requires_safety_checker=False)

        pipe = None
        candidates = []
        if os.path.exists(os.path.join(mpath, 'unet', 'diffusion_pytorch_model.fp16.safetensors')):
            candidates.append(dict(variant='fp16'))
        candidates.append(dict())
        last_err = None
        for extra in candidates:
            try:
                pipe = StableDiffusionPipeline.from_pretrained(mpath, local_files_only=True, **extra, **kw)
                break
            except Exception as e:  # 依次尝试不同权重变体
                last_err = e
                pipe = None
        if pipe is None:
            raise RuntimeError('加载扩散模型失败：%s' % (str(last_err)[:300],))

        try:
            pipe.scheduler = DPMSolverMultistepScheduler.from_config(
                pipe.scheduler.config, use_karras_sigmas=True, algorithm_type='dpmsolver++')
        except Exception:
            pass

        use_cuda = torch.cuda.is_available()
        _state['device'] = 'cuda' if use_cuda else 'cpu'
        _state['cuda'] = use_cuda
        pipe = pipe.to(_state['device'])
        try:
            pipe.enable_attention_slicing()
        except Exception:
            pass
        try:
            pipe.enable_vae_slicing()
        except Exception:
            pass
        try:
            torch.backends.cuda.matmul.allow_tf32 = True
        except Exception:
            pass

        try:
            i2i = StableDiffusionImg2ImgPipeline(**pipe.components)
            try:
                i2i.scheduler = pipe.scheduler
            except Exception:
                pass
            i2i = i2i.to(_state['device'])
            _state['i2i'] = i2i
        except Exception:
            _state['i2i'] = None

        _state['pipe'] = pipe
        _state['loaded'] = True
        _state['load_err'] = ''
        _state['model'] = model_id
        _state['model_name'] = 'RealisticVision_V5.1+sd-vae-ft-mse' if 'Realistic' in model_id else model_id
        return pipe


def render(req):
    import torch
    from PIL import Image

    prompt = str(req.get('prompt') or '').strip()
    if not prompt:
        return {'ok': False, 'error': '缺少 prompt'}
    try:
        pipe = load_pipe()
    except Exception as e:
        _state['load_err'] = str(e)[:300]
        return {'ok': False, 'error': '本地写实引擎加载失败：%s' % (str(e)[:300],)}

    neg = str(req.get('negative_prompt') or DEFAULT_NEG)
    try:
        width = int(req.get('width') or 512)
        height = int(req.get('height') or 512)
    except Exception:
        width, height = 512, 512
    width = max(384, min(768, (width // 64) * 64))
    height = max(384, min(768, (height // 64) * 64))
    try:
        steps = max(4, min(50, int(req.get('steps') or 26)))
    except Exception:
        steps = 26
    try:
        guidance = float(req.get('guidance') or 6.0)
    except Exception:
        guidance = 6.0
    guidance = max(1.0, min(15.0, guidance))
    seed = req.get('seed')
    if seed is None or seed == '':
        seed = int(time.time() * 1000) % 2147483647
    seed = int(seed) & 0x7fffffff
    init_b64 = str(req.get('init_image_b64') or '')
    strength = float(req.get('strength') or 0.62)
    strength = max(0.12, min(0.95, strength))

    device = _state['device']
    gen = torch.Generator(device=device).manual_seed(seed)
    t0 = time.time()
    try:
        want_hires = bool(req.get('hires'))
        with _state['lock']:
            if init_b64:
                raw = base64.b64decode(init_b64.split(',', 1)[-1])
                im = Image.open(io.BytesIO(raw)).convert('RGB')
                # 等比缩放居中裁剪到目标尺寸，保持构图
                sw, sh = im.size
                scale = max(width / float(sw), height / float(sh))
                nw, nh = max(width, int(sw * scale + 0.5)), max(height, int(sh * scale + 0.5))
                im = im.resize((nw, nh), Image.LANCZOS)
                left = (nw - width) // 2
                top = (nh - height) // 2
                im = im.crop((left, top, left + width, top + height))
                runner = _state.get('i2i')
                if runner is not None:
                    try:
                        out = runner(prompt=prompt, negative_prompt=neg, image=im, strength=strength,
                                     num_inference_steps=steps, guidance_scale=guidance, generator=gen).images[0]
                    except Exception as e_o1:
                        if 'out of memory' not in str(e_o1).lower():
                            raise
                        try:
                            torch.cuda.empty_cache()
                        except Exception:
                            pass
                        im2 = im.resize((448, 448), Image.LANCZOS)
                        out = runner(prompt=prompt, negative_prompt=neg, image=im2, strength=strength,
                                     num_inference_steps=max(10, steps - 8), guidance_scale=guidance, generator=gen).images[0]
                        width, height = 448, 448
                else:
                    out = pipe(prompt=prompt, negative_prompt=neg, width=width, height=height,
                               num_inference_steps=steps, guidance_scale=guidance, generator=gen).images[0]
            else:
                try:
                    out = pipe(prompt=prompt, negative_prompt=neg, width=width, height=height,
                               num_inference_steps=steps, guidance_scale=guidance, generator=gen).images[0]
                except Exception as e_o2:
                    if 'out of memory' not in str(e_o2).lower():
                        raise
                    try:
                        torch.cuda.empty_cache()
                    except Exception:
                        pass
                    width = height = 448
                    out = pipe(prompt=prompt, negative_prompt=neg, width=width, height=height,
                               num_inference_steps=max(10, steps - 10), guidance_scale=guidance, generator=gen).images[0]
                # 高清精修（Hires fix）：仅在显存余量充足时做 1.25 倍低强度图生图，避免 6GB 显存耗尽卡死
                runner_hi = _state.get('i2i')
                if want_hires and runner_hi is not None and width <= 640 and height <= 640:
                    enough = False
                    try:
                        if _state.get('cuda'):
                            free_b, _tot = torch.cuda.mem_get_info()
                            enough = free_b > 1400 * 1024 * 1024
                        else:
                            enough = False
                    except Exception:
                        enough = False
                    if enough:
                        tw = min(640, max(512, (width * 5 // 4 // 64) * 64))
                        th = min(640, max(512, (height * 5 // 4 // 64) * 64))
                        hi = out.resize((tw, th), Image.LANCZOS)
                        try:
                            out2 = runner_hi(prompt=prompt, negative_prompt=neg, image=hi, strength=0.28,
                                             num_inference_steps=12, guidance_scale=guidance, generator=gen).images[0]
                            out = out2
                            width, height = tw, th
                        except Exception:
                            pass
            try:
                if _state.get('cuda'):
                    torch.cuda.empty_cache()
            except Exception:
                pass
    except Exception as e:
        try:
            if torch.cuda.is_available():
                torch.cuda.empty_cache()
        except Exception:
            pass
        return {'ok': False, 'error': '生成失败：%s' % (str(e)[:360],)}

    buf = io.BytesIO()
    out.save(buf, format='PNG')
    b64 = base64.b64encode(buf.getvalue()).decode('ascii')
    return {
        'ok': True, 'image_b64': b64, 'seed': seed, 'width': width, 'height': height,
        'steps': steps, 'guidance': guidance,
        'mode': 'image-to-image' if init_b64 else 'text-to-image',
        'model': _state['model_name'], 'elapsed_ms': int((time.time() - t0) * 1000)
    }


class Handler(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'

    def log_message(self, *args):
        pass

    def _json(self, code, obj):
        body = json.dumps(obj, ensure_ascii=False).encode('utf-8')
        self.send_response(code)
        self.send_header('Content-Type', 'application/json; charset=utf-8')
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        if self.path.startswith('/health'):
            self._json(200, {
                'ok': True, 'loaded': bool(_state['loaded']), 'cuda': bool(_state['cuda']),
                'device': _state['device'], 'model': _state['model'],
                'load_err': _state['load_err'], 'pid': os.getpid()
            })
        else:
            self._json(404, {'ok': False, 'error': 'not found'})

    def do_POST(self):
        if not self.path.startswith('/render'):
            self._json(404, {'ok': False, 'error': 'not found'})
            return
        try:
            n = int(self.headers.get('Content-Length') or 0)
            raw = self.rfile.read(n) if n > 0 else b'{}'
            req = json.loads(raw.decode('utf-8') or '{}')
            res = render(req)
        except Exception as e:
            res = {'ok': False, 'error': str(e)[:400]}
        self._json(200, res)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--port', type=int, default=8779)
    ap.add_argument('--host', default='127.0.0.1')
    ap.add_argument('--model', default=None)
    ap.add_argument('--vae', default=None)
    ap.add_argument('--preload', action='store_true')
    args = ap.parse_args()
    if os.environ.get('PORTRAIT_SD_MODEL'):
        args.model = args.model or os.environ.get('PORTRAIT_SD_MODEL')
    if os.environ.get('PORTRAIT_SD_VAE'):
        args.vae = args.vae or os.environ.get('PORTRAIT_SD_VAE')
    if args.preload:
        try:
            load_pipe(args.model, args.vae)
            print('model loaded', flush=True)
        except Exception as e:
            print('preload failed:', e, flush=True)
    srv = ThreadingHTTPServer((args.host, args.port), Handler)
    srv.daemon_threads = True
    print('portrait_engine listening on %s:%d' % (args.host, args.port), flush=True)
    try:
        srv.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == '__main__':
    main()

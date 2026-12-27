# -*- coding: utf-8 -*-
"""基于多角度照片理解 + SfM/3DGS 对齐房间坐标，生成语义化 3D 房间模型（几何+照片材质图集）。
输出：room_model/atlas.png + room_model/mesh.json（3DGS raw 坐标，前端用同一映射叠加渲染）。
"""
import os, json, math, random
import numpy as np
from PIL import Image, ImageDraw, ImageOps, ImageFilter

SRC = r'E:\yixiang\room_recon'
OUT = r'E:\yixiang\room_model'
os.makedirs(OUT, exist_ok=True)

# ---------- 房间边界（3DGS raw 坐标，来自对齐报告） ----------
X0, X1 = -2.6802, 1.6725
Y0, Y1 = -1.5205, 1.0049   # floor, ceiling
Z0, Z1 = -1.8664, 1.8794   # curtain wall(-Z) / door wall(+Z)

def load_tex(n): return Image.open(os.path.join(SRC, n)).convert('RGB')

# ---------- 从真实照片贴图中裁剪/生成材质 ----------
atlas = Image.new('RGB', (2048, 2048), (200, 200, 196))
REG = {}
AW, AH = atlas.size
def put(name, img, rect):
    x, y, w, h = rect
    im = img.convert('RGB').resize((w, h), Image.LANCZOS)
    atlas.paste(im, (x, y))
    REG[name] = (x/AW, y/AH, (x+w)/AW, (y+h)/AH)

wall0 = load_tex('tex_wall_0.png'); wall1 = load_tex('tex_wall_1.png')
wall2 = load_tex('tex_wall_2.png'); wall3 = load_tex('tex_wall_3.png')
floor_t = load_tex('tex_floor.png'); ceil_t = load_tex('tex_ceiling.png')

# 墙面漆：从照片墙面取平均色 + 轻微颗粒
arr = np.asarray(wall3.crop((180, 190, 460, 500)), dtype=np.float32)
wall_col = arr.reshape(-1, 3).mean(axis=0)
rng = np.random.default_rng(7)
noise = rng.normal(0, 3.0, (512, 512, 1))
wall_img = Image.fromarray(np.clip(wall_col[None, None, :] + noise, 0, 255).astype(np.uint8))
put('wall', wall_img, (0, 0, 512, 512))
# 天花板
ce_col = np.asarray(ceil_t.crop((40, 40, 260, 200)), dtype=np.float32).reshape(-1, 3).mean(axis=0)
ceil_img = Image.fromarray(np.clip(ce_col[None, None, :] + rng.normal(0, 2.0, (512, 512, 1)), 0, 255).astype(np.uint8))
put('ceiling', ceil_img, (512, 0, 512, 512))
# 地面瓷砖：从照片地面区域裁一块做地砖
flo = floor_t.crop((700, 470, 1010, 700)).resize((256, 256), Image.LANCZOS)
tile = Image.new('RGB', (512, 512))
for iy in range(2):
    for ix in range(2):
        tile.paste(flo.resize((256, 256)), (ix*256, iy*256))
d = ImageDraw.Draw(tile)
for i in range(0, 513, 256):
    d.line([(i, 0), (i, 512)], fill=(150, 148, 144), width=3)
    d.line([(0, i), (512, i)], fill=(150, 148, 144), width=3)
put('floor', tile, (1024, 0, 512, 512))
# 窗帘（真实照片：紫色/米色竖条 + 顶部花边）
cur = wall2.crop((16, 0, 720, 680))
put('curtain', cur, (1536, 0, 512, 768))
# 床单条纹 / 红色被子 / 地面取自俯拍照片
put('sheet', floor_t.crop((20, 290, 230, 520)), (0, 512, 256, 256))
put('blanket', floor_t.crop((260, 300, 680, 520)), (256, 512, 256, 256))
# 床头木纹（真实床头照片）
put('wood', wall0.crop((320, 430, 700, 590)), (512, 512, 384, 256))
# 门（真实门照片）
put('door', wall3.crop((596, 8, 908, 668)), (896, 512, 256, 512))
# 白色柜体/抽屉面板
put('wardrobe', wall1.crop((392, 566, 626, 706)), (0, 768, 384, 384))
# 显示器画面
put('monitor', wall1.crop((468, 438, 586, 526)), (384, 768, 192, 144))
# 挂画（真实照片）
put('painting_ornate', wall0.crop((300, 12, 730, 360)), (576, 768, 384, 320))
put('painting_floral', wall3.crop((8, 8, 160, 150)), (960, 768, 192, 192))
# 吸顶灯（真实照片）
put('lamp', ceil_t.crop((430, 250, 640, 460)), (1152, 768, 192, 192))
# 顶柜衣物杂乱区
put('clutter', wall1.crop((388, 70, 630, 280)), (1344, 768, 256, 256))
# 金属/塑料（健身车）与深色木
put('metal', Image.new('RGB', (128, 128), (205, 210, 218)), (0, 1152, 128, 128))
put('blue', Image.new('RGB', (128, 128), (52, 116, 190)), (128, 1152, 128, 128))
put('darkwood', Image.new('RGB', (256, 256), (88, 54, 36)), (256, 1152, 256, 256))
# 枕头布料
put('pillow', floor_t.crop((40, 120, 260, 260)), (512, 1152, 256, 256))
atlas.save(os.path.join(OUT, 'atlas.png'))

# ---------- 网格构建 ----------
V, N, UV, COL, IDX = [], [], [], [], []
def add_vertex(p, n, uv, col=(1,1,1)):
    V.append([float(p[0]), float(p[1]), float(p[2])])
    N.append([float(n[0]), float(n[1]), float(n[2])])
    UV.append([float(uv[0]), float(uv[1])])
    COL.append([float(col[0]), float(col[1]), float(col[2])])
    return len(V) - 1
def sub(a, b): return (a[0]-b[0], a[1]-b[1], a[2]-b[2])
def cross(a, b): return (a[1]*b[2]-a[2]*b[1], a[2]*b[0]-a[0]*b[2], a[0]*b[1]-a[1]*b[0])
def norm(a):
    l = math.sqrt(a[0]*a[0]+a[1]*a[1]+a[2]*a[2]) or 1.0
    return (a[0]/l, a[1]/l, a[2]/l)
def rect_uv(name, u=None, v=None):
    r = REG[name]
    u = 0.5 if u is None else u
    v = 0.5 if v is None else v
    return (r[0] + (r[2]-r[0])*u, r[1] + (r[3]-r[1])*v)
def add_quad(p0, p1, p2, p3, tex, tint=(1,1,1), flip_u=False, flip_v=False, uv_override=None):
    """p0=TL, p1=TR, p2=BR, p3=BL (按法线朝外/朝内一致)，UV 映射整块贴图"""
    e1 = sub(p1, p0); e2 = sub(p3, p0)
    n = norm(cross(e1, e2))
    uv = [(0,0),(1,0),(1,1),(0,1)] if uv_override is None else uv_override
    def m(u, v):
        uu = 1-u if flip_u else u
        vv = 1-v if flip_v else v
        return rect_uv(tex, uu, vv)
    i0 = add_vertex(p0, n, m(*uv[0]), tint); i1 = add_vertex(p1, n, m(*uv[1]), tint)
    i2 = add_vertex(p2, n, m(*uv[2]), tint); i3 = add_vertex(p3, n, m(*uv[3]), tint)
    IDX.extend([i0, i1, i2, i0, i2, i3])
def add_box(x0, x1, y0, y1, z0, z1, tex, top=None, bottom=None, tint=(1,1,1), faces=None):
    """轴对齐盒；faces 可指定 dict(+x,-x,+y,-y,+z,-z -> tex)"""
    F = faces or {}
    tx = {k: F.get(k, tex) for k in ['+x','-x','+y','-y','+z','-z']}
    if top: tx['+y'] = top
    if bottom: tx['-y'] = bottom
    add_quad((x0,y1,z1),(x1,y1,z1),(x1,y1,z0),(x0,y1,z0), tx['+y'], tint)      # top (+y) TL(x0,z1)
    add_quad((x0,y0,z0),(x1,y0,z0),(x1,y0,z1),(x0,y0,z1), tx['-y'], tint)      # bottom
    add_quad((x1,y1,z1),(x1,y1,z0),(x1,y0,z0),(x1,y0,z1), tx['+x'], tint)      # +x
    add_quad((x0,y1,z0),(x0,y1,z1),(x0,y0,z1),(x0,y0,z0), tx['-x'], tint)      # -x
    add_quad((x1,y1,z1),(x0,y1,z1),(x0,y0,z1),(x1,y0,z1), tx['+z'], tint)      # +z
    add_quad((x0,y1,z0),(x1,y1,z0),(x1,y0,z0),(x0,y0,z0), tx['-z'], tint)      # -z
def add_grid_surface(fn, nx, ny, tex, tint=(1,1,1), colfn=None, flip=False):
    """fn(s,t)->(x,y,z) s,t in 0..1；s 左→右，t 上→下；自动计算平滑法线，双面材质靠 shader 翻面"""
    pts = [[fn(i/nx, j/ny) for i in range(nx+1)] for j in range(ny+1)]
    def P(i,j): return pts[j][i]
    base = len(V)
    for j in range(ny+1):
        for i in range(nx+1):
            i0=max(0,i-1); i1=min(nx,i+1); j0=max(0,j-1); j1=min(ny,j+1)
            du = sub(P(i1,j), P(i0,j)); dv = sub(P(i,j1), P(i,j0))
            n = norm(cross(du, dv))
            if flip: n = (-n[0], -n[1], -n[2])
            s = i/nx; t = j/ny
            uvx = 1-s if flip else s; uvy = t
            col = colfn(s,t) if colfn else tint
            add_vertex(P(i,j), n, rect_uv(tex, uvx, uvy), col)
    for j in range(ny):
        for i in range(nx):
            a=base+j*(nx+1)+i; b=a+1; c=a+(nx+1); dd=c+1
            if flip: IDX.extend([a,c,b, b,c,dd])
            else: IDX.extend([a,b,c, b,dd,c])
def add_tube(p0, p1, r, tex, tint=(1,1,1), seg=8):
    p0=np.array(p0,float); p1=np.array(p1,float)
    axis=p1-p0; L=np.linalg.norm(axis)
    if L<1e-6: return
    axis/=L
    tmp=np.array([0,0,1.0]) if abs(axis[2])<0.9 else np.array([1.0,0,0])
    u=np.cross(axis,tmp); u/=np.linalg.norm(u); v=np.cross(axis,u)
    for i in range(seg):
        a0=2*math.pi*i/seg; a1=2*math.pi*(i+1)/seg
        n0=u*math.cos(a0)+v*math.sin(a0); n1=u*math.cos(a1)+v*math.sin(a1)
        q0=p0+n0*r; q1=p0+n1*r; q2=p1+n1*r; q3=p1+n0*r
        i0=add_vertex(q0, n0, rect_uv(tex,0,0), tint); i1=add_vertex(q1, n1, rect_uv(tex,1,0), tint)
        i2=add_vertex(q2, n1, rect_uv(tex,1,1), tint); i3=add_vertex(q3, n0, rect_uv(tex,0,1), tint)
        IDX.extend([i0,i1,i2, i0,i2,i3])
def add_sphere(c, rx, ry, rz, tex, tint=(1,1,1), seg=18, ring=12, colfn=None):
    cx,cy,cz=c
    base=len(V)
    for j in range(ring+1):
        th=math.pi*j/ring
        for i in range(seg+1):
            ph=2*math.pi*i/seg
            nx=math.sin(th)*math.cos(ph); ny=math.cos(th); nz=math.sin(th)*math.sin(ph)
            p=(cx+nx*rx, cy+ny*ry, cz+nz*rz)
            n=norm((nx/rx, ny/ry, nz/rz)) if rx*ry*rz>0 else (nx,ny,nz)
            col=colfn(i/seg,j/ring) if colfn else tint
            add_vertex(p, n, rect_uv(tex, i/seg, j/ring), col)
    for j in range(ring):
        for i in range(seg):
            a=base+j*(seg+1)+i; b=a+1; c=a+(seg+1); dd=c+1
            IDX.extend([a,b,c, b,dd,c])
def add_frame_picture(px, py, pz, axis, w, h, tex, frame_th=0.045, depth=0.035, frame_col=(0.18,0.12,0.08), face=1):
    """axis: 'x' 表示贴在 x 常量墙上(朝 -x 或 +x, face=±1)，'z' 表示贴在 z 墙上(朝 -z/+z)"""
    if axis == 'x':
        x = px; y0, y1 = py-h/2, py+h/2; z0, z1 = pz-w/2, pz+w/2
        xx = x + face*depth
        if face < 0:  # 画朝 -x
            add_quad((x, y1, z0), (x, y1, z1), (x, y0, z1), (x, y0, z0), tex)  # 画面朝 -x? 顺序使 UV 正向
            # 画框四条
            add_box(x+depth*0.2 if face<0 else x, x, y1, y1+frame_th, z0-frame_th, z1+frame_th, 'wood', tint=frame_col)
        # 用通用 box 做画框与画面（画面略突出于墙面）
    # 简化实现：画框盒 + 前一薄片画面
    if axis == 'x':
        x_face = px + face*0.02
        add_box(x_face - (0.02 if face>0 else 0.0), x_face + (0.02 if face<0 else 0.0), py-h/2-0.04, py+h/2+0.04, pz-w/2-0.04, pz+w/2+0.04, 'darkwood', faces={'+x' if face>0 else '-x': 'painting_ornate' if tex=='painting_ornate' else 'darkwood'})
        # 实际画面贴图：在朝内一面贴满
        if face > 0:
            add_quad((x_face+0.022, py+h/2, pz+w/2), (x_face+0.022, py+h/2, pz-w/2), (x_face+0.022, py-h/2, pz-w/2), (x_face+0.022, py-h/2, pz+w/2), tex)
        else:
            add_quad((x_face-0.022, py+h/2, pz-w/2), (x_face-0.022, py+h/2, pz+w/2), (x_face-0.022, py-h/2, pz+w/2), (x_face-0.022, py-h/2, pz-w/2), tex)
    else:
        z_face = pz + face*0.02
        if face > 0:
            add_quad((px+w/2, py+h/2, z_face+0.022), (px-w/2, py+h/2, z_face+0.022), (px-w/2, py-h/2, z_face+0.022), (px+w/2, py-h/2, z_face+0.022), tex)
            add_box(px-w/2-0.04, px+w/2+0.04, py-h/2-0.04, py+h/2+0.04, z_face, z_face+0.02, 'darkwood')
        else:
            add_quad((px-w/2, py+h/2, z_face-0.022), (px+w/2, py+h/2, z_face-0.022), (px+w/2, py-h/2, z_face-0.022), (px-w/2, py-h/2, z_face-0.022), tex)
            add_box(px-w/2-0.04, px+w/2+0.04, py-h/2-0.04, py+h/2+0.04, z_face-0.02, z_face, 'darkwood')

# ===== 1. 房间外壳 =====
# 地面（瓷砖）
add_quad((X0, Y0, Z1), (X1, Y0, Z1), (X1, Y0, Z0), (X0, Y0, Z0), 'floor')
# 天花板
add_quad((X0, Y1, Z0), (X1, Y1, Z0), (X1, Y1, Z1), (X0, Y1, Z1), 'ceil_placeholder' if False else 'ceiling')
# 四壁（朝内）
# -x 墙（衣柜墙，内法线 +x）
add_quad((X0, Y1, Z1), (X0, Y1, Z0), (X0, Y0, Z0), (X0, Y0, Z1), 'wall')
# +x 墙（床头墙，内法线 -x）
add_quad((X1, Y1, Z0), (X1, Y1, Z1), (X1, Y0, Z1), (X1, Y0, Z0), 'wall')
# -z 墙（窗帘墙，内法线 +z）
add_quad((X0, Y1, Z0), (X1, Y1, Z0), (X1, Y0, Z0), (X0, Y0, Z0), 'wall')
# +z 墙（门墙，内法线 -z）
add_quad((X1, Y1, Z1), (X0, Y1, Z1), (X0, Y0, Z1), (X1, Y0, Z1), 'wall')
# 踢脚线
for (a,b,c,d) in [((X0,Y0,Z1),(X1,Y0,Z1),(X1,Y0+0.08,Z1),(X0,Y0+0.08,Z1))]:
    pass
# 窗帘（-z 墙前，褶皱曲面；真实窗帘贴图）
def curtain_fn(s,t):
    x = X0+0.10 + (X1-X0-0.20)*s
    y = Y0+0.02 + (Y1-Y0-0.04)*(1-t)
    z = Z0+0.10 + 0.055*math.sin(s*math.pi*22) + 0.015*math.sin(s*math.pi*7)
    return (x,y,z)
add_grid_surface(curtain_fn, 88, 4, 'curtain', tint=(0.94,0.93,0.96), colfn=lambda s,t:(0.86+0.14*abs(math.sin(s*math.pi*22)),0.85+0.13*abs(math.sin(s*math.pi*22)),0.88+0.12*abs(math.sin(s*math.pi*22))))
# 窗帘顶部轨/帘头
add_box(X0+0.05, X1-0.05, Y1-0.10, Y1-0.02, Z0+0.04, Z0+0.14, 'darkwood', tint=(0.7,0.65,0.75))
# 窗帘侧边褶皱阴影色带
# 吸顶灯（方形 LED 灯）
lx0, lx1 = -0.55, 0.05; lz0, lz1 = 0.05, 0.65
add_box(lx0, lx1, Y1-0.035, Y1-0.005, lz0, lz1, 'lamp', faces={'+y':'lamp','-y':'lamp'}, tint=(1.0,0.98,0.94))
add_box(lx0-0.05, lx1+0.05, Y1-0.012, Y1-0.002, lz0-0.05, lz1+0.05, 'darkwood', tint=(0.85,0.82,0.78))

# ===== 2. 床（靠 +x 床头墙，中心 z≈-0.10） =====
BZ = -0.10; BW = 1.62; BL = 2.10
bx_head = X1 - 0.10; bx_foot = bx_head - BL
bz0, bz1 = BZ - BW/2, BZ + BW/2
BY_TOP = Y0 + 0.52   # 床垫上表面
# 床架 + 床垫
add_box(bx_foot-0.03, bx_head, Y0, Y0+0.30, bz0-0.04, bz1+0.04, 'darkwood')
add_box(bx_foot, bx_head-0.02, Y0+0.28, BY_TOP-0.03, bz0, bz1, 'sheet', faces={'+y':'sheet','+z':'sheet','-z':'sheet','-x':'sheet','+x':'sheet'}, tint=(0.98,98/100,0.99))
# 床头板（木质雕花 + 顶部冠）
add_box(X1-0.11, X1-0.02, Y0+0.25, Y0+1.28, bz0-0.10, bz1+0.10, 'wood', faces={'+y':'wood','-x':'wood','+z':'wood','-z':'wood'}, tint=(0.92,0.88,0.84))
add_box(X1-0.12, X1-0.01, Y0+1.26, Y0+1.38, bz0-0.14, bz1+0.14, 'wood', tint=(0.86,0.80,0.74))
add_box(X1-0.095, X1-0.075, Y0+0.42, Y0+1.12, BZ-0.42, BZ+0.42, 'wood', tint=(0.98,0.95,0.92))
# 床垫上表面（条纹床单）
add_quad((bx_head-0.02, BY_TOP, bz0), (bx_foot, BY_TOP, bz0), (bx_foot, BY_TOP, bz1), (bx_head-0.02, BY_TOP, bz1), 'sheet')
# 枕头（两只）
add_sphere((bx_head-0.38, BY_TOP+0.13, BZ-0.38), 0.34, 0.13, 0.26, 'pillow', tint=(0.95,0.95,1.0))
add_sphere((bx_head-0.38, BY_TOP+0.13, BZ+0.34), 0.34, 0.13, 0.26, 'pillow', tint=(0.93,0.93,1.0))
# 红色被子（覆盖床中后段，带褶皱）
def blanket_fn(s,t):
    x = bx_head - 0.08 - (BL-0.25)*s
    z = bz0+0.02 + (BW-0.04)*t
    edge = math.exp(-((s-0.55)**2)/0.08)
    h = 0.055 + 0.035*math.sin(s*math.pi*7+0.4)*math.sin(t*math.pi*3+0.3) + 0.02*math.sin(t*math.pi*6+s*4)
    return (x, BY_TOP+0.02+h, z)
add_grid_surface(blanket_fn, 34, 22, 'blanket', tint=(1.0,0.94,0.94))
# 被子垂下侧边（左侧 -z 简单垂布）
def drape_fn(s,t):
    x = bx_foot + (bx_head-0.15-bx_foot)*s
    z = bz0 - 0.02 - 0.03*math.sin(s*math.pi*5)
    y = BY_TOP+0.02 - 0.28*t + 0.02*math.sin(s*math.pi*9)*t
    return (x,y,z)
add_grid_surface(drape_fn, 24, 5, 'blanket', tint=(0.95,0.88,0.88))
# 毛绒玩具（粉色/紫色团）
add_sphere((bx_head-0.55, BY_TOP+0.30, BZ+0.10), 0.16, 0.18, 0.16, 'pillow', tint=(0.85,0.62,0.78))
add_sphere((bx_head-0.55, BY_TOP+0.46, BZ+0.02), 0.06, 0.10, 0.06, 'pillow', tint=(0.85,0.62,0.78))

# ===== 3. 床头墙上挂画（华丽相框） =====
add_frame_picture(X1-0.012, Y0+1.95, BZ-0.05, 'x', 0.82, 0.66, 'painting_ornate', face=-1)

# ===== 4. 门（+z 墙，左侧靠 -x 角） =====
# 门在 z=Z1 墙面，x 区间约 [-2.55,-1.62]，朝 -z
DX0, DX1 = -2.52, -1.60
DY0, DY1 = Y0, Y0+2.06
add_box(DX0-0.07, DX1+0.07, DY0, DY1+0.07, Z1-0.06, Z1, 'darkwood', tint=(0.9,0.86,0.82))
add_box(DX0, DX1, DY0, DY1, Z1-0.085, Z1-0.06, 'door', faces={'-z':'door'}, tint=(1.0,0.93,0.88))
# 门把手
add_box(DX1-0.15, DX1-0.07, DY0+0.95, DY0+1.06, Z1-0.14, Z1-0.085, 'metal', tint=(0.7,0.67,0.6))
add_sphere((DX1-0.11, DY0+1.0, Z1-0.17), 0.055, 0.055, 0.045, 'metal', tint=(0.85,0.78,0.62))
# 门墙上花画（靠 +x 上角）
add_frame_picture(1.28, Y0+2.18, Z1-0.012, 'z', 0.34, 0.34, 'painting_floral', face=-1)

# ===== 5. 衣柜/书架+抽屉+VFD（-x 墙）=====
WZ0, WZ1 = -1.25, 0.45
add_box(X0+0.02, X0+0.44, Y0, Y0+1.72, WZ0, WZ1, 'wardrobe', faces={'+x':'wardrobe','+y':'wardrobe','+z':'wardrobe','-z':'wardrobe'}, tint=(0.96,0.94,0.9))
# 开放格（上方墙柜，带衣物杂乱照片）
add_box(X0+0.02, X0+0.34, Y0+1.75, Y0+2.30, WZ0+0.10, WZ1-0.05, 'clutter', faces={'+x':'clutter','+y':'wood','+z':'wood','-z':'wood','-x':'wood'}, tint=(0.95,0.93,0.9))
# 抽屉面板 + 拉手
for k in range(3):
    yy = Y0+0.16 + k*0.24
    add_box(X0+0.445, X0+0.47, yy, yy+0.20, WZ0+0.08, WZ1-0.08, 'wardrobe', tint=(0.99,0.97,0.93))
    add_box(X0+0.47, X0+0.49, yy+0.08, yy+0.12, WZ0+0.42, WZ1-0.42, 'metal', tint=(0.8,0.8,0.82))
# 显示器/电视（放在柜面上方）
add_box(X0+0.12, X0+0.185, Y0+1.08, Y0+1.48, -0.55, -0.05, 'darkwood', faces={'-x':'darkwood'}, tint=(0.7,0.7,0.72))
add_quad((X0+0.19, Y0+1.46, -0.08), (X0+0.19, Y0+1.46, -0.52), (X0+0.19, Y0+1.12, -0.52), (X0+0.19, Y0+1.12, -0.08), 'monitor')
add_box(X0+0.10, X0+0.24, Y0+1.04, Y0+1.08, -0.50, -0.10, 'darkwood', tint=(0.6,0.6,0.62))
# 柜上杂物盒/衣物
add_box(X0+0.16, X0+0.40, Y0+1.72, Y0+1.84, WZ0+0.30, WZ0+0.65, 'clutter', tint=(0.9,0.9,0.92))
# 墙上小海报（-x 墙，靠 +z 侧）
add_frame_picture(X0+0.012, Y0+1.35, 1.05, 'x', 0.26, 0.36, 'painting_floral', face=1)

# ===== 6. 矮柜/抽屉柜（+z 门墙右侧靠 +x） =====
add_box(0.55, 1.42, Y0, Y0+0.92, Z1-0.48, Z1-0.03, 'wardrobe', faces={'-z':'wardrobe','+x':'wardrobe','-x':'wardrobe','+y':'wood'}, tint=(0.95,0.93,0.9))
add_box(0.60, 1.37, Y0+0.25, Y0+0.85, Z1-0.50, Z1-0.48, 'wardrobe', tint=(0.99,0.97,0.93))
add_box(0.63, 1.34, Y0+0.47, Y0+0.51, Z1-0.53, Z1-0.50, 'metal', tint=(0.85,0.85,0.88))
# 柜上杂物
add_box(0.66, 1.12, Y0+0.92, Y0+1.12, Z1-0.44, Z1-0.10, 'clutter', tint=(0.92,0.92,0.95))
add_box(0.80, 1.18, Y0+0.92, Y0+1.18, Z1-0.30, Z1-0.02, 'blue', tint=(0.85,0.9,1.0))

# ===== 7. 健身车（门墙前，x≈0.1..0.9, z≈Z1-0.9） =====
BX, BZ2 = 0.30, Z1-0.85
# 底座
add_tube((BX-0.35, Y0+0.05, BZ2-0.30), (BX+0.35, Y0+0.05, BZ2-0.30), 0.035, 'metal', tint=(0.82,0.84,0.88))
add_tube((BX-0.30, Y0+0.05, BZ2+0.32), (BX+0.30, Y0+0.05, BZ2+0.32), 0.035, 'metal', tint=(0.82,0.84,0.88))
add_tube((BX, Y0+0.05, BZ2-0.30), (BX, Y0+0.05, BZ2+0.32), 0.04, 'metal', tint=(0.78,0.8,0.84))
# 飞轮（蓝白圆盘）
add_tube((BX-0.08, Y0+0.34, BZ2-0.05), (BX+0.08, Y0+0.34, BZ2-0.05), 0.20, 'blue', tint=(0.78,0.86,1.0), seg=20)
add_tube((BX-0.095, Y0+0.34, BZ2-0.05), (BX-0.08, Y0+0.34, BZ2-0.05), 0.05, 'metal', seg=12)
# 主车架
add_tube((BX, Y0+0.15, BZ2-0.15), (BX, Y0+0.85, BZ2-0.55), 0.04, 'metal', tint=(0.9,0.92,0.96))
add_tube((BX, Y0+0.35, BZ2-0.05), (BX+0.05, Y0+0.72, BZ2-0.42), 0.035, 'blue', tint=(0.85,0.9,1.0))
# 座椅
add_tube((BX, Y0+0.72, BZ2-0.5), (BX, Y0+0.95, BZ2-0.65), 0.03, 'metal')
add_box(BX-0.14, BX+0.14, Y0+0.94, Y0+1.02, BZ2-0.82, BZ2-0.48, 'darkwood', tint=(0.45,0.45,0.5))
# 车把
add_tube((BX, Y0+0.75, BZ2-0.35), (BX, Y0+1.18, BZ2-0.30), 0.03, 'metal', tint=(0.82,0.84,0.88))
add_tube((BX-0.22, Y0+1.18, BZ2-0.30), (BX+0.22, Y0+1.18, BZ2-0.30), 0.028, 'metal', tint=(0.3,0.3,0.34))
add_tube((BX-0.22, Y0+1.18, BZ2-0.30), (BX-0.25, Y0+1.12, BZ2-0.18), 0.025, 'metal', tint=(0.3,0.3,0.34))
add_tube((BX+0.22, Y0+1.18, BZ2-0.30), (BX+0.25, Y0+1.12, BZ2-0.18), 0.025, 'metal', tint=(0.3,0.3,0.34))
# 踏板
add_tube((BX-0.22, Y0+0.42, BZ2-0.05), (BX+0.22, Y0+0.42, BZ2-0.05), 0.02, 'metal')

# ===== 8. 床头柜（+z 墙边靠床头，小柜） =====
add_box(X1-0.55, X1-0.12, Y0, Y0+0.55, Z1-1.15, Z1-0.60, 'wardrobe', faces={'-z':'wardrobe','-x':'wardrobe','+y':'wood'}, tint=(0.92,0.9,0.88))
add_box(X1-0.50, X1-0.17, Y0+0.55, Y0+0.72, Z1-1.05, Z1-0.72, 'clutter', tint=(0.9,0.88,0.86))

# ===== 9. 墙面开关（+z 门墙中部） =====
add_box(-0.35, -0.25, Y0+1.10, Y0+1.22, Z1-0.03, Z1-0.005, 'wall', tint=(0.86,0.84,0.8))

# ---------- 导出 ----------
mesh = {
    'format': 'room_model.mesh.v1',
    'coordinate_system': '3DGS raw coordinates (aligned to upl_6b2a2b3d3fdbfb5367e6ed3a.ply)',
    'texture': 'atlas.png',
    'atlas_size': [2048, 2048],
    'vertex_count': len(V),
    'triangle_count': len(IDX)//3,
    'vertices': [round(x,4) for p in V for x in p],
    'normals': [round(x,4) for p in N for x in p],
    'uvs': [round(x,5) for p in UV for x in p],
    'colors': [round(x,3) for p in COL for x in p],
    'indices': IDX,
    'materials': REG
}
json.dump(mesh, open(os.path.join(OUT, 'mesh.json'), 'w', encoding='utf-8'), ensure_ascii=False)
print('verts', len(V), 'tris', len(IDX)//3, 'atlas', atlas.size)

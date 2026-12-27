#include "avatar.h"
#include <string.h>
#include <math.h>
#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

/* 写实数字人帧（Hallo 示例人像, MIT, Fudan Generative Vision Lab），RCDATA 嵌入 */
#define ID_HV_IDLE   4001
#define ID_HV_BLINK  4002

typedef struct {
    int w, h;
    HDC dc;
    HBITMAP bmp;
    HGDIOBJ old;
} AvatarFrame;

static AvatarFrame g_frames[2];
static int g_ready = 0;

static int LoadFrame(int idx, int resId) {
    HRSRC r = FindResourceW(NULL, MAKEINTRESOURCEW(resId), RT_RCDATA);
    if (!r) return 0;
    HGLOBAL h = LoadResource(NULL, r);
    void* data = LockResource(h);
    DWORD size = SizeofResource(NULL, r);
    int w = 0, hh = 0, n = 0;
    unsigned char* px = stbi_load_from_memory((const stbi_uc*)data, (int)size, &w, &hh, &n, 4);
    if (!px) return 0;
    BITMAPINFO bi; memset(&bi, 0, sizeof(bi));
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -hh;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = NULL;
    HDC screen = GetDC(NULL);
    HDC mem = CreateCompatibleDC(screen);
    HBITMAP bmp = CreateDIBSection(mem, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    ReleaseDC(NULL, screen);
    if (!bmp || !bits) {
        if (bmp) DeleteObject(bmp);
        DeleteDC(mem);
        free(px);
        return 0;
    }
    unsigned char* dst = (unsigned char*)bits;
    for (int i = 0; i < w * hh; i++) {
        unsigned a = px[i*4+3];
        /* BI_RGB 32bpp 为 BGRA 字节序，stb 输出为 RGBA，需要交换 R/B */
        dst[i*4+0] = (unsigned char)(px[i*4+2] * a / 255);
        dst[i*4+1] = (unsigned char)(px[i*4+1] * a / 255);
        dst[i*4+2] = (unsigned char)(px[i*4+0] * a / 255);
        dst[i*4+3] = (unsigned char)a;
    }
    free(px);
    g_frames[idx].w = w; g_frames[idx].h = hh;
    g_frames[idx].dc = mem; g_frames[idx].bmp = bmp;
    g_frames[idx].old = SelectObject(mem, bmp);
    return 1;
}

int AvatarInit(void) {
    int loaded = 0;
    loaded += LoadFrame(0, ID_HV_IDLE);
    loaded += LoadFrame(1, ID_HV_BLINK);
    g_ready = g_frames[0].bmp != NULL;
    return loaded;
}

void AvatarDraw(HDC dc, int mood, int tick, int dx, RECT box) {
    if (!g_ready) return;
    int idx = 0, bob = 0;
    if (mood == 3) {
        /* 说话：轻微点头与呼吸加快，不伪造口型 */
        bob = (int)(sin(tick * 0.22) * 1.2 + 0.5);
    } else {
        /* 每约 4.3 秒眨眼一次，持续约 0.1 秒 */
        int phase = tick % 130;
        int off = ((tick / 130) * 37) % 17;
        if (phase >= off && phase < off + 3) idx = 1;
        if (mood == 4) bob = -((tick / 10) & 1);
        else if (mood == 5) bob = 1;
    }
    AvatarFrame* f = &g_frames[idx];
    if (!f->bmp) f = &g_frames[0];
    if (!f->bmp) return;
    int maxH = box.bottom - box.top;
    int maxW = box.right - box.left;
    if (maxH <= 0 || maxW <= 0) return;
    float scale = (float)maxH / f->h;
    if ((float)f->w * scale > maxW) scale = (float)maxW / f->w;
    float breathe = 1.0f + (float)sin(tick * 0.045) * 0.005f;
    if (mood == 2) breathe += (float)sin(tick * 0.11) * 0.003f;
    else if (mood == 3) breathe += (float)sin(tick * 0.20) * 0.004f;
    scale *= breathe;
    int w = (int)(f->w * scale), h = (int)(f->h * scale);
    int lean = (dx > 18 ? 5 : dx < -18 ? -5 : dx / 4);
    int cx = (box.left + box.right) / 2 + lean;
    int cy = (box.top + box.bottom) / 2 + bob + (int)(sin(tick * 0.03) * 1.5);
    int x = cx - w / 2, y = cy - h / 2;
    SetStretchBltMode(dc, HALFTONE);
    BLENDFUNCTION bf = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
    AlphaBlend(dc, x, y, w, h, f->dc, 0, 0, f->w, f->h, bf);
}

void AvatarShutdown(void) {
    for (int i = 0; i < 2; i++) {
        if (g_frames[i].dc) {
            if (g_frames[i].old) SelectObject(g_frames[i].dc, g_frames[i].old);
            if (g_frames[i].bmp) DeleteObject(g_frames[i].bmp);
            DeleteDC(g_frames[i].dc);
            g_frames[i].dc = NULL; g_frames[i].bmp = NULL;
        }
    }
    g_ready = 0;
}

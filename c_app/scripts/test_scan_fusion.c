/* scripts/test_scan_fusion.c - 多设备现场扫描点云融合 自测
 * 覆盖：ASCII PLY 读写与非法/NaN 处理、体素下采样、统计离群点剔除、
 *       Kabsch（含尺度/反射修正）、锚点 Kabsch 精确恢复、PCA+ICP 配准、
 *       重叠率/体素合并、主入口接受/冲突/空输入与 JSON 报告、性能计时。
 *
 * 运行前先生成夹具：
 *   python scripts/gen_scan_fusion_fixtures.py [fixtures_dir]
 * 用法：
 *   test_scan_fusion.exe [fixtures_dir]   （默认 scripts/fixtures）
 */
#define _CRT_SECURE_NO_WARNINGS
#include "../scan_fusion.h"
#include "../cJSON.h"
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>

static int g_pass = 0, g_fail = 0;

#define CHECK(cond, msg) do { \
    if (cond) { g_pass++; printf("  [PASS] %s\n", msg); } \
    else { g_fail++; printf("  [FAIL] %s  (line %d)\n", msg, __LINE__); } \
} while (0)

static double NowMs(void) {
    return (double)clock() * 1000.0 / (double)CLOCKS_PER_SEC;
}

static void RemoveTreeA(const char* path) {
    char pat[2048];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    snprintf(pat, sizeof(pat), "%s\\*", path);
    h = FindFirstFileA(pat, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            char child[2048];
            if (!strcmp(fd.cFileName, ".") || !strcmp(fd.cFileName, "..")) continue;
            snprintf(child, sizeof(child), "%s\\%s", path, fd.cFileName);
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) RemoveTreeA(child);
            else DeleteFileA(child);
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    RemoveDirectoryA(path);
}

static char* ReadAllText(const char* path) {
    FILE* f = fopen(path, "rb");
    long n;
    char* b;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 0) { fclose(f); return NULL; }
    b = (char*)malloc((size_t)n + 1);
    if (!b) { fclose(f); return NULL; }
    if (n > 0 && fread(b, 1, (size_t)n, f) != (size_t)n) { free(b); fclose(f); return NULL; }
    b[n] = 0;
    fclose(f);
    return b;
}

static void WriteText(const char* path, const char* text) {
    FILE* f = fopen(path, "wb");
    if (!f) return;
    fputs(text, f);
    fclose(f);
}

static int WriteMeta(const char* fixtureDir, float T[16], int* srcPts, int* dstPts) {
    char path[2048];
    char* txt;
    cJSON* root;
    cJSON* tr;
    int i;
    snprintf(path, sizeof(path), "%s\\scan_fusion_meta.json", fixtureDir);
    txt = ReadAllText(path);
    if (!txt) return 0;
    root = cJSON_Parse(txt);
    free(txt);
    if (!root) return 0;
    tr = cJSON_GetObjectItem(root, "transform");
    if (!cJSON_IsArray(tr) || cJSON_GetArraySize(tr) != 16) { cJSON_Delete(root); return 0; }
    for (i = 0; i < 16; i++) {
        cJSON* v = cJSON_GetArrayItem(tr, i);
        T[i] = (float)cJSON_GetNumberValue(v);
    }
    if (srcPts) *srcPts = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(root, "source_points"));
    if (dstPts) *dstPts = (int)cJSON_GetNumberValue(cJSON_GetObjectItem(root, "target_points"));
    cJSON_Delete(root);
    return 1;
}

static void ApplyT(const float T[16], const float p[3], float out[3]) {
    out[0] = T[0] * p[0] + T[1] * p[1] + T[2] * p[2] + T[3];
    out[1] = T[4] * p[0] + T[5] * p[1] + T[6] * p[2] + T[7];
    out[2] = T[8] * p[0] + T[9] * p[1] + T[10] * p[2] + T[11];
}

static double RotErrDeg(const float A[16], const float B[16]) {
    double tr = 0.0;
    int r, c;
    for (r = 0; r < 3; r++)
        for (c = 0; c < 3; c++)
            tr += (double)A[r * 4 + c] * (double)B[r * 4 + c];
    if (tr > 3.0) tr = 3.0;
    if (tr < -1.0) tr = -1.0;
    return acos((tr - 1.0) / 2.0) * 180.0 / 3.14159265358979323846;
}

static double TransErr(const float A[16], const float B[16]) {
    double dx = A[3] - B[3], dy = A[7] - B[7], dz = A[11] - B[11];
    return sqrt(dx * dx + dy * dy + dz * dz);
}

static double Det3OfT(const float T[16]) {
    return (double)T[0] * (T[5] * T[10] - T[6] * T[9])
         - (double)T[1] * (T[4] * T[10] - T[6] * T[8])
         + (double)T[2] * (T[4] * T[9] - T[5] * T[8]);
}

static double MatrixMaxDiff(const float A[16], const float B[16]) {
    double m = 0.0;
    int i;
    for (i = 0; i < 16; i++) {
        double d = fabs((double)A[i] - (double)B[i]);
        if (d > m) m = d;
    }
    return m;
}

/* 反转刚体变换 T（假设正交旋转）：T^-1 = [R^T | -R^T t] */
static void InvertRigid(const float T[16], float inv[16]) {
    int r, c;
    for (r = 0; r < 3; r++) {
        for (c = 0; c < 3; c++) inv[r * 4 + c] = T[c * 4 + r];
        inv[r * 4 + 3] = -(inv[r * 4 + 0] * T[3] + inv[r * 4 + 1] * T[7] + inv[r * 4 + 2] * T[11]);
    }
    inv[12] = inv[13] = inv[14] = 0.0f;
    inv[15] = 1.0f;
}

/* 校验报告 JSON 字段齐全，返回解析后的 root（调用方删除） */
static cJSON* ParseReport(const char* json) {
    cJSON* root;
    cJSON* tr;
    if (!json) return NULL;
    root = cJSON_Parse(json);
    if (!root) return NULL;
    if (!cJSON_IsBool(cJSON_GetObjectItem(root, "ok"))) { cJSON_Delete(root); return NULL; }
    if (!cJSON_IsBool(cJSON_GetObjectItem(root, "accepted"))) { cJSON_Delete(root); return NULL; }
    if (!cJSON_IsNumber(cJSON_GetObjectItem(root, "overlap"))) { cJSON_Delete(root); return NULL; }
    if (!cJSON_IsNumber(cJSON_GetObjectItem(root, "inlier_ratio"))) { cJSON_Delete(root); return NULL; }
    if (!cJSON_IsNumber(cJSON_GetObjectItem(root, "rmse"))) { cJSON_Delete(root); return NULL; }
    if (!cJSON_IsNumber(cJSON_GetObjectItem(root, "iterations"))) { cJSON_Delete(root); return NULL; }
    tr = cJSON_GetObjectItem(root, "transform");
    if (!cJSON_IsArray(tr) || cJSON_GetArraySize(tr) != 16) { cJSON_Delete(root); return NULL; }
    if (!cJSON_IsNumber(cJSON_GetObjectItem(root, "source_points"))) { cJSON_Delete(root); return NULL; }
    if (!cJSON_IsNumber(cJSON_GetObjectItem(root, "target_points"))) { cJSON_Delete(root); return NULL; }
    if (!cJSON_IsNumber(cJSON_GetObjectItem(root, "merged_points"))) { cJSON_Delete(root); return NULL; }
    if (!cJSON_IsString(cJSON_GetObjectItem(root, "reason"))) { cJSON_Delete(root); return NULL; }
    return root;
}

static void TestPlyIO(const char* fixtureDir, const char* tmpDir, float metaT[16],
                      SfCloud* a, SfCloud* b, int metaSrc, int metaDst) {
    char path[2048];
    char plyTxt[1024];
    SfCloud loaded = {0};
    SfCloud nanCloud = {0};
    int ok;
    printf("\n=== PLY 读写与非法输入 ===\n");
    snprintf(path, sizeof(path), "%s\\scan_fusion_a.ply", fixtureDir);
    ok = SfLoadPlyAscii(path, a);
    CHECK(ok == 1, "加载夹具 A PLY 成功");
    CHECK(a->count == metaSrc, "A 点数与 meta 一致");
    snprintf(path, sizeof(path), "%s\\scan_fusion_b.ply", fixtureDir);
    ok = SfLoadPlyAscii(path, b);
    CHECK(ok == 1, "加载夹具 B PLY 成功");
    CHECK(b->count == metaDst, "B 点数与 meta 一致");

    snprintf(path, sizeof(path), "%s\\roundtrip.ply", tmpDir);
    CHECK(SfSavePlyAscii(path, a) == 1, "写出 ASCII PLY 成功");
    CHECK(SfLoadPlyAscii(path, &loaded) == 1, "读回写出 PLY 成功");
    CHECK(loaded.count == a->count, "往返点数一致");
    {
        int i;
        int same = 1;
        for (i = 0; i < loaded.count && i < a->count; i++) {
            int k;
            for (k = 0; k < 3; k++) {
                if (fabsf(loaded.xyz[i * 3 + k] - a->xyz[i * 3 + k]) > 2e-3f) { same = 0; break; }
            }
            if (!same) break;
        }
        CHECK(same, "往返坐标误差 < 2e-3");
    }
    SfFreeCloud(&loaded);

    snprintf(path, sizeof(path), "%s\\nonexistent.ply", tmpDir);
    CHECK(SfLoadPlyAscii(path, &loaded) == 0 && loaded.count == 0, "不存在的 PLY 返回失败");

    snprintf(path, sizeof(path), "%s\\bad.ply", tmpDir);
    WriteText(path, "not a ply file\n");
    CHECK(SfLoadPlyAscii(path, &loaded) == 0, "非 PLY 文件返回失败");

    snprintf(path, sizeof(path), "%s\\binary.ply", tmpDir);
    WriteText(path, "ply\nformat binary_little_endian 1.0\nelement vertex 1\nproperty float x\nproperty float y\nproperty float z\nend_header\n");
    CHECK(SfLoadPlyAscii(path, &loaded) == 0, "binary PLY 返回失败");

    snprintf(path, sizeof(path), "%s\\nan.ply", tmpDir);
    strcpy(plyTxt,
        "ply\n"
        "format ascii 1.0\n"
        "element vertex 5\n"
        "property float x\n"
        "property float y\n"
        "property float z\n"
        "end_header\n"
        "0 0 0\n"
        "nan 1 2\n"
        "1 inf 3\n"
        "1 1 1\n"
        "2 2 2\n");
    WriteText(path, plyTxt);
    ok = SfLoadPlyAscii(path, &nanCloud);
    CHECK(ok == 1, "含 NaN/Inf 的 PLY 可解析");
    CHECK(nanCloud.count == 3, "NaN/Inf 点被丢弃（保留 3 点）");
    SfFreeCloud(&nanCloud);

    {
        SfCloud empty = {0};
        snprintf(path, sizeof(path), "%s\\empty_out.ply", tmpDir);
        CHECK(SfSavePlyAscii(path, &empty) == 0, "空点云写出 PLY 返回失败");
    }
}

static void TestPreprocess(const char* tmpDir) {
    printf("\n=== 体素下采样 / 离群点剔除 ===\n");
    {
        /* 两个体素点簇 + 一个 NaN 点（原始数组直接构造以测过滤） */
        float raw[15] = {
            0.01f, 0.01f, 0.01f,
            0.03f, 0.03f, 0.03f,
            1.00f, 1.00f, 1.00f,
            (float)sqrt(-1.0), 0.0f, 0.0f,
            0.02f, 0.02f, 0.02f
        };
        SfCloud c;
        SfCloud out = {0};
        memset(&c, 0, sizeof(c));
        c.xyz = raw; c.count = 5; c.voxelScale = 0.0f;
        CHECK(SfVoxelDownsample(&c, 0.1f, &out) == 1, "体素下采样成功（过滤 NaN）");
        CHECK(out.count == 2, "体素下采样点数=2");
        if (out.count == 2) {
            int foundA = 0, foundB = 0, i;
            for (i = 0; i < out.count; i++) {
                float x = out.xyz[i * 3], y = out.xyz[i * 3 + 1], z = out.xyz[i * 3 + 2];
                if (fabsf(x - 0.02f) < 1e-4f && fabsf(y - 0.02f) < 1e-4f && fabsf(z - 0.02f) < 1e-4f)
                    foundA = 1;
                if (fabsf(x - 1.0f) < 1e-4f && fabsf(y - 1.0f) < 1e-4f && fabsf(z - 1.0f) < 1e-4f)
                    foundB = 1;
            }
            CHECK(foundA, "体素平均位置正确 (0.02,0.02,0.02)");
            CHECK(foundB, "另一体素保留 (1,1,1)");
        }
        SfFreeCloud(&out);
        /* 原始点云不拥有 raw，清零以免释放栈内存 */
        c.xyz = NULL;
    }
    {
        float pts[300 * 3 + 6];
        int i, n = 0;
        SfCloud c = {0};
        SfCloud out = {0};
        for (i = 0; i < 10; i++) {
            int j;
            for (j = 0; j < 10; j++) {
                pts[n * 3 + 0] = i * 0.1f;
                pts[n * 3 + 1] = j * 0.1f;
                pts[n * 3 + 2] = 0.0f;
                n++;
            }
        }
        /* 两个离群点 */
        pts[n * 3] = 10.0f; pts[n * 3 + 1] = 10.0f; pts[n * 3 + 2] = 10.0f; n++;
        pts[n * 3] = -10.0f; pts[n * 3 + 1] = -8.0f; pts[n * 3 + 2] = 6.0f; n++;
        CHECK(SfCloudFromPoints(&c, pts, n) == 1 && c.count == n, "构造合成平面点云");
        CHECK(SfRemoveOutliers(&c, 8, 2.5f, &out) == 1, "统计离群点剔除成功");
        CHECK(out.count == 100, "离群点剔除后保留 100 个平面点");
        SfFreeCloud(&c);
        SfFreeCloud(&out);
    }
    (void)tmpDir;
}

static void TestKabschAndAnchors(const float metaT[16]) {
    printf("\n=== Kabsch / 锚点 Kabsch ===\n");
    {
        float src[12] = {
            0.0f, 0.0f, 0.0f,
            1.0f, 0.0f, 0.0f,
            0.0f, 2.0f, 0.0f,
            0.0f, 0.0f, 3.0f
        };
        float dst[12], T[16];
        float ang = 30.0f * 3.14159265358979323846f / 180.0f;
        float c = cosf(ang), s = sinf(ang);
        int i;
        for (i = 0; i < 4; i++) {
            float x = src[i * 3], y = src[i * 3 + 1], z = src[i * 3 + 2];
            dst[i * 3 + 0] = c * x - s * y + 1.0f;
            dst[i * 3 + 1] = s * x + c * y - 2.0f;
            dst[i * 3 + 2] = z + 3.0f;
        }
        CHECK(SfKabsch(src, dst, 4, 0, T) == 1, "Kabsch 返回成功");
        {
            double maxErr = 0.0;
            for (i = 0; i < 4; i++) {
                float q[3];
                int k;
                ApplyT(T, src + i * 3, q);
                for (k = 0; k < 3; k++) {
                    double e = fabs((double)q[k] - (double)dst[i * 3 + k]);
                    if (e > maxErr) maxErr = e;
                }
            }
            CHECK(maxErr < 1e-4, "Kabsch 刚体恢复误差 < 1e-4");
        }
        CHECK(fabs(Det3OfT(T) - 1.0) < 1e-5, "Kabsch 旋转 det=+1");
        /* 行主序约定：平移在 T[3],T[7],T[11] */
        CHECK(fabsf(T[3] - 1.0f) < 1e-4f && fabsf(T[7] + 2.0f) < 1e-4f && fabsf(T[11] - 3.0f) < 1e-4f,
              "Kabsch 平移位于 T[3],T[7],T[11]");
        CHECK(T[12] == 0.0f && T[13] == 0.0f && T[14] == 0.0f && T[15] == 1.0f, "Kabsch 末行 0 0 0 1");
    }
    {
        /* Umeyama 尺度 */
        float src[12] = {
            0.0f, 0.0f, 0.0f,
            1.0f, 0.0f, 0.0f,
            0.0f, 2.0f, 0.0f,
            0.0f, 0.0f, 3.0f
        };
        float dst[12], T[16];
        float ang = -40.0f * 3.14159265358979323846f / 180.0f;
        float c = cosf(ang), s = sinf(ang);
        int i;
        for (i = 0; i < 4; i++) {
            float x = src[i * 3], y = src[i * 3 + 1], z = src[i * 3 + 2];
            dst[i * 3 + 0] = 2.5f * (c * x - s * y) + 0.5f;
            dst[i * 3 + 1] = 2.5f * (s * x + c * y) - 0.25f;
            dst[i * 3 + 2] = 2.5f * z + 1.0f;
        }
        CHECK(SfKabsch(src, dst, 4, 1, T) == 1, "Umeyama（含尺度）返回成功");
        {
            double maxErr = 0.0;
            for (i = 0; i < 4; i++) {
                float q[3];
                int k;
                ApplyT(T, src + i * 3, q);
                for (k = 0; k < 3; k++) {
                    double e = fabs((double)q[k] - (double)dst[i * 3 + k]);
                    if (e > maxErr) maxErr = e;
                }
            }
            CHECK(maxErr < 5e-4, "Umeyama 变换恢复误差 < 5e-4");
        }
        {
            double scale = sqrt((double)T[0] * T[0] + (double)T[4] * T[4] + (double)T[8] * T[8]);
            CHECK(fabs(scale - 2.5) < 1e-3, "Umeyama 尺度 == 2.5");
        }
    }
    {
        /* 反射修正：镜像点集应给出 det=+1 的刚体旋转 */
        float src[12] = {
            0.0f, 0.0f, 0.0f,
            1.0f, 0.0f, 0.0f,
            0.0f, 2.0f, 0.0f,
            0.0f, 0.0f, 3.0f
        };
        float dst[12], T[16];
        int i;
        for (i = 0; i < 4; i++) {
            dst[i * 3 + 0] = -src[i * 3 + 0] + 1.0f;
            dst[i * 3 + 1] = src[i * 3 + 1];
            dst[i * 3 + 2] = src[i * 3 + 2];
        }
        CHECK(SfKabsch(src, dst, 4, 0, T) == 1, "反射输入 Kabsch 返回成功");
        CHECK(Det3OfT(T) > 0.999 && Det3OfT(T) < 1.001, "反射修正后 det(R)=+1");
    }
    {
        /* 锚点配准：使用夹具真值变换生成对应锚点，验证精确恢复 */
        float anchorA[12] = {
            0.2f, 0.3f, 0.1f,
            2.4f, -0.7f, 0.0f,
            -1.1f, 1.6f, 2.6f,
            0.9f, 4.2f, 1.3f
        };
        float invT[16], anchorB[12], Ta[16];
        int i;
        double maxDiff;
        InvertRigid(metaT, invT);
        for (i = 0; i < 4; i++) ApplyT(invT, anchorA + i * 3, anchorB + i * 3);
        CHECK(SfAnchorAlign(anchorB, anchorA, 4, Ta) == 1, "SfAnchorAlign 返回成功");
        maxDiff = MatrixMaxDiff(Ta, metaT);
        printf("    锚点 Kabsch 与真值矩阵最大元素误差 = %.6g\n", maxDiff);
        CHECK(maxDiff < 1e-3, "锚点 Kabsch 精确恢复（矩阵误差 < 1e-3）");
    }
}

static void TestOverlapAndMerge(SfCloud* a, SfCloud* b, const float metaT[16]) {
    printf("\n=== 重叠率 / 体素合并 ===\n");
    {
        float ov = SfOverlapRatio(a, a, 0.08f);
        CHECK(fabsf(ov - 1.0f) < 1e-4f, "同一点云重叠率 = 1");
    }
    {
        SfCloud m = {0};
        int ok = SfMergeClouds(a, b, metaT, 0.0f, &m);
        CHECK(ok == 1, "拼接合并（gap<=0）成功");
        CHECK(m.count == a->count + b->count, "拼接合并点数 = 两云点数之和");
        SfFreeCloud(&m);
    }
    {
        SfCloud m = {0};
        int ok = SfMergeClouds(a, b, metaT, 0.06f, &m);
        CHECK(ok == 1, "体素平均合并成功");
        CHECK(m.count > 0 && m.count < a->count + b->count, "体素合并点数少于两点数之和");
        CHECK(m.count > a->count, "体素合并点数大于单云点数（含两云并集）");
        SfFreeCloud(&m);
    }
}

static void TestAlignAndMerge(const char* fixtureDir, SfCloud* a, SfCloud* b,
                              const float metaT[16]) {
    SfCloud merged = {0};
    char* report = NULL;
    float T[16];
    cJSON* root;
    int ret;
    double t0, elapsed, rotErr, transErr;
    (void)fixtureDir;
    printf("\n=== 主入口 PCA+ICP 对齐合并 ===\n");
    t0 = NowMs();
    ret = SfAlignAndMerge(a, b, NULL, NULL, 0, &report, &merged, T);
    elapsed = NowMs() - t0;
    printf("    耗时 %.2f ms\n", elapsed);
    CHECK(ret == 1, "SfAlignAndMerge 返回 accepted(1)");
    root = ParseReport(report);
    CHECK(root != NULL, "报告 JSON 可解析且字段齐全");
    if (root) {
        cJSON* tr = cJSON_GetObjectItem(root, "transform");
        double overlap = cJSON_GetNumberValue(cJSON_GetObjectItem(root, "overlap"));
        double inl = cJSON_GetNumberValue(cJSON_GetObjectItem(root, "inlier_ratio"));
        double rmse = cJSON_GetNumberValue(cJSON_GetObjectItem(root, "rmse"));
        double iters = cJSON_GetNumberValue(cJSON_GetObjectItem(root, "iterations"));
        double sp = cJSON_GetNumberValue(cJSON_GetObjectItem(root, "source_points"));
        double tp = cJSON_GetNumberValue(cJSON_GetObjectItem(root, "target_points"));
        double mp = cJSON_GetNumberValue(cJSON_GetObjectItem(root, "merged_points"));
        const char* reason = cJSON_GetStringValue(cJSON_GetObjectItem(root, "reason"));
        float Trep[16];
        int i;
        for (i = 0; i < 16; i++) Trep[i] = (float)cJSON_GetNumberValue(cJSON_GetArrayItem(tr, i));
        printf("    overlap=%.4f inlier_ratio=%.4f rmse=%.5f iterations=%.0f merged=%d reason=%s\n",
               overlap, inl, rmse, iters, merged.count, reason ? reason : "(null)");
        CHECK(cJSON_IsTrue(cJSON_GetObjectItem(root, "ok")), "报告 ok=true");
        CHECK(cJSON_IsTrue(cJSON_GetObjectItem(root, "accepted")), "报告 accepted=true");
        CHECK(overlap >= 0.20 && overlap <= 0.60, "报告 overlap 合理（~40% 重叠）");
        CHECK(inl >= 0.60, "报告 inlier_ratio >= 0.60");
        CHECK(rmse >= 0.0 && rmse <= 0.03, "报告 rmse <= 0.03 m");
        CHECK(iters > 0 && iters <= 80, "报告 iterations 合理");
        CHECK((int)sp == a->count && (int)tp == b->count, "报告 source/target_points 与输入一致");
        CHECK((int)mp == merged.count && merged.count > 0, "报告 merged_points 与实际合并点数一致");
        CHECK(merged.count < a->count + b->count, "合并点数少于输入点数之和");
        CHECK(reason && strcmp(reason, "OK") == 0, "报告 reason == OK");
        CHECK(fabs(MatrixMaxDiff(T, Trep)) < 1e-6, "outT 与报告 transform 一致");
        rotErr = RotErrDeg(T, metaT);
        transErr = TransErr(T, metaT);
        printf("    变换误差: 旋转 %.4f deg, 平移 %.5f m\n", rotErr, transErr);
        CHECK(rotErr < 2.0, "PCA+ICP 旋转恢复误差 < 2°");
        CHECK(transErr < 0.03, "PCA+ICP 平移恢复误差 < 3 cm");
        CHECK(elapsed < 2000.0, "配准运行时间 < 2s（约 2000+ 点规模）");
        cJSON_Delete(root);
    }
    CHECK(merged.xyz != NULL, "合并点云非空");
    free(report);
    SfFreeCloud(&merged);
}

static void TestConflictAndErrors(SfCloud* a, SfCloud* b) {
    printf("\n=== 低重叠冲突判定 / 空输入错误 ===\n");
    {
        /* 构造两个形状明显不同且不重叠的点云：平面网格 vs 远处随机长方体体积点 */
        float ptsA[441 * 3];
        float ptsB[500 * 3];
        int i, j, n = 0;
        SfCloud ca = {0}, cb = {0}, merged = {0};
        char* report = NULL;
        float T[16];
        int ret;
        cJSON* root;
        for (i = 0; i < 21; i++) {
            for (j = 0; j < 21; j++) {
                ptsA[n * 3 + 0] = -1.0f + i * 0.1f;
                ptsA[n * 3 + 1] = -1.0f + j * 0.1f;
                ptsA[n * 3 + 2] = 0.0f;
                n++;
            }
        }
        CHECK(SfCloudFromPoints(&ca, ptsA, n) == 1, "构造平面点云 A");
        {
            unsigned int seed = 123456789u;
            for (i = 0; i < 500; i++) {
                float u[3];
                int k;
                for (k = 0; k < 3; k++) {
                    seed = seed * 1664525u + 1013904223u;
                    u[k] = (float)((seed >> 8) & 0xFFFFFF) / 16777216.0f;
                }
                ptsB[i * 3 + 0] = 20.0f + u[0] * 3.0f;
                ptsB[i * 3 + 1] = 20.0f + u[1] * 1.6f;
                ptsB[i * 3 + 2] = 20.0f + u[2] * 0.8f;
            }
        }
        CHECK(SfCloudFromPoints(&cb, ptsB, 500) == 1, "构造体积点云 B");
        ret = SfAlignAndMerge(&ca, &cb, NULL, NULL, 0, &report, &merged, T);
        CHECK(ret == 0, "低重叠点云返回 conflict(0)");
        root = ParseReport(report);
        CHECK(root != NULL, "冲突报告 JSON 字段齐全");
        if (root) {
            const char* reason = cJSON_GetStringValue(cJSON_GetObjectItem(root, "reason"));
            double ov = cJSON_GetNumberValue(cJSON_GetObjectItem(root, "overlap"));
            double mp = cJSON_GetNumberValue(cJSON_GetObjectItem(root, "merged_points"));
            printf("    overlap=%.4f reason=%s\n", ov, reason ? reason : "(null)");
            CHECK(cJSON_IsTrue(cJSON_GetObjectItem(root, "ok")), "冲突报告 ok=true");
            CHECK(cJSON_IsFalse(cJSON_GetObjectItem(root, "accepted")), "冲突报告 accepted=false");
            CHECK(reason && strcmp(reason, "LOW_OVERLAP") == 0, "冲突原因 LOW_OVERLAP");
            CHECK(merged.count == 0 && mp == 0.0, "冲突时 merged 为空且报告 merged_points=0");
            cJSON_Delete(root);
        }
        free(report);
        SfFreeCloud(&merged);
        SfFreeCloud(&ca);
        SfFreeCloud(&cb);
    }
    {
        SfCloud empty = {0};
        SfCloud merged = {0};
        char* report = NULL;
        float T[16];
        int ret;
        cJSON* root;
        ret = SfAlignAndMerge(&empty, b, NULL, NULL, 0, &report, &merged, T);
        CHECK(ret == -1, "空源点云返回错误(-1)");
        root = ParseReport(report);
        CHECK(root != NULL, "空输入报告 JSON 字段齐全");
        if (root) {
            const char* reason = cJSON_GetStringValue(cJSON_GetObjectItem(root, "reason"));
            CHECK(cJSON_IsFalse(cJSON_GetObjectItem(root, "ok")), "空输入报告 ok=false");
            CHECK(cJSON_IsFalse(cJSON_GetObjectItem(root, "accepted")), "空输入报告 accepted=false");
            CHECK(reason && strstr(reason, "EMPTY") != NULL, "空输入报告 reason 含 EMPTY");
            cJSON_Delete(root);
        }
        CHECK(merged.count == 0, "空输入 merged 为空");
        free(report);

        report = NULL; ret = SfAlignAndMerge(a, &empty, NULL, NULL, 0, &report, &merged, T);
        CHECK(ret == -1, "空目标点云返回错误(-1)");
        free(report);

        CHECK(SfPcaAlign(&empty, b, T) == 0, "空输入 PCA 返回失败");
        CHECK(SfIcp(&empty, b, NULL, 10, 1e-4f, T, NULL) == 0, "空输入 ICP 返回失败");
    }
}

static void TestIcpPerf2000(void) {
    printf("\n=== ICP 2000 点性能 ===\n");
    float pts[2000 * 3];
    float dst[2000 * 3];
    SfCloud src = {0}, target = {0};
    float initT[16], outT[16];
    SfIcpStats st;
    unsigned int seed = 987654321u;
    int i;
    double t0, ms;
    float ang = 5.0f * 3.14159265358979323846f / 180.0f;
    float c = cosf(ang), s = sinf(ang);
    for (i = 0; i < 2000; i++) {
        float u[3];
        int k;
        for (k = 0; k < 3; k++) {
            seed = seed * 1664525u + 1013904223u;
            u[k] = (float)((seed >> 8) & 0xFFFFFF) / 16777216.0f;
        }
        pts[i * 3 + 0] = u[0] * 5.0f;
        pts[i * 3 + 1] = u[1] * 4.0f;
        pts[i * 3 + 2] = u[2] * 3.0f;
    }
    memset(initT, 0, sizeof(initT));
    initT[0] = initT[5] = initT[10] = initT[15] = 1.0f;
    memcpy(dst, pts, sizeof(pts));
    for (i = 0; i < 2000; i++) {
        float x = dst[i * 3], y = dst[i * 3 + 1], z = dst[i * 3 + 2];
        /* dst = R*pts + small t */
        dst[i * 3 + 0] = c * x - s * y + 0.05f;
        dst[i * 3 + 1] = s * x + c * y - 0.03f;
        dst[i * 3 + 2] = z + 0.02f;
    }
    CHECK(SfCloudFromPoints(&src, pts, 2000) == 1, "构造 2000 点源云");
    CHECK(SfCloudFromPoints(&target, dst, 2000) == 1, "构造 2000 点目标云");
    memset(&st, 0, sizeof(st));
    t0 = NowMs();
    CHECK(SfIcp(&src, &target, initT, 20, 1e-4f, outT, &st) == 1, "2000 点 ICP 返回成功");
    ms = NowMs() - t0;
    printf("    2000 点 ICP 耗时 %.2f ms, iterations=%d, inliers=%d, inlier_ratio=%.3f, rmse=%.4f\n",
           ms, st.iterations, st.inliers, st.inlier_ratio, st.rmse);
    CHECK(ms < 2000.0, "2000 点 ICP 耗时 < 2s");
    SfFreeCloud(&src);
    SfFreeCloud(&target);
}

int main(int argc, char** argv) {
    char fixtureDir[2048];
    char tmpDir[MAX_PATH + 64];
    char baseTemp[MAX_PATH];
    DWORD n;
    float metaT[16];
    int metaSrc = 0, metaDst = 0;
    SfCloud a = {0}, b = {0};
    double t0, totalMs;

    setvbuf(stdout, NULL, _IONBF, 0);
    printf("=== 多设备现场扫描点云融合 测试 ===\n");
    if (argc > 1) snprintf(fixtureDir, sizeof(fixtureDir), "%s", argv[1]);
    else snprintf(fixtureDir, sizeof(fixtureDir), "scripts\\fixtures");

    if (!WriteMeta(fixtureDir, metaT, &metaSrc, &metaDst)) {
        printf("无法读取夹具元数据 %s\\scan_fusion_meta.json\n", fixtureDir);
        printf("请先运行: python scripts/gen_scan_fusion_fixtures.py\n");
        return 2;
    }
    printf("夹具目录：%s\n", fixtureDir);

    n = GetTempPathA(sizeof(baseTemp), baseTemp);
    if (n == 0 || n >= sizeof(baseTemp)) strcpy(baseTemp, ".");
    snprintf(tmpDir, sizeof(tmpDir), "%sscan_fusion_test_%lu", baseTemp, (unsigned long)GetCurrentProcessId());
    RemoveTreeA(tmpDir);
    CreateDirectoryA(tmpDir, NULL);
    printf("临时输出目录：%s\n", tmpDir);

    t0 = NowMs();
    TestPlyIO(fixtureDir, tmpDir, metaT, &a, &b, metaSrc, metaDst);
    TestPreprocess(tmpDir);
    TestKabschAndAnchors(metaT);
    TestOverlapAndMerge(&a, &b, metaT);
    TestAlignAndMerge(fixtureDir, &a, &b, metaT);
    TestConflictAndErrors(&a, &b);
    TestIcpPerf2000();
    totalMs = NowMs() - t0;

    SfFreeCloud(&a);
    SfFreeCloud(&b);
    RemoveTreeA(tmpDir);
    printf("\n总耗时 %.2f ms\n", totalMs);
    printf("PASS %d FAIL %d\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}

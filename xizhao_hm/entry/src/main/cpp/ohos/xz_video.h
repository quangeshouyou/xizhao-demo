/* xz_video.h - 鸿蒙本机视频元信息读取与场景抽帧（等价 scripts/surveil_extract.py 输出契约）
 * 使用 OHOS 系统媒体能力：AVSource（容器/轨道元信息）+ AVImageGenerator（按时间取帧）
 * + ImagePacker（JPEG 编码）+ PixelMap（像素读取做场景变化检测）。无 Python/OpenCV 依赖。 */
#pragma once
#ifdef __cplusplus
extern "C" {
#endif

/* 参数：
 *   video_path       本地视频文件绝对路径（UTF-8）
 *   frames_dir       抽帧输出目录（probe_only!=0 时可为 NULL/空）
 *   max_frames       <=0 自动（与 surveil_extract.py 一致：3~8 帧）
 *   max_edge         输出帧最长边上限（<=0 按 1024）
 *   scene_threshold  场景变化阈值（<=0 按 0.22）
 *   probe_only       非 0 时仅读取元信息与 SHA-256，不抽帧
 * 返回 malloc JSON 字符串（调用方 free）；内存不足等极端情况返回 NULL。
 * 成功: {"ok":true,"probe_only":false,"meta":{...},"frames":[{idx,sec,path,name,w,h,reason,motion}],
 *        "scene_cut_count":N,"notes":"..."}
 * 失败: {"ok":false,"code":"NO_FILE|OPEN_FAIL|META_FAIL|BAD_ARGS|MKDIR_FAIL|NO_FRAMES|NO_FRAME_OUT|...","error":"..."} */
char* XzVideoExtractJson(const char* video_path, const char* frames_dir,
                         int max_frames, int max_edge, double scene_threshold, int probe_only);

#ifdef __cplusplus
}
#endif

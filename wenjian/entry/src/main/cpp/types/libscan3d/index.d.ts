// index.d.ts — SpatialReconKit Native 模块类型声明
export interface CameraFrame {
  width: number;
  height: number;
  tracking: number;
  featureCount: number;
  frameCount: number;
  maxReached: boolean;
  reconStatus: number;
  rgb: Uint8Array;
  points: Float32Array;
}

export const isSupport: () => boolean;
export const startScan: (workPath: string) => boolean;
export const getProgress: () => number;
export const isScanning: () => boolean;
export const stopScan: () => void;
export const getModelPath: () => string;
export const getPointCloud: () => Float32Array;

export interface ScanStats {
  width: number;
  height: number;
  tracking: number;
  featureCount: number;
  frameCount: number;
  maxReached: boolean;
  reconStatus: number;
}
export const getStats: () => ScanStats;
export const setPreviewSurface: (surfaceId: string) => boolean;
export const clearPreviewSurface: () => void;
export const getOverlayPoints: () => Float32Array;
export const getCameraFrame: () => CameraFrame;
/**
 * PLY 后处理：去除 3DGS 漂浮物 / 离群高斯，输出 binary_little_endian PLY。
 * @param inPath 输入 PLY（不改动原文件）
 * @param outPath 输出 PLY（必须不同于 inPath）
 * @param opacityThreshold sigmoid(opacity) 低于该值删除，调用方默认传 0.05
 * @param maxScale max(exp(scale_0..2)) 超过该值删除，调用方默认传 2.0
 * @returns 成功 true；文件不存在 / 解析失败 / 内存不足等返回 false
 */
export const filterPly: (inPath: string, outPath: string, opacityThreshold: number, maxScale: number) => boolean;
export const release: () => void;

export interface HitResult { hit: boolean; distance: number; x: number; y: number; z: number; }
export const hitTest: (pixelX: number, pixelY: number) => HitResult;

export interface BodySkeleton {
  points: Float32Array;
  conn: Int32Array;
  valid: Int32Array;
  types: Int32Array;
}
export const startReenact: () => boolean;
export const stopReenact: () => void;
export const isReenactRunning: () => boolean;
export const getBodySkeleton: () => BodySkeleton;

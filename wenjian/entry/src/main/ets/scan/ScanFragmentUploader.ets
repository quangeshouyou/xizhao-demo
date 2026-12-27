// 协同扫描片段上传器：
//  - 把本地重建结果 PLY 作为 fragment 上传到协同会话；
//  - 若本地 PLY 为 binary_little_endian，解析 header 属性 stride，
//    读取 Float32 XYZ + 可选 RGB 输出 ASCII 临时文件 coop_<case>_<ts>.ply
//    （服务端 scan_fusion 仅支持 ASCII PLY）；解析失败则按原文件上传并在 meta 标注 format 错误；
//  - 生成并持久化稳定的 fragment_id（filesDir/scan_sessions.json）；
//  - 上传失败时写入 SyncQueue 新 kind `scan_fragment`，联网后按 begin→received→缺片→finish 续传。
import { fileIo } from '@kit.CoreFileKit';
import { util } from '@kit.ArkTS';
import { FileUtil } from '../common/FileUtil';
import {
  ScanSessionError,
  ScanSessionRecord,
  ScanUploadOutcome,
  ScanUploadProgress,
  scanErrorText,
  scanSessionClient,
  scanSessionStore
} from './ScanSessionClient';
import { isNonRecoverableUploadError, isSessionInvalidCode } from '../data/SyncErrorLogic';
import { syncQueue } from '../data/SyncQueue';

const HEADER_MAX_BYTES: number = 262144;
const IO_BATCH_BYTES: number = 262144;
const ASCII_FLUSH_LINES: number = 2000;
const ASCII_FLUSH_CHARS: number = 65536;

interface PlyPropDesc {
  name: string;
  type: string;
  offset: number;
  size: number;
}

interface PlyElemDesc {
  name: string;
  count: number;
  props: PlyPropDesc[];
  rowSize: number;
  hasList: boolean;
}

interface PlyHeaderInfo {
  format: string;
  elements: PlyElemDesc[];
  headerEnd: number;
  vertexIndex: number;
}

export interface PlyPrepareResult {
  path: string;
  ascii: boolean;
  converted: boolean;
  originalFormat: string;
  vertexCount: number;
  formatError: string;
  tempCreated: boolean;
}

export interface ScanFragmentUploadRequest {
  session: ScanSessionRecord;
  caseId: string;
  modelPath: string;
  roomName?: string;
  realLength?: number;
  realWidth?: number;
  realHeight?: number;
  onProgress?: (p: ScanUploadProgress) => void;
}

export interface ScanFragmentUploadResult {
  ok: boolean;
  queued: boolean;
  message: string;
  fragment_id: string;
  local_path: string;
  ascii_converted: boolean;
  format_error: string;
  bytes: number;
  sha256: string;
  chunks: number;
  uploaded_chunks: number;
  resumed_chunks: number;
  status: string;
}

function plyTypeSize(t: string): number {
  if (t === 'double' || t === 'float64') {
    return 8;
  }
  if (t === 'float' || t === 'float32' || t === 'int' || t === 'int32' || t === 'uint' || t === 'uint32') {
    return 4;
  }
  if (t === 'short' || t === 'int16' || t === 'ushort' || t === 'uint16') {
    return 2;
  }
  if (t === 'char' || t === 'int8' || t === 'uchar' || t === 'uint8') {
    return 1;
  }
  return 0;
}

function isNumericPlyType(t: string): boolean {
  return plyTypeSize(t) > 0;
}

function readNumFromView(dv: DataView, offset: number, t: string): number {
  if (t === 'char' || t === 'int8') {
    return dv.getInt8(offset);
  }
  if (t === 'uchar' || t === 'uint8') {
    return dv.getUint8(offset);
  }
  if (t === 'short' || t === 'int16') {
    return dv.getInt16(offset, true);
  }
  if (t === 'ushort' || t === 'uint16') {
    return dv.getUint16(offset, true);
  }
  if (t === 'int' || t === 'int32') {
    return dv.getInt32(offset, true);
  }
  if (t === 'uint' || t === 'uint32') {
    return dv.getUint32(offset, true);
  }
  if (t === 'float' || t === 'float32') {
    return dv.getFloat32(offset, true);
  }
  if (t === 'double' || t === 'float64') {
    return dv.getFloat64(offset, true);
  }
  return NaN;
}

function parsePlyHeader(prefix: Uint8Array): PlyHeaderInfo | null {
  const needle: string = 'end_header';
  let found: number = -1;
  const limit: number = prefix.length - needle.length;
  for (let i: number = 0; i <= limit; i++) {
    let ok: boolean = true;
    for (let j: number = 0; j < needle.length; j++) {
      if (prefix[i + j] !== needle.charCodeAt(j)) {
        ok = false;
        break;
      }
    }
    if (ok) {
      found = i;
      break;
    }
  }
  if (found < 0) {
    return null;
  }
  let headerEnd: number = found + needle.length;
  while (headerEnd < prefix.length && (prefix[headerEnd] === 10 || prefix[headerEnd] === 13)) {
    headerEnd++;
  }
  const dec: util.TextDecoder = util.TextDecoder.create('utf-8');
  const headText: string = dec.decodeToString(prefix.subarray(0, headerEnd));
  const lines: string[] = headText.split('\n');
  let sawPly: boolean = false;
  let format: string = '';
  const elements: PlyElemDesc[] = [];
  let current: PlyElemDesc | null = null;
  for (const rawLine of lines) {
    const ln: string = rawLine.trim();
    if (ln.length === 0) {
      continue;
    }
    const parts: string[] = ln.split(/\s+/);
    if (!sawPly) {
      if (parts[0] !== 'ply') {
        return null;
      }
      sawPly = true;
      continue;
    }
    if (parts[0] === 'end_header') {
      break;
    }
    if (parts[0] === 'format') {
      format = parts.length > 1 ? parts[1] : '';
    } else if (parts[0] === 'element') {
      const name: string = parts.length > 1 ? parts[1] : '';
      const cnt: number = parts.length > 2 ? (parseInt(parts[2], 10) || 0) : 0;
      const el: PlyElemDesc = { name: name, count: cnt, props: [], rowSize: 0, hasList: false };
      elements.push(el);
      current = el;
    } else if (parts[0] === 'property' && current !== null) {
      if (parts.length > 1 && parts[1] === 'list') {
        current.hasList = true;
      } else if (parts.length >= 3) {
        const type: string = parts[1];
        const name: string = parts[2];
        const size: number = plyTypeSize(type);
        if (size <= 0) {
          return null;
        }
        const off: number = current.rowSize;
        current.props.push({ name: name, type: type, offset: off, size: size });
        current.rowSize += size;
      }
    }
  }
  if (!sawPly || format.length === 0) {
    return null;
  }
  let vertexIndex: number = -1;
  for (let i: number = 0; i < elements.length; i++) {
    if (elements[i].name === 'vertex') {
      vertexIndex = i;
      break;
    }
  }
  return { format: format, elements: elements, headerEnd: headerEnd, vertexIndex: vertexIndex };
}

interface PrefixReadResult {
  ok: boolean;
  bytes: Uint8Array;
  size: number;
}

function readPrefix(path: string): PrefixReadResult {
  let size: number = 0;
  const f = fileIo.openSync(path, fileIo.OpenMode.READ_ONLY);
  try {
    size = fileIo.statSync(f.fd).size;
    const want: number = Math.min(size, HEADER_MAX_BYTES);
    if (want <= 0) {
      return { ok: false, bytes: new Uint8Array(0), size: size };
    }
    const ab: ArrayBuffer = new ArrayBuffer(want);
    let got: number = 0;
    while (got < want) {
      const part: ArrayBuffer = new ArrayBuffer(want - got);
      const n: number = fileIo.readSync(f.fd, part, { length: want - got });
      if (n <= 0) {
        break;
      }
      new Uint8Array(ab).set(new Uint8Array(part, 0, n), got);
      got += n;
    }
    return { ok: got > 0, bytes: new Uint8Array(ab).subarray(0, got), size: size };
  } finally {
    fileIo.closeSync(f);
  }
}

function skipBytes(fd: number, count: number): void {
  let remain: number = count;
  while (remain > 0) {
    const want: number = Math.min(65536, remain);
    const ab: ArrayBuffer = new ArrayBuffer(want);
    const n: number = fileIo.readSync(fd, ab, { length: want });
    if (n <= 0) {
      throw new Error('PLY 数据提前结束');
    }
    remain -= n;
  }
}

function writeTextToFd(fd: number, text: string): void {
  if (text.length === 0) {
    return;
  }
  const enc: util.TextEncoder = new util.TextEncoder();
  const bytes: Uint8Array = enc.encodeInto(text);
  const ab: ArrayBuffer = new ArrayBuffer(bytes.length);
  new Uint8Array(ab).set(bytes);
  fileIo.writeSync(fd, ab);
}

function normalizeColor(v: number, t: string): number {
  if (!isFinite(v)) {
    return 0;
  }
  let n: number = v;
  if (t === 'float' || t === 'float32' || t === 'double' || t === 'float64') {
    if (v <= 1.0) {
      n = v * 255.0;
    }
  }
  n = Math.round(n);
  if (n < 0) {
    n = 0;
  }
  if (n > 255) {
    n = 255;
  }
  return n;
}

function safeCaseToken(caseId: string): string {
  let safe: string = '';
  for (let i: number = 0; i < caseId.length; i++) {
    const ch: string = caseId.charAt(i);
    const ok: boolean = (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'z') ||
      (ch >= 'A' && ch <= 'Z') || ch === '_' || ch === '-';
    safe += ok ? ch : '_';
  }
  if (safe.length === 0) {
    safe = 'case';
  }
  if (safe.length > 32) {
    safe = safe.substring(0, 32);
  }
  return safe;
}

function baseName(p: string): string {
  const i: number = p.lastIndexOf('/');
  return i >= 0 ? p.substring(i + 1) : p;
}

interface BinaryPlyLayout {
  header: PlyHeaderInfo;
  vertex: PlyElemDesc;
  px: PlyPropDesc;
  py: PlyPropDesc;
  pz: PlyPropDesc;
  rgb: PlyPropDesc[];
  dataOffset: number;
  totalBytes: number;
}

function buildLayout(header: PlyHeaderInfo, fileSize: number): BinaryPlyLayout {
  if (header.vertexIndex < 0) {
    throw new Error('PLY 缺少 vertex 元素');
  }
  const vertex: PlyElemDesc = header.elements[header.vertexIndex];
  if (vertex.hasList) {
    throw new Error('vertex 元素包含 list 属性，暂不支持转换');
  }
  if (vertex.count <= 0 || vertex.rowSize <= 0) {
    throw new Error('vertex 数量或 stride 非法');
  }
  let px: PlyPropDesc | null = null;
  let py: PlyPropDesc | null = null;
  let pz: PlyPropDesc | null = null;
  let pr: PlyPropDesc | null = null;
  let pg: PlyPropDesc | null = null;
  let pb: PlyPropDesc | null = null;
  for (const p of vertex.props) {
    const lower: string = p.name.toLowerCase();
    if (lower === 'x') {
      px = p;
    } else if (lower === 'y') {
      py = p;
    } else if (lower === 'z') {
      pz = p;
    } else if (lower === 'red' || lower === 'r') {
      pr = p;
    } else if (lower === 'green' || lower === 'g') {
      pg = p;
    } else if (lower === 'blue' || lower === 'b') {
      pb = p;
    }
  }
  if (px === null || py === null || pz === null) {
    throw new Error('PLY vertex 缺少 x/y/z 属性');
  }
  if (!isNumericPlyType(px.type) || !isNumericPlyType(py.type) || !isNumericPlyType(pz.type)) {
    throw new Error('PLY x/y/z 属性类型不受支持');
  }
  const rgb: PlyPropDesc[] = [];
  if (pr !== null && pg !== null && pb !== null &&
    isNumericPlyType(pr.type) && isNumericPlyType(pg.type) && isNumericPlyType(pb.type)) {
    rgb.push(pr, pg, pb);
  }
  let prefixBytes: number = 0;
  for (let i: number = 0; i < header.vertexIndex; i++) {
    const e: PlyElemDesc = header.elements[i];
    if (e.hasList) {
      throw new Error('vertex 之前存在 list 元素，暂不支持跳过');
    }
    prefixBytes += e.rowSize * e.count;
  }
  const dataOffset: number = header.headerEnd + prefixBytes;
  const totalBytes: number = dataOffset + vertex.rowSize * vertex.count;
  if (totalBytes > fileSize) {
    throw new Error(`PLY 二进制数据不完整（需要 ${totalBytes} 字节，实际 ${fileSize} 字节）`);
  }
  return {
    header: header,
    vertex: vertex,
    px: px,
    py: py,
    pz: pz,
    rgb: rgb,
    dataOffset: dataOffset,
    totalBytes: totalBytes
  };
}

interface ConvertOk {
  ok: boolean;
  path: string;
  vertexCount: number;
  error: string;
}

function convertBinaryLeToAscii(srcPath: string, caseId: string, layout: BinaryPlyLayout): ConvertOk {
  const vertex: PlyElemDesc = layout.vertex;
  const stride: number = vertex.rowSize;
  const count: number = vertex.count;
  const rowsPerBatch: number = Math.max(1, Math.floor(IO_BATCH_BYTES / stride));
  const px: PlyPropDesc = layout.px;
  const py: PlyPropDesc = layout.py;
  const pz: PlyPropDesc = layout.pz;
  const hasRgb: boolean = layout.rgb.length === 3;

  // 第一遍：统计有效（有限坐标）顶点数，保证 ASCII header 的 vertex 数量精确
  let finiteCount: number = 0;
  {
    const f = fileIo.openSync(srcPath, fileIo.OpenMode.READ_ONLY);
    try {
      skipBytes(f.fd, layout.dataOffset);
      let rowsLeft: number = count;
      while (rowsLeft > 0) {
        const rows: number = Math.min(rowsPerBatch, rowsLeft);
        const wantBytes: number = rows * stride;
        const ab: ArrayBuffer = new ArrayBuffer(wantBytes);
        let got: number = 0;
        while (got < wantBytes) {
          const part: ArrayBuffer = new ArrayBuffer(wantBytes - got);
          const n: number = fileIo.readSync(f.fd, part, { length: wantBytes - got });
          if (n <= 0) {
            break;
          }
          new Uint8Array(ab).set(new Uint8Array(part, 0, n), got);
          got += n;
        }
        if (got < wantBytes) {
          throw new Error('PLY 二进制数据读取不完整');
        }
        const actualRows: number = Math.floor(got / stride);
        const dv: DataView = new DataView(ab, 0, actualRows * stride);
        for (let r: number = 0; r < actualRows; r++) {
          const base: number = r * stride;
          const x: number = readNumFromView(dv, base + px.offset, px.type);
          const y: number = readNumFromView(dv, base + py.offset, py.type);
          const z: number = readNumFromView(dv, base + pz.offset, pz.type);
          if (isFinite(x) && isFinite(y) && isFinite(z)) {
            finiteCount++;
          }
        }
        rowsLeft -= actualRows;
        if (actualRows === 0) {
          break;
        }
      }
    } finally {
      fileIo.closeSync(f);
    }
  }
  if (finiteCount <= 0) {
    return { ok: false, path: '', vertexCount: 0, error: 'PLY 没有有效顶点' };
  }

  // 第二遍：流式写出 ASCII PLY 临时文件 coop_<case>_<ts>.ply
  const ts: number = Date.now();
  const outPath: string = FileUtil.filesPath(`coop_${safeCaseToken(caseId)}_${ts}.ply`);
  let header: string = 'ply\nformat ascii 1.0\n';
  header += 'comment converted from binary_little_endian by Wenjian cooperative uploader\n';
  header += `element vertex ${finiteCount}\n`;
  header += 'property float x\nproperty float y\nproperty float z\n';
  if (hasRgb) {
    header += 'property uchar red\nproperty uchar green\nproperty uchar blue\n';
  }
  header += 'end_header\n';
  let wroteAll: boolean = false;
  try {
    const outFile = fileIo.openSync(outPath,
      fileIo.OpenMode.READ_WRITE | fileIo.OpenMode.CREATE | fileIo.OpenMode.TRUNC);
    try {
      writeTextToFd(outFile.fd, header);
      const f = fileIo.openSync(srcPath, fileIo.OpenMode.READ_ONLY);
      try {
        skipBytes(f.fd, layout.dataOffset);
        let rowsLeft: number = count;
        const lines: string[] = [];
        let chars: number = 0;
        const flush = (): void => {
          if (lines.length > 0) {
            writeTextToFd(outFile.fd, lines.join(''));
            lines.splice(0, lines.length);
            chars = 0;
          }
        };
        while (rowsLeft > 0) {
          const rows: number = Math.min(rowsPerBatch, rowsLeft);
          const wantBytes: number = rows * stride;
          const ab: ArrayBuffer = new ArrayBuffer(wantBytes);
          let got: number = 0;
          while (got < wantBytes) {
            const part: ArrayBuffer = new ArrayBuffer(wantBytes - got);
            const n: number = fileIo.readSync(f.fd, part, { length: wantBytes - got });
            if (n <= 0) {
              break;
            }
            new Uint8Array(ab).set(new Uint8Array(part, 0, n), got);
            got += n;
          }
          if (got < wantBytes) {
            throw new Error('PLY 二进制数据读取不完整');
          }
          const actualRows: number = Math.floor(got / stride);
          const dv: DataView = new DataView(ab, 0, actualRows * stride);
          for (let r: number = 0; r < actualRows; r++) {
            const base: number = r * stride;
            const x: number = readNumFromView(dv, base + px.offset, px.type);
            const y: number = readNumFromView(dv, base + py.offset, py.type);
            const z: number = readNumFromView(dv, base + pz.offset, pz.type);
            if (!(isFinite(x) && isFinite(y) && isFinite(z))) {
              continue;
            }
            let line: string = `${x.toFixed(6)} ${y.toFixed(6)} ${z.toFixed(6)}`;
            if (hasRgb) {
              const rv: number = normalizeColor(
                readNumFromView(dv, base + layout.rgb[0].offset, layout.rgb[0].type), layout.rgb[0].type);
              const gv: number = normalizeColor(
                readNumFromView(dv, base + layout.rgb[1].offset, layout.rgb[1].type), layout.rgb[1].type);
              const bv: number = normalizeColor(
                readNumFromView(dv, base + layout.rgb[2].offset, layout.rgb[2].type), layout.rgb[2].type);
              line += ` ${rv} ${gv} ${bv}`;
            }
            line += '\n';
            lines.push(line);
            chars += line.length;
            if (lines.length >= ASCII_FLUSH_LINES || chars >= ASCII_FLUSH_CHARS) {
              flush();
            }
          }
          rowsLeft -= actualRows;
          if (actualRows === 0) {
            break;
          }
        }
        flush();
        wroteAll = true;
      } finally {
        fileIo.closeSync(f);
      }
    } finally {
      fileIo.closeSync(outFile);
    }
  } catch (e) {
    try {
      if (FileUtil.exists(outPath)) {
        fileIo.unlinkSync(outPath);
      }
    } catch (ue) { /* ignore cleanup error */ }
    return { ok: false, path: '', vertexCount: 0, error: scanErrorText(e as Object) };
  }
  if (!wroteAll) {
    return { ok: false, path: '', vertexCount: 0, error: 'ASCII PLY 写入未完成' };
  }
  return { ok: true, path: outPath, vertexCount: finiteCount, error: '' };
}

/** 检查本地 PLY 并在需要时转换为 ASCII；失败返回原文件并附带 formatError */
export function preparePlyForUpload(srcPath: string, caseId: string): PlyPrepareResult {
  const prefixRes: PrefixReadResult = readPrefix(srcPath);
  if (!prefixRes.ok) {
    return {
      path: srcPath, ascii: false, converted: false, originalFormat: 'unknown',
      vertexCount: 0, formatError: 'PLY 文件为空或无法读取', tempCreated: false
    };
  }
  const header: PlyHeaderInfo | null = parsePlyHeader(prefixRes.bytes);
  if (header === null) {
    return {
      path: srcPath, ascii: false, converted: false, originalFormat: 'unknown',
      vertexCount: 0, formatError: 'PLY 头解析失败（服务端可能无法融合，已按原文件上传）', tempCreated: false
    };
  }
  let headerVertexCount: number = 0;
  if (header.vertexIndex >= 0) {
    headerVertexCount = header.elements[header.vertexIndex].count;
  }
  if (header.format === 'ascii') {
    return {
      path: srcPath, ascii: true, converted: false, originalFormat: 'ascii',
      vertexCount: headerVertexCount, formatError: '', tempCreated: false
    };
  }
  if (header.format.indexOf('binary_little_endian') === 0) {
    try {
      const layout: BinaryPlyLayout = buildLayout(header, prefixRes.size);
      const conv: ConvertOk = convertBinaryLeToAscii(srcPath, caseId, layout);
      if (conv.ok) {
        return {
          path: conv.path, ascii: true, converted: true, originalFormat: header.format,
          vertexCount: conv.vertexCount, formatError: '', tempCreated: true
        };
      }
      return {
        path: srcPath, ascii: false, converted: false, originalFormat: header.format,
        vertexCount: headerVertexCount,
        formatError: `二进制 PLY 转 ASCII 失败：${conv.error}（服务端仅支持 ASCII，已按原文件上传）`,
        tempCreated: false
      };
    } catch (e) {
      return {
        path: srcPath, ascii: false, converted: false, originalFormat: header.format,
        vertexCount: headerVertexCount,
        formatError: `二进制 PLY 转 ASCII 失败：${scanErrorText(e as Object)}（服务端仅支持 ASCII，已按原文件上传）`,
        tempCreated: false
      };
    }
  }
  return {
    path: srcPath, ascii: false, converted: false, originalFormat: header.format,
    vertexCount: headerVertexCount,
    formatError: `不支持的 PLY 格式 ${header.format}（服务端 scan_fusion 仅支持 ASCII，已按原文件上传）`,
    tempCreated: false
  };
}

export class ScanFragmentUploader {
  async upload(req: ScanFragmentUploadRequest): Promise<ScanFragmentUploadResult> {
    const session: ScanSessionRecord = req.session;
    const emptyResult = (ok: boolean, queued: boolean, message: string): ScanFragmentUploadResult => ({
      ok: ok, queued: queued, message: message, fragment_id: '', local_path: '',
      ascii_converted: false, format_error: '', bytes: 0, sha256: '', chunks: 0,
      uploaded_chunks: 0, resumed_chunks: 0, status: ''
    });
    if (session.session_id.length === 0 || session.device_token.length === 0) {
      return emptyResult(false, false, '协同会话已失效，请重新加入（缺少 session_id 或 device_token）');
    }
    if (req.modelPath.length === 0 || !FileUtil.exists(req.modelPath)) {
      return emptyResult(false, false, '本地重建 PLY 不存在，请先完成扫描重建');
    }
    const report = (stage: string, uploaded: number, total: number, percent: number, resumed: number): void => {
      if (req.onProgress !== undefined) {
        req.onProgress({
          stage: stage, uploaded: uploaded, total: total, percent: percent, resumed: resumed
        });
      }
    };

    let prep: PlyPrepareResult;
    try {
      report('preparing', 0, 0, 0, 0);
      prep = preparePlyForUpload(req.modelPath, req.caseId);
    } catch (e) {
      return emptyResult(false, false, `PLY 准备失败：${scanErrorText(e as Object)}`);
    }
    let size: number = 0;
    try {
      size = fileIo.statSync(prep.path).size;
    } catch (e) {
      return emptyResult(false, false, `无法读取片段文件大小：${scanErrorText(e as Object)}`);
    }
    if (size <= 0) {
      return emptyResult(false, false, '片段文件为空');
    }
    const maxMb: number = session.max_fragment_mb;
    if (maxMb > 0 && size > maxMb * 1024 * 1024) {
      if (prep.tempCreated) {
        try {
          fileIo.unlinkSync(prep.path);
        } catch (e) { /* ignore */ }
      }
      return emptyResult(false, false,
        `片段大小 ${(size / (1024 * 1024)).toFixed(1)}MB 超过服务端上限 ${maxMb}MB`);
    }

    let sha256: string = '';
    try {
      report('hash', 0, 0, 0, 0);
      sha256 = await scanSessionClient.sha256File(prep.path);
    } catch (e) {
      return emptyResult(false, false, `SHA256 计算失败：${scanErrorText(e as Object)}`);
    }

    // 生成稳定 fragment_id：同一会话同一源文件（同 sha256）复用
    let fragmentId: string = '';
    try {
      const digest: string = await scanSessionClient.sha256Text(`${session.session_id}|${req.caseId}|${sha256}`);
      const generated: string = `frag_${digest.substring(0, 16)}`;
      const sourceKey: string = `${req.caseId}|${req.modelPath}|${sha256}`;
      fragmentId = scanSessionStore.ensureFragmentId(session.session_id, sourceKey, generated);
    } catch (e) {
      return emptyResult(false, false, `生成片段标识失败：${scanErrorText(e as Object)}`);
    }
    if (scanSessionStore.isUploaded(session.session_id, fragmentId)) {
      if (prep.tempCreated) {
        try {
          fileIo.unlinkSync(prep.path);
        } catch (e) { /* ignore */ }
      }
      const done: ScanFragmentUploadResult = emptyResult(true, false,
        `该片段已上传（${fragmentId}），无需重复上传`);
      done.fragment_id = fragmentId;
      done.sha256 = sha256;
      done.bytes = size;
      done.ascii_converted = prep.converted;
      done.status = 'already_uploaded';
      return done;
    }

    const chunkSize: number = session.chunk_size > 0 ? session.chunk_size : 512 * 1024;
    const name: string = baseName(prep.path);
    const meta: Record<string, Object> = {
      'case_id': req.caseId,
      'device_name': session.device_name,
      'device_id': session.device_id,
      'slice_label': session.slice_label,
      'source_format': prep.originalFormat,
      'ascii_converted': prep.converted,
      'format_error': prep.formatError,
      'vertex_count': prep.vertexCount,
      'room_name': req.roomName !== undefined ? req.roomName : '',
      'real_length': req.realLength !== undefined ? req.realLength : 0,
      'real_width': req.realWidth !== undefined ? req.realWidth : 0,
      'real_height': req.realHeight !== undefined ? req.realHeight : 0
    };

    try {
      const outcome: ScanUploadOutcome = await scanSessionClient.uploadFragment({
        sessionId: session.session_id,
        deviceToken: session.device_token,
        fragmentId: fragmentId,
        name: name,
        localPath: prep.path,
        bytes: size,
        sha256: sha256,
        chunkSize: chunkSize,
        meta: meta,
        onProgress: (p: ScanUploadProgress): void => {
          if (req.onProgress !== undefined) {
            req.onProgress(p);
          }
        }
      });
      scanSessionStore.markUploaded(session.session_id, outcome.fragment_id);
      try {
        await syncQueue.removeByField('scan_fragment', 'fragment_id', outcome.fragment_id);
      } catch (qe) { /* 队列清理失败不影响上传结果 */ }
      if (prep.tempCreated) {
        try {
          fileIo.unlinkSync(prep.path);
        } catch (e) { /* 临时文件清理失败可忽略 */ }
      }
      return {
        ok: true,
        queued: false,
        message: `片段上传完成并校验通过（${outcome.fragment_id}）`,
        fragment_id: outcome.fragment_id,
        // 转换用的临时 ASCII PLY 上传成功后已删除，返回仍存在的原始模型路径
        local_path: prep.tempCreated ? req.modelPath : prep.path,
        ascii_converted: prep.converted,
        format_error: prep.formatError,
        bytes: size,
        sha256: sha256,
        chunks: outcome.chunks,
        uploaded_chunks: outcome.uploaded_chunks,
        resumed_chunks: outcome.resumed_chunks,
        status: outcome.status
      };
    } catch (e) {
      const errMsg: string = scanErrorText(e as Object);
      const payload: Record<string, Object> = {
        'session_id': session.session_id,
        'fragment_id': fragmentId,
        'local_path': prep.path,
        'sha256': sha256,
        'bytes': size,
        'name': name,
        'chunk_size': chunkSize,
        'meta': meta
      };
      const httpStatus: number = e instanceof ScanSessionError ? (e as ScanSessionError).httpStatus : 0;
      const errCode: string = e instanceof ScanSessionError ? (e as ScanSessionError).code : '';
      if (isNonRecoverableUploadError(httpStatus, errCode)) {
        // 不可恢复 4xx / 会话失效：不再无条件入 pending 队列，记录为需人工处理/会话失效供手动重试或删除
        const sessionInvalid: boolean = isSessionInvalidCode(errCode) ||
          (errMsg.indexOf('会话') >= 0 && errMsg.indexOf('失效') >= 0);
        const failStatus: string = sessionInvalid ? 'session_invalid' : 'failed_manual';
        const failReason: string = sessionInvalid ? `协同会话已失效，请重新加入：${errMsg}` : errMsg;
        let recorded: boolean = false;
        try {
          await syncQueue.enqueueWithStatus('scan_fragment', payload, failStatus, failReason);
          recorded = true;
        } catch (qe) {
          console.error('[ScanFragmentUploader] record failed task error');
        }
        return {
          ok: false,
          queued: false,
          message: `片段上传失败：${errMsg}${recorded
            ? (sessionInvalid ? '（已标记为会话失效，请重新加入协同会话）' : '（需人工处理，可在同步队列重试或删除）')
            : ''}`,
          fragment_id: fragmentId,
          local_path: prep.path,
          ascii_converted: prep.converted,
          format_error: prep.formatError,
          bytes: size,
          sha256: sha256,
          chunks: 0,
          uploaded_chunks: 0,
          resumed_chunks: 0,
          status: failStatus
        };
      }
      let queued: boolean = false;
      let queueNote: string = '';
      try {
        await syncQueue.enqueue('scan_fragment', payload);
        queued = true;
      } catch (qe) {
        queueNote = `；离线队列写入失败：${scanErrorText(qe as Object)}`;
      }
      return {
        ok: false,
        queued: queued,
        message: `片段上传失败：${errMsg}${queued ? '（已加入离线队列，联网后自动续传）' : queueNote}`,
        fragment_id: fragmentId,
        local_path: prep.path,
        ascii_converted: prep.converted,
        format_error: prep.formatError,
        bytes: size,
        sha256: sha256,
        chunks: 0,
        uploaded_chunks: 0,
        resumed_chunks: 0,
        status: 'queued'
      };
    }
  }
}

export const scanFragmentUploader: ScanFragmentUploader = new ScanFragmentUploader();

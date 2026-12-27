// 最小 ZIP 写入器（store，不压缩）：保证 OOXML 条目名在根目录，避免 Word/PPT 打不开。
import { FileUtil } from '../common/FileUtil';
import { util } from '@kit.ArkTS';

interface ZipEntry {
  name: string;
  data: Uint8Array;
}

export class ZipWriter {
  private entries: ZipEntry[] = [];
  private static table: number[] | null = null;

  private static crcTable(): number[] {
    if (ZipWriter.table !== null) {
      return ZipWriter.table;
    }
    const t: number[] = [];
    for (let n: number = 0; n < 256; n++) {
      let c: number = n;
      for (let k: number = 0; k < 8; k++) {
        c = (c & 1) !== 0 ? (0xEDB88320 ^ (c >>> 1)) : (c >>> 1);
      }
      t.push(c >>> 0);
    }
    ZipWriter.table = t;
    return t;
  }

  private static crc32(data: Uint8Array): number {
    const t: number[] = ZipWriter.crcTable();
    let c: number = 0xFFFFFFFF;
    for (let i: number = 0; i < data.length; i++) {
      c = t[(c ^ data[i]) & 0xFF] ^ (c >>> 8);
    }
    return (c ^ 0xFFFFFFFF) >>> 0;
  }

  add(name: string, data: Uint8Array): void {
    this.entries.push({ name: name, data: data });
  }

  write(outPath: string): void {
    const enc: util.TextEncoder = new util.TextEncoder();
    const chunks: number[] = [];
    const central: number[] = [];
    let offset: number = 0;

    const u16 = (arr: number[], v: number): void => { arr.push(v & 0xFF, (v >>> 8) & 0xFF); };
    const u32 = (arr: number[], v: number): void => {
      arr.push(v & 0xFF, (v >>> 8) & 0xFF, (v >>> 16) & 0xFF, (v >>> 24) & 0xFF);
    };

    for (const e of this.entries) {
      const name: Uint8Array = enc.encode(e.name);
      const crc: number = ZipWriter.crc32(e.data);
      const local: number[] = [];
      u32(local, 0x04034b50);
      u16(local, 20);
      u16(local, 0x0800);
      u16(local, 0);
      u16(local, 0);
      u16(local, 0);
      u32(local, crc);
      u32(local, e.data.length);
      u32(local, e.data.length);
      u16(local, name.length);
      u16(local, 0);
      for (let i: number = 0; i < name.length; i++) { local.push(name[i]); }
      for (let i: number = 0; i < local.length; i++) { chunks.push(local[i]); }
      for (let i: number = 0; i < e.data.length; i++) { chunks.push(e.data[i]); }

      const cen: number[] = [];
      u32(cen, 0x02014b50);
      u16(cen, 20);
      u16(cen, 20);
      u16(cen, 0x0800);
      u16(cen, 0);
      u16(cen, 0);
      u16(cen, 0);
      u32(cen, crc);
      u32(cen, e.data.length);
      u32(cen, e.data.length);
      u16(cen, name.length);
      u16(cen, 0);
      u16(cen, 0);
      u16(cen, 0);
      u16(cen, 0);
      u32(cen, 0);
      u32(cen, offset);
      for (let i: number = 0; i < name.length; i++) { cen.push(name[i]); }
      for (let i: number = 0; i < cen.length; i++) { central.push(cen[i]); }

      offset += local.length + e.data.length;
    }

    const centralOffset: number = offset;
    const all: number[] = chunks.concat(central);
    const end: number[] = [];
    u32(end, 0x06054b50);
    u16(end, 0);
    u16(end, 0);
    u16(end, this.entries.length);
    u16(end, this.entries.length);
    u32(end, central.length);
    u32(end, centralOffset);
    u16(end, 0);
    for (let i: number = 0; i < end.length; i++) { all.push(end[i]); }

    const bytes: Uint8Array = new Uint8Array(all.length);
    for (let i: number = 0; i < all.length; i++) { bytes[i] = all[i]; }
    const ab: ArrayBuffer = new ArrayBuffer(bytes.length);
    new Uint8Array(ab).set(bytes);
    FileUtil.writeBytes(outPath, ab);
  }
}

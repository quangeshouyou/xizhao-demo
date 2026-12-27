// 麦克风采集：16kHz/16bit/mono PCM，喂给 SpeechAdapter（豆包流式/端侧 CoreSpeechKit）。
// 同时支持“仅录音”模式：ASR 完全不可用时把同一路 PCM 实时写入 16k WAV 文件，避免会议无任何留痕。
import { audio } from '@kit.AudioKit';
import { BusinessError } from '@kit.BasicServicesKit';
import { fileIo } from '@kit.CoreFileKit';
import { FileUtil } from '../common/FileUtil';

const WAV_HEADER_BYTES: number = 44;
const SAMPLE_RATE: number = 16000;
const CHANNELS: number = 1;
const BITS_PER_SAMPLE: number = 16;

export class MicCapturer {
  private capturer: audio.AudioCapturer | null = null;
  private onData: ((buf: ArrayBuffer) => void) | null = null;
  // 16k WAV 落盘状态（仅录音/离线留存）
  private wavFd: number = -1;
  private wavPath: string = '';
  private wavBytes: number = 0;
  private wavFailed: boolean = false;

  private static buildWavHeader(dataBytes: number): ArrayBuffer {
    const ab: ArrayBuffer = new ArrayBuffer(WAV_HEADER_BYTES);
    const v: DataView = new DataView(ab);
    const str = (off: number, s: string): void => {
      for (let i: number = 0; i < s.length; i++) {
        v.setUint8(off + i, s.charCodeAt(i));
      }
    };
    const byteRate: number = SAMPLE_RATE * CHANNELS * (BITS_PER_SAMPLE / 8);
    str(0, 'RIFF');
    v.setUint32(4, 36 + dataBytes, true);
    str(8, 'WAVE');
    str(12, 'fmt ');
    v.setUint32(16, 16, true);
    v.setUint16(20, 1, true); // PCM
    v.setUint16(22, CHANNELS, true);
    v.setUint32(24, SAMPLE_RATE, true);
    v.setUint32(28, byteRate, true);
    v.setUint16(32, CHANNELS * (BITS_PER_SAMPLE / 8), true);
    v.setUint16(34, BITS_PER_SAMPLE, true);
    str(36, 'data');
    v.setUint32(40, dataBytes, true);
    return ab;
  }

  /** 开始把后续采集帧写入 16k/单声道/16bit WAV（可在采集中途调用） */
  startWavRecording(wavPath: string): boolean {
    if (this.wavFd >= 0) {
      return true;
    }
    if (wavPath.length === 0) {
      return false;
    }
    try {
      const slash: number = wavPath.lastIndexOf('/');
      if (slash > 0) {
        FileUtil.ensureDir(wavPath.substring(0, slash));
      }
      const file: fileIo.File = fileIo.openSync(wavPath,
        fileIo.OpenMode.READ_WRITE | fileIo.OpenMode.CREATE | fileIo.OpenMode.TRUNC);
      this.wavFd = file.fd;
      this.wavPath = wavPath;
      this.wavBytes = 0;
      this.wavFailed = false;
      // 先写 44 字节占位头，结束时回填真实长度
      const placeholder: ArrayBuffer = new ArrayBuffer(WAV_HEADER_BYTES);
      fileIo.writeSync(this.wavFd, placeholder, { offset: 0 });
      console.info(`[MicCapturer] wav recording start: ${wavPath}`);
      return true;
    } catch (e) {
      const err = e as BusinessError;
      console.error(`[MicCapturer] startWavRecording failed: ${err.code} ${err.message}`);
      this.wavFd = -1;
      this.wavPath = '';
      this.wavBytes = 0;
      return false;
    }
  }

  /** 结束 WAV 写入并回填头；返回文件路径（未录制返回空串） */
  stopWavRecording(): string {
    if (this.wavFd < 0) {
      return '';
    }
    const path: string = this.wavPath;
    const bytes: number = this.wavBytes;
    try {
      const header: ArrayBuffer = MicCapturer.buildWavHeader(bytes);
      fileIo.writeSync(this.wavFd, header, { offset: 0 });
    } catch (e) {
      const err = e as BusinessError;
      console.error(`[MicCapturer] wav header finalize failed: ${err.code} ${err.message}`);
    }
    try {
      fileIo.closeSync(this.wavFd);
    } catch (e) {
      console.error(`[MicCapturer] wav close failed: ${JSON.stringify(e)}`);
    }
    this.wavFd = -1;
    this.wavPath = '';
    console.info(`[MicCapturer] wav recording saved: ${path} bytes=${bytes} (${(bytes / 32000).toFixed(1)}s)`);
    this.wavBytes = 0;
    return path;
  }

  isWavRecording(): boolean {
    return this.wavFd >= 0;
  }

  wavPathNow(): string {
    return this.wavPath;
  }

  private appendWav(buf: ArrayBuffer): void {
    if (this.wavFd < 0 || this.wavFailed) {
      return;
    }
    try {
      // 只写偶数字节，保证 16bit 采样对齐
      const usable: number = buf.byteLength - (buf.byteLength % 2);
      if (usable <= 0) {
        return;
      }
      const chunk: ArrayBuffer = usable === buf.byteLength ? buf : buf.slice(0, usable);
      fileIo.writeSync(this.wavFd, chunk, { offset: WAV_HEADER_BYTES + this.wavBytes });
      this.wavBytes += usable;
    } catch (e) {
      const err = e as BusinessError;
      console.error(`[MicCapturer] wav append failed: ${err.code} ${err.message}`);
      this.wavFailed = true;
    }
  }

  async start(onData: (buf: ArrayBuffer) => void, wavPath: string = ''): Promise<void> {
    this.onData = onData;
    try {
      const opts: audio.AudioCapturerOptions = {
        streamInfo: {
          samplingRate: audio.AudioSamplingRate.SAMPLE_RATE_16000,
          channels: audio.AudioChannel.CHANNEL_1,
          sampleFormat: audio.AudioSampleFormat.SAMPLE_FORMAT_S16LE,
          encodingType: audio.AudioEncodingType.ENCODING_TYPE_RAW
        },
        capturerInfo: {
          // 语音识别专用源：系统对麦克风做降噪/AGC，显著提升远场准确率
          source: audio.SourceType.SOURCE_TYPE_VOICE_RECOGNITION,
          capturerFlags: 0
        }
      };
      try {
        this.capturer = await audio.createAudioCapturer(opts);
      } catch (e) {
        // 部分设备不支持语音识别专用源时回退普通麦克风
        opts.capturerInfo.source = audio.SourceType.SOURCE_TYPE_MIC;
        this.capturer = await audio.createAudioCapturer(opts);
      }
      this.capturer.on('readData', (buf: ArrayBuffer): void => {
        if (this.onData !== null) {
          this.onData(buf);
        }
        this.appendWav(buf);
      });
      await this.capturer.start();
      if (wavPath.length > 0) {
        this.startWavRecording(wavPath);
      }
    } catch (e) {
      const err = e as BusinessError;
      console.error(`[MicCapturer] start error: ${err.code} ${err.message}`);
      // 启动中途失败（on 注册/start 抛错）时释放已创建的采集器，避免麦克风句柄泄漏
      const failed: audio.AudioCapturer | null = this.capturer;
      this.capturer = null;
      this.onData = null;
      if (failed !== null) {
        try {
          await failed.stop();
        } catch (se) {
          // 未成功启动时 stop 可能抛错，忽略
        }
        try {
          failed.off('readData');
        } catch (oe) {
          // 忽略
        }
        try {
          await failed.release();
        } catch (re) {
          console.error(`[MicCapturer] release after start fail: ${JSON.stringify(re)}`);
        }
      }
      this.stopWavRecording();
      const msg: string = err.message !== undefined && err.message.length > 0
        ? err.message : `麦克风启动失败（${JSON.stringify(e)}）`;
      throw new Error(msg);
    }
  }

  async stop(): Promise<void> {
    const capturer: audio.AudioCapturer | null = this.capturer;
    if (capturer === null) {
      this.onData = null;
      this.stopWavRecording();
      return;
    }
    // 先停止采集，再依次注销监听与释放；任一步异常都不跳过后续释放，避免设备占用
    try {
      await capturer.stop();
    } catch (e) {
      console.error(`[MicCapturer] stop error: ${JSON.stringify(e)}`);
    }
    try {
      capturer.off('readData');
    } catch (e) {
      console.error(`[MicCapturer] off error: ${JSON.stringify(e)}`);
    }
    try {
      await capturer.release();
    } catch (e) {
      console.error(`[MicCapturer] release error: ${JSON.stringify(e)}`);
    }
    this.capturer = null;
    this.onData = null;
    this.stopWavRecording();
  }

  isRunning(): boolean {
    return this.capturer !== null;
  }
}

export const micCapturer: MicCapturer = new MicCapturer();

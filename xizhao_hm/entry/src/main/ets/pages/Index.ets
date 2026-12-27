// 犀照鸿蒙 PC 端主页面：启动本地后端（8765-8768）、用 ArkWeb 承载前端工作台，
// 并运行 Native 网络桥（@ohos.net.http / @ohos.net.webSocket 为 C 后端提供 HTTPS/WS）。
// 前端静态资源来自 rawfile/ui，经 onInterceptRequest 映射到 https://app.local；
// 宿主消息桥与同步令牌通过 javaScriptProxy（window.xzNative）+ 文档开始注入脚本实现。
import { webview } from '@kit.ArkWeb';
import { window, display } from '@kit.ArkUI';
import { common, Want } from '@kit.AbilityKit';
import { BusinessError } from '@kit.BasicServicesKit';
import { hilog } from '@kit.PerformanceAnalysisKit';
import { http, webSocket } from '@kit.NetworkKit';
import { util } from '@kit.ArkTS';
import { resourceManager } from '@kit.LocalizationKit';
import { fileIo, picker, Environment } from '@kit.CoreFileKit';
import BuildProfile from 'BuildProfile';
import xizhao from 'libxizhao.so';
import { HostBridge } from '../host/HostBridge';

const TAG: string = 'XizhaoPC';
const APP_LOCAL_ORIGIN: string = 'https://app.local';
const UI_ENTRY_URL: string = APP_LOCAL_ORIGIN + '/index.html?v=74';
/* 真机 DevTools/自动化排查开关：默认关闭，避免交付包在局域网暴露 ArkWeb 调试端口；排查时临时改为 true 重新构建 */
const ENABLE_WEB_DEBUG: boolean = false;

/* 注册到页面的 window.xzNative：方法由 javaScriptProxy 暴露给 ArkWeb 页面同步调用 */
class XzNativeProxy {
  postCb?: (msg: string) => void;
  tokenCb?: () => string;
  winCb?: (mode: string) => void;
  openCb?: (url: string) => void;
  hostCb?: (reqId: string, action: string, argsJson: string) => void;

  setWindowMode(mode: string): void {
    if (this.winCb) {
      this.winCb(String(mode));
    }
  }

  /* 宿主操控（host.*）原生桥：host.* 动作由 ArkTS 原生模块执行，结果异步调用 window.__xzResolve 回传 */
  hostCall(reqId: string, action: string, argsJson: string): void {
    if (this.hostCb) {
      try {
        this.hostCb(String(reqId), String(action), String(argsJson || '{}'));
      } catch (e) {
      }
    }
  }

  postHostMessage(msg: string): void {
    if (this.postCb) {
      this.postCb(String(msg));
    }
  }

  getSyncToken(): string {
    if (this.tokenCb) {
      return this.tokenCb();
    }
    return '';
  }

  /* 打开外部链接（对应桌面端 ShellExecuteW 的系统浏览器打开） */
  openUrl(url: string): void {
    if (this.openCb) {
      this.openCb(String(url));
    }
  }
}

interface CdpParams {
  x?: number;
  y?: number;
  type?: string;
  text?: string;
  key?: string;
  code?: string;
  deltaX?: number;
  deltaY?: number;
}

interface BridgeJob {
  id: number;
  kind: number;
  wsId?: number;
  method?: string;
  url?: string;
  headers?: string;
  body?: string;
  bodyBase64?: string;
  connectTimeout?: number;
  readTimeout?: number;
}

@Entry
@Component
struct Index {
  controller: webview.WebviewController = new webview.WebviewController();
  @State backendReady: boolean = false;
  @State backendError: string = '';
  @State avoidBottomVp: number = 0;
  @State layoutNudge: number = 0;
  private pageNudged: boolean = false;
  private mainWin: window.Window | null = null;
  private sysBottomPx: number = 0;
  private navBottomPx: number = 0;
  private winStatusNum: number = 0;
  private bridgeTimer: number = -1;
  private wsMap: Map<number, webSocket.WebSocket> = new Map<number, webSocket.WebSocket>();
  private nativeProxy: XzNativeProxy = new XzNativeProxy();
  private resMgr: resourceManager.ResourceManager | null = null;
  private shimScript: string = '';
  private dataDir: string = '';
  private dlDelegate: webview.WebDownloadDelegate | null = null;
  private hostBridge: HostBridge | null = null;
  private hostCallBusy: boolean = false;

  /* ---------------- 导出下载（对齐桌面 WebView2 默认下载） ----------------
   * ArkWeb 的 `<a download>` / blob 下载必须注册 WebDownloadDelegate 才会真正落盘（否则静默丢弃）。
   * 优先保存到系统“下载”目录（若当前应用有权限），否则落应用沙箱 downloads/ 目录，文件名冲突自动加时间戳。
   * 完成后在页面 toast 提示并记录 diag.log，绝不伪造“已导出”。 */
  private setupDownloadDelegate(): void {
    if (this.dlDelegate) return;
    try {
      const d = new webview.WebDownloadDelegate();
      d.onBeforeDownload((item: webview.WebDownloadItem) => {
        try {
          let name: string = item.getSuggestedFileName() || '';
          if (!name) { name = 'download_' + Date.now(); }
          name = name.replace(/[\\/:*?"<>|\x00-\x1f]/g, '_');
          const full: string = this.nextDownloadPath(name);
          this.diagLog('download start name=' + name + ' path=' + full + ' url=' + item.getUrl());
          item.start(full);
        } catch (e) {
          this.diagLog('download start err ' + JSON.stringify(e));
        }
      });
      d.onDownloadUpdated((item: webview.WebDownloadItem) => {
      });
      d.onDownloadFinish((item: webview.WebDownloadItem) => {
        const full: string = item.getFullPath();
        this.diagLog('download finish path=' + full + ' name=' + item.getSuggestedFileName());
        this.notifyDownloadDone(item.getSuggestedFileName(), full);
      });
      d.onDownloadFailed((item: webview.WebDownloadItem) => {
        this.diagLog('download failed code=' + item.getLastErrorCode() + ' url=' + item.getUrl());
        this.notifyDownloadFailed(item.getSuggestedFileName());
      });
      this.controller.setDownloadDelegate(d);
      this.dlDelegate = d;
    } catch (e) {
      this.diagLog('setDownloadDelegate err ' + JSON.stringify(e));
    }
  }

  private nextDownloadPath(name: string): string {
    let dir: string = this.dataDir ? (this.dataDir + '/downloads') : '';
    try {
      const pub: string = Environment.getUserDownloadDir();
      if (pub && pub.length > 0) { dir = pub; }
    } catch (e) {
      /* 无公共下载目录权限：回退应用沙箱 downloads/ */
    }
    if (!dir) { dir = '/data/storage/el2/base/haps/entry/files/downloads'; }
    try {
      if (!fileIo.accessSync(dir)) { fileIo.mkdirSync(dir); }
    } catch (e) {
      this.diagLog('mkdir download dir err ' + JSON.stringify(e));
    }
    return this.uniquePath(dir, name);
  }

  private uniquePath(dir: string, name: string): string {
    let path: string = dir + '/' + name;
    try {
      if (!fileIo.accessSync(path)) return path;
      const dot: number = name.lastIndexOf('.');
      const stem: string = dot > 0 ? name.substring(0, dot) : name;
      const ext: string = dot > 0 ? name.substring(dot) : '';
      let k: number = 0;
      while (fileIo.accessSync(path) && k < 1000) {
        path = dir + '/' + stem + '_' + Date.now() + (k > 0 ? '_' + k : '') + ext;
        k++;
      }
    } catch (e) {
    }
    return path;
  }

  private notifyDownloadDone(name: string, full: string): void {
    try {
      const js: string = '(function(){try{if(typeof toast==="function")toast(' + JSON.stringify('已导出：' + name) +
        ');}catch(e){};try{if(typeof window.__xzOnDownload==="function")window.__xzOnDownload(' +
        JSON.stringify(full) + ');}catch(e){}})();';
      this.controller.runJavaScript(js).catch((err: Object) => {});
    } catch (e) {
    }
  }

  private notifyDownloadFailed(name: string): void {
    try {
      const js: string = '(function(){try{if(typeof toast==="function")toast(' + JSON.stringify('导出失败：' + name) +
        ', true);}catch(e){}})();';
      this.controller.runJavaScript(js).catch((err: Object) => {});
    } catch (e) {
    }
  }

  /* ---------------- 文件选择（input[type=file]） ----------------
   * 桌面 WebView2 自动弹出系统文件选择框；ArkWeb 必须实现 onShowFileSelector 并回传 URI 列表。 */
  private handleFileSelector(event: OnShowFileSelectorEvent): void {
    if (!event) return;
    let accept: string[] = [];
    try {
      accept = event.fileSelector.getAcceptType() || [];
    } catch (e) {
    }
    try {
      const opts = new picker.DocumentSelectOptions();
      opts.maxSelectNumber = 16;
      const filters: string[] = [];
      for (let i = 0; i < accept.length; i++) {
        const a: string = (accept[i] || '').toLowerCase();
        if (a === 'image/*') { filters.push('图片|.jpg,.jpeg,.png,.bmp,.webp,.gif'); }
        else if (a === 'video/*') { filters.push('视频|.mp4,.mov,.mkv,.avi,.webm,.flv,.ts'); }
        else if (a === 'audio/*') { filters.push('音频|.wav,.mp3,.m4a,.aac,.ogg'); }
      }
      if (filters.length > 0) { opts.fileSuffixFilters = filters; }
      const ctx = getContext(this) as common.UIAbilityContext;
      const dvp = new picker.DocumentViewPicker(ctx);
      dvp.select(opts).then((uris: string[]) => {
        try {
          event.result.handleFileList(uris || []);
        } catch (e) {
          this.diagLog('handleFileList err ' + JSON.stringify(e));
        }
      }).catch((err: BusinessError) => {
        this.diagLog('fileSelector cancel/err ' + JSON.stringify(err));
        try { event.result.handleFileList([]); } catch (e) {}
      });
    } catch (e) {
      this.diagLog('fileSelector err ' + JSON.stringify(e));
      try { event.result.handleFileList([]); } catch (e2) {}
    }
  }

  /* 窗口避让区：鸿蒙 2in1 全屏/最大化时系统 Dock 或导航区域可能覆盖窗口底部，
   * 这里读取系统避让区并监听变化，给 Web 容器底部预留安全边距，避免页面底部按钮被遮挡。 */
  private updateAvoidArea(type?: number, area?: window.AvoidArea): void {
    try {
      if (type === window.AvoidAreaType.TYPE_SYSTEM && area) {
        this.sysBottomPx = area.bottomRect.height;
      } else if (type === window.AvoidAreaType.TYPE_NAVIGATION_INDICATOR && area) {
        this.navBottomPx = area.bottomRect.height;
      }
    } catch (e) {
    }
    let px: number = Math.max(this.sysBottomPx, this.navBottomPx);
    let needReserve: boolean = false;
    try {
      const w: window.Window | null = this.mainWin;
      if (w) {
        const st = w.getWindowStatus();
        this.winStatusNum = st as number;
        const prop = w.getWindowProperties();
        const disp = display.getDefaultDisplaySync();
        if (st === window.WindowStatusType.FULL_SCREEN) {
          needReserve = true;
        } else if (prop && prop.windowRect && disp && disp.height > 0 && prop.windowRect.height >= disp.height - 8) {
          /* 窗口高度已覆盖整块屏幕（含 Dock 悬浮区域）时同样预留底部 */
          needReserve = true;
        }
      }
    } catch (e) {
    }
    if (needReserve) {
      px = Math.max(px, vp2px(72));
    }
    const vp: number = px2vp(px);
    if (Math.abs(vp - this.avoidBottomVp) > 0.5) {
      this.avoidBottomVp = vp;
      this.diagLog('avoidBottomVp=' + vp + ' px=' + px + ' status=' + this.winStatusNum);
    }
  }

  private nudgeWindowSize(): void {
    /* 鸿蒙 2in1 上 ArkWeb 在浮窗状态下偶发只渲染不显示（切换到最大化后才正常）：
     * 加载完成后若处于浮窗状态，自动最大化到铺满工作区（底部避让区已按系统 Dock 预留）。 */
    try {
      const w: window.Window | null = this.mainWin;
      if (!w) return;
      let st: number = this.winStatusNum;
      try { st = w.getWindowStatus() as number; } catch (e) {}
      this.winStatusNum = st;
      const big: boolean = st === window.WindowStatusType.FULL_SCREEN || st === window.WindowStatusType.MAXIMIZE ||
        st === window.WindowStatusType.SPLIT_SCREEN;
      this.diagLog('nudgeWindow st=' + st);
      if (!big) {
        w.maximize(window.MaximizePresentation.FOLLOW_APP_IMMERSIVE_SETTING).then(() => {
          this.diagLog('nudgeWindow maximized');
        }).catch((err: Object) => {
          this.diagLog('maxNudge err ' + JSON.stringify(err));
          try { this.controller.refresh(); } catch (e) {}
        });
      }
    } catch (e) {
      this.diagLog('nudgeWindow exception');
    }
  }

  private initWindowInsets(): void {
    try {
      const ctx = getContext(this) as common.UIAbilityContext;
      const d = display.getDefaultDisplaySync();
      this.diagLog('display ' + d.width + 'x' + d.height + ' density=' + d.densityPixels);
      window.getLastWindow(ctx).then((w: window.Window) => {
        this.mainWin = w;
        try {
          this.updateAvoidArea();
          w.on('avoidAreaChange', (data: window.AvoidAreaOptions) => {
            this.diagLog('avoidAreaChange type=' + data.type + ' bottom=' + data.area.bottomRect.height);
            this.updateAvoidArea(data.type, data.area);
          });
          w.on('windowStatusChange', (st: window.WindowStatusType) => {
            this.winStatusNum = st as number;
            this.diagLog('winStatus=' + this.winStatusNum);
            this.updateAvoidArea();
          });
          w.on('windowSizeChange', (sz: window.Size) => {
            this.diagLog('winSize ' + sz.width + 'x' + sz.height + ' status=' + this.winStatusNum);
            this.updateAvoidArea();
          });
        } catch (e) {
        }
      }).catch((err: Object) => {
        this.diagLog('getLastWindow err ' + JSON.stringify(err));
      });
    } catch (e) {
    }
  }

  /* 页面诊断日志：写入数据目录 diag.log，便于 hdc 调试鸿蒙 WebView 加载问题 */
  private diagLog(msg: string): void {
    try {
      if (!this.dataDir) {
        return;
      }
      const f = fileIo.openSync(this.dataDir + '/diag.log',
        fileIo.OpenMode.CREATE | fileIo.OpenMode.WRITE_ONLY | fileIo.OpenMode.APPEND);
      fileIo.writeSync(f.fd, msg + '\n');
      fileIo.closeSync(f);
    } catch (e) {
    }
  }

  /* 递归创建目录（ArkTS fileIo.mkdirSync 只能建单级） */
  private mkdirs(dir: string): void {
    if (!dir || dir === '/' || dir === '.') {
      return;
    }
    try {
      fileIo.mkdirSync(dir);
      return;
    } catch (e) {
    }
    const slash: number = dir.lastIndexOf('/');
    if (slash > 0) {
      this.mkdirs(dir.substring(0, slash));
      try {
        fileIo.mkdirSync(dir);
      } catch (e2) {
      }
    }
  }

  /* 首次启动/升级：按 rawfile/seed_manifest.txt 清单，把随包种子数据（数据库、示例 3D 模型、
   * 历史入库证据文件、PDF 字体、评估数据集等）复制到数据目录；目标已存在的不覆盖（保护用户数据）。 */
  private async ensureSeedData(dataDir: string): Promise<void> {
    try {
      if (!this.resMgr) {
        return;
      }
      const rm = this.resMgr;
      this.mkdirs(dataDir);
      this.mkdirs(dataDir + '/data');
      let manifest: string = '';
      try {
        const mb: Uint8Array = await rm.getRawFileContent('seed_manifest.txt');
        const dec: util.TextDecoder = util.TextDecoder.create('utf-8');
        manifest = dec.decodeToString(mb);
      } catch (e) {
        this.diagLog('seed manifest missing');
        return;
      }
      const lines: string[] = manifest.split('\n');
      let copied: number = 0;
      for (let i = 0; i < lines.length; i++) {
        const rel: string = lines[i].trim();
        if (rel.length === 0 || rel.startsWith('#')) {
          continue;
        }
        const dst: string = dataDir + '/' + rel;
        let exists: boolean = false;
        try {
          exists = fileIo.accessSync(dst) as boolean;
        } catch (e) {
          exists = false;
        }
        if (exists) {
          continue;
        }
        try {
          /* 异步读取资源包并在每个文件间让出事件循环，避免首次启动/覆盖安装时 160MB+ 种子复制阻塞 UI 线程 */
          const bytes: Uint8Array = await rm.getRawFileContent(rel);
          const copy: Uint8Array = new Uint8Array(bytes.byteLength);
          copy.set(bytes);
          const slash: number = dst.lastIndexOf('/');
          if (slash > 0) {
            this.mkdirs(dst.substring(0, slash));
          }
          const f = fileIo.openSync(dst, fileIo.OpenMode.CREATE | fileIo.OpenMode.WRITE_ONLY);
          fileIo.writeSync(f.fd, copy.buffer as ArrayBuffer);
          fileIo.closeSync(f);
          copied++;
          await new Promise<void>((resolve: () => void) => {
            setTimeout(resolve, 0);
          });
        } catch (e) {
          this.diagLog('seed copy err ' + rel);
        }
      }
      if (copied > 0) {
        this.diagLog('seed files copied=' + copied);
      }
    } catch (e) {
      this.diagLog('seed data err ' + JSON.stringify(e));
    }
  }

  /* 异步启动后端（工作线程执行，不阻塞 UI 主线程）；就绪后再加载 WebView */
  private launchBackend(dataDir: string): void {
    this.backendError = '';
    xizhao.startBackend(dataDir).then((rc: number) => {
      hilog.info(0x0000, TAG, 'backend start rc=%{public}d', rc);
      if (rc === 0) {
        this.backendReady = true;
        this.backendError = '';
      } else {
        this.backendReady = false;
        this.backendError = '本地服务启动失败（错误码 ' + rc + '），请点击重试';
        this.diagLog('backend start failed rc=' + rc);
      }
    }).catch((err: Object) => {
      hilog.error(0x0000, TAG, 'backend start error %{public}s', JSON.stringify(err));
      this.backendReady = false;
      this.backendError = '本地服务启动异常，请点击重试';
      this.diagLog('backend start exception ' + JSON.stringify(err));
    });
  }

  aboutToAppear(): void {
    try {
      const ctx = getContext(this) as common.UIAbilityContext;
      const dataDir = ctx.filesDir + '/xizhao';
      this.dataDir = dataDir;
      this.resMgr = ctx.resourceManager;
      if (BuildProfile.DEBUG && ENABLE_WEB_DEBUG) {
        /* 调试构建且显式开启调试开关时，开放本地 CDP 端口便于 hdc 转发后用 DevTools 检查页面与自动化验证 */
        try {
          webview.WebviewController.setWebDebuggingAccess(true, 9222);
          this.diagLog('webDebugging 9222');
        } catch (e) {
          this.diagLog('webDebugging err ' + JSON.stringify(e));
        }
      }
      this.initWindowInsets();
      /* 读取文档开始注入脚本：提供 window.chrome.webview 桥与 fetch/XHR 令牌注入 */
      try {
        const shimBytes: Uint8Array = ctx.resourceManager.getRawFileContentSync('ui/xz_host_shim.js');
        const dec: util.TextDecoder = util.TextDecoder.create('utf-8');
        this.shimScript = dec.decodeToString(shimBytes);
      } catch (e) {
        hilog.error(0x0000, TAG, 'load shim error %{public}s', JSON.stringify(e));
      }
      this.nativeProxy.postCb = (msg: string): void => {
        try {
          xizhao.postHostMessage(msg);
        } catch (e) {
          hilog.error(0x0000, TAG, 'postHostMessage error %{public}s', JSON.stringify(e));
        }
      };
      this.nativeProxy.tokenCb = (): string => {
        try {
          return xizhao.getSyncToken();
        } catch (e) {
          return '';
        }
      };
      /* 前端窗口按钮/现场3D全屏：在鸿蒙端映射为原生窗口最大化/还原/最小化/拖动/关闭 */
      this.nativeProxy.winCb = (mode: string): void => {
        try {
          if (mode === 'close') {
            ctx.terminateSelf().catch((err: Object) => {
              this.diagLog('terminate err ' + JSON.stringify(err));
            });
            return;
          }
          window.getLastWindow(ctx).then((w: window.Window) => {
            if (mode === 'minimize' || mode === 'min') {
              w.minimize();
            } else if (mode === 'maximize') {
              w.maximize();
            } else if (mode === 'restore') {
              w.recover();
            } else if (mode === 'max' || mode === 'toggle') {
              if (w.getWindowStatus() === window.WindowStatusType.MAXIMIZE) {
                w.recover();
              } else {
                w.maximize();
              }
            } else if (mode === 'drag') {
              w.startMoving().catch((err: Object) => {
                this.diagLog('startMoving err ' + JSON.stringify(err));
              });
            }
          }).catch((err: Object) => {
            this.diagLog('winMode err ' + JSON.stringify(err));
          });
        } catch (e) {
        }
      };
      /* 外链打开（对应桌面端 ShellExecuteW）：调用系统浏览器 */
      this.nativeProxy.openCb = (url: string): void => {
        if (!url || (!url.startsWith('http://') && !url.startsWith('https://'))) {
          return;
        }
        try {
          ctx.openLink(url).catch((err: Object) => {
            this.diagLog('openLink err ' + JSON.stringify(err));
            try {
              const want: Want = { action: 'ohos.want.action.viewData', uri: url };
              ctx.startAbility(want).catch((e2: Object) => {
                this.diagLog('startAbility err ' + JSON.stringify(e2));
              });
            } catch (e3) {
            }
          });
        } catch (e) {
        }
      };
      /* 宿主电脑感知与操控（host.*）原生桥：ArkTS 原生实现感知/操控/任务/监控，结果与事件异步回传页面 */
      try {
        const hb: HostBridge = new HostBridge(ctx, dataDir);
        this.hostBridge = hb;
        hb.setSender((reqId: string, payload: string): void => {
          const js: string = '(function(){if(typeof window.__xzResolve==="function")window.__xzResolve(' +
          JSON.stringify(reqId) + ',' + JSON.stringify(payload) + ');})();';
          this.controller.runJavaScript(js).catch((err: Object) => {
            this.diagLog('hostResolveErr ' + JSON.stringify(err));
          });
        });
        hb.setEventSender((name: string, payload: string): void => {
          const js: string = '(function(){if(typeof window.__xzHostEvent==="function")window.__xzHostEvent(' +
          JSON.stringify(name) + ',' + JSON.stringify(payload) + ');})();';
          this.controller.runJavaScript(js).catch((err: Object) => {
          });
        });
        hb.ensureInit().then(() => {
          this.diagLog('hostBridge ready');
        }).catch((err: Object) => {
          this.diagLog('hostBridge init err ' + JSON.stringify(err));
        });
        this.nativeProxy.hostCb = (reqId: string, action: string, argsJson: string): void => {
          hb.handleCall(reqId, action, argsJson);
        };
      } catch (eHost) {
        this.diagLog('hostBridge create err ' + JSON.stringify(eHost));
      }
      this.bridgeTimer = setInterval(() => {
        this.pollOnce();
      }, 16);
      /* 首次启动预置示例数据（脱敏模拟案件与示例 3D 模型）；逐文件异步复制，完成后再启动本地后端 */
      this.ensureSeedData(dataDir).then(() => {
        this.launchBackend(dataDir);
      }).catch(() => {
        this.launchBackend(dataDir);
      });
    } catch (e) {
      hilog.error(0x0000, TAG, 'backend start error %{public}s', JSON.stringify(e));
    }
  }

  /* C 层宿主桥请求泵：Omni 中枢/助手工具/HTTP /host/action 触发的 host.* 在 C 端入队等待，
   * 这里每 16ms 轮询取出一条交给 ArkTS HostBridge.handleAction 真实执行，再回填结果给 C 线程。
   * 串行执行（hostCallBusy）避免宿主配置/任务状态并发竞争；异常/失败如实回填错误信封，C 端另有超时兜底。 */
  private pumpHostCalls(): void {
    if (this.hostCallBusy) {
      return;
    }
    const hb: HostBridge | null = this.hostBridge;
    if (!hb) {
      return;
    }
    let req: string | undefined = undefined;
    try {
      req = xizhao.pollHostCall();
    } catch (e) {
      return;
    }
    if (req === undefined || req === null || req.length === 0) {
      return;
    }
    let id: number = 0;
    let action: string = '';
    let argsJson: string = '{}';
    let actor: string = '';
    let role: string = '';
    try {
      const o: Record<string, Object> = JSON.parse(req) as Record<string, Object>;
      const idv: Object | undefined = o['id'];
      if (typeof idv === 'number') {
        id = idv as number;
      } else if (typeof idv === 'string') {
        id = parseInt(idv as string, 10);
      }
      const av: Object | undefined = o['action'];
      if (typeof av === 'string') {
        action = av as string;
      }
      const js: Object | undefined = o['args'];
      if (typeof js === 'string') {
        argsJson = js as string;
      }
      const uv: Object | undefined = o['user'];
      if (typeof uv === 'string') {
        actor = uv as string;
      }
      const rv: Object | undefined = o['role'];
      if (typeof rv === 'string') {
        role = rv as string;
      }
    } catch (e) {
      return; /* 解析失败：不回填伪结果，C 端按超时如实报错 */
    }
    if (!(id > 0) || action.length === 0) {
      return;
    }
    this.hostCallBusy = true;
    let p: Promise<string>;
    try {
      p = (actor.length > 0 && role.length > 0) ?
        hb.handleBridgeCall(action, argsJson, actor, role) : hb.handleAction(action, argsJson);
    } catch (eSync) {
      // 同步异常也必须复位忙标志并回填错误，避免宿主桥永久卡死
      this.hostCallBusy = false;
      const errEnv: Record<string, Object> = {};
      errEnv['ok'] = false;
      errEnv['action'] = action;
      errEnv['code'] = 'E_INTERNAL';
      errEnv['message'] = '宿主桥同步异常：' + String(eSync);
      errEnv['risk'] = 'low';
      let errPayload: string = '{"ok":false,"code":"E_INTERNAL","message":"宿主桥同步异常"}';
      try {
        errPayload = JSON.stringify(errEnv);
      } catch (e3) {
      }
      try {
        xizhao.completeHostCall(id, errPayload);
      } catch (e2) {
      }
      return;
    }
    p.then((payload: string) => {
      this.hostCallBusy = false;
      try {
        xizhao.completeHostCall(id, payload);
      } catch (e) {
      }
    }).catch((err: Object) => {
      this.hostCallBusy = false;
      const env: Record<string, Object> = {};
      env['ok'] = false;
      env['action'] = action;
      env['code'] = 'E_INTERNAL';
      env['message'] = '宿主桥执行异常：' + String(err);
      env['risk'] = 'low';
      let payload: string = '{"ok":false,"code":"E_INTERNAL","message":"宿主桥执行异常"}';
      try {
        payload = JSON.stringify(env);
      } catch (e2) {
      }
      try {
        xizhao.completeHostCall(id, payload);
      } catch (e3) {
      }
    });
  }

  /* 取出宿主命令执行结果并回传页面：window.__xzResolve(id, out)（JSON.stringify 等价于桌面端 JsEscape） */
  private pumpHostResults(): void {
    for (;;) {
      let id: string | undefined = undefined;
      try {
        id = xizhao.pollHostResultId();
      } catch (e) {
        break;
      }
      if (id === undefined || id === null) {
        break;
      }
      let out: string = '';
      try {
        out = xizhao.takeHostResultBody();
      } catch (e) {
        out = '';
      }
      /* 页面重载/首次加载瞬间可能尚未注册回调：静默忽略过期结果，避免 Uncaught TypeError 污染控制台 */
      const js: string = '(function(){if(typeof window.__xzResolve==="function")window.__xzResolve(' +
        JSON.stringify(id) + ',' + JSON.stringify(out) + ');})();';
      this.controller.runJavaScript(js).catch((err: Object) => {
        hilog.error(0x0000, TAG, 'resolve js error %{public}s', JSON.stringify(err));
      });
    }
  }

  /* https://app.local 是否属于本应用前端静态资源域名 */
  private isAppLocalUrl(url: string): boolean {
    const lower: string = url.toLowerCase();
    let after: string = '';
    if (lower.startsWith('https://app.local')) {
      after = url.substring('https://app.local'.length);
    } else if (lower.startsWith('http://app.local')) {
      after = url.substring('http://app.local'.length);
    } else {
      return false;
    }
    return after.length === 0 || after.startsWith('/') || after.startsWith('?') || after.startsWith('#');
  }

  /* 解析为 rawfile/ui 下的相对路径；非法路径（穿越/编码错误）返回 undefined */
  private resolveAppLocalPath(url: string): string | undefined {
    let u: string = url;
    const hashIdx: number = u.indexOf('#');
    if (hashIdx >= 0) {
      u = u.substring(0, hashIdx);
    }
    const qIdx: number = u.indexOf('?');
    if (qIdx >= 0) {
      u = u.substring(0, qIdx);
    }
    const lower: string = u.toLowerCase();
    let rest: string = '';
    if (lower.startsWith('https://app.local')) {
      rest = u.substring('https://app.local'.length);
    } else if (lower.startsWith('http://app.local')) {
      rest = u.substring('http://app.local'.length);
    } else {
      return undefined;
    }
    if (rest.length > 0 && !rest.startsWith('/')) {
      return undefined;
    }
    if (rest.startsWith('/')) {
      rest = rest.substring(1);
    }
    if (rest.length === 0 || rest.endsWith('/')) {
      rest += 'index.html';
    }
    let decoded: string = rest;
    try {
      decoded = decodeURIComponent(rest);
    } catch (e) {
      return undefined;
    }
    const segs: string[] = decoded.split('/');
    for (let i = 0; i < segs.length; i++) {
      const seg: string = segs[i];
      if (seg.length === 0 || seg === '.' || seg === '..' || seg.indexOf('\\') >= 0) {
        return undefined;
      }
    }
    return decoded;
  }

  /* 同步读取 rawfile/ui/<path>，返回精确长度的 ArrayBuffer */
  private readUiResource(path: string): ArrayBuffer | undefined {
    if (!this.resMgr) {
      return undefined;
    }
    try {
      const bytes: Uint8Array = this.resMgr.getRawFileContentSync('ui/' + path);
      if (!bytes || bytes.byteLength <= 0) {
        return undefined;
      }
      const copy: Uint8Array = new Uint8Array(bytes.byteLength);
      copy.set(bytes);
      return copy.buffer;
    } catch (e) {
      return undefined;
    }
  }

  private mimeForPath(path: string): string {
    const dot: number = path.lastIndexOf('.');
    const ext: string = dot >= 0 ? path.substring(dot + 1).toLowerCase() : '';
    if (ext === 'html' || ext === 'htm') {
      return 'text/html';
    }
    if (ext === 'js' || ext === 'mjs') {
      return 'text/javascript';
    }
    if (ext === 'css') {
      return 'text/css';
    }
    if (ext === 'json') {
      return 'application/json';
    }
    if (ext === 'wasm') {
      return 'application/wasm';
    }
    if (ext === 'svg') {
      return 'image/svg+xml';
    }
    if (ext === 'png') {
      return 'image/png';
    }
    if (ext === 'jpg' || ext === 'jpeg') {
      return 'image/jpeg';
    }
    if (ext === 'gif') {
      return 'image/gif';
    }
    if (ext === 'webp') {
      return 'image/webp';
    }
    if (ext === 'ico') {
      return 'image/x-icon';
    }
    if (ext === 'mp4') {
      return 'video/mp4';
    }
    if (ext === 'mp3') {
      return 'audio/mpeg';
    }
    if (ext === 'wav') {
      return 'audio/wav';
    }
    if (ext === 'woff') {
      return 'font/woff';
    }
    if (ext === 'woff2') {
      return 'font/woff2';
    }
    if (ext === 'ttf') {
      return 'font/ttf';
    }
    return 'application/octet-stream';
  }

  private isTextMime(mime: string): boolean {
    return mime === 'text/html' || mime === 'text/javascript' || mime === 'text/css' ||
      mime === 'application/json' || mime === 'image/svg+xml';
  }

  private makeNotFoundResponse(): WebResourceResponse {
    const resp: WebResourceResponse = new WebResourceResponse();
    resp.setResponseCode(404);
    resp.setReasonMessage('Not Found');
    resp.setResponseMimeType('text/plain');
    resp.setResponseEncoding('utf-8');
    resp.setResponseData('404 Not Found');
    resp.setResponseIsReady(true);
    return resp;
  }

  aboutToDisappear(): void {
    if (this.bridgeTimer >= 0) {
      clearInterval(this.bridgeTimer);
      this.bridgeTimer = -1;
    }
  }

  private pollOnce(): void {
    try {
      this.pumpHostResults();
    } catch (e) {
    }
    try {
      this.pumpHostCalls();
    } catch (e) {
    }
    try {
      const s: string | undefined = xizhao.pollJob();
      if (!s) {
        return;
      }
      const job = JSON.parse(s) as BridgeJob;
      if (job.kind === 1) {
        this.handleHttp(job);
      } else if (job.kind === 2) {
        this.handleWsOpen(job);
      } else if (job.kind === 3) {
        this.handleWsSend(job);
      } else if (job.kind === 4) {
        this.handleWsClose(job);
      } else if (job.kind === 5) {
        this.controller.loadUrl(job.url ?? '');
        xizhao.completeJob(job.id, 1, '', '', 0, '');
      } else if (job.kind === 6) {
        this.controller.runJavaScript(job.body ?? '').then((res: string) => {
          const r: string = typeof res === 'string' ? res as string : '';
          xizhao.completeJob(job.id, 1, '', r, r.length, '');
        }).catch((err: Object) => {
          xizhao.completeJob(job.id, 0, '', '', 0, JSON.stringify(err));
        });
      } else if (job.kind === 7) {
        this.handleCdp(job);
      }
    } catch (e) {
    }
  }

  private parseHeaders(s?: string): Record<string, string> {
    const hdr: Record<string, string> = {};
    if (!s) {
      return hdr;
    }
    const lines: string[] = s.split('\r\n');
    for (let i = 0; i < lines.length; i++) {
      const line = lines[i];
      const idx = line.indexOf(':');
      if (idx > 0) {
        const k = line.substring(0, idx).trim();
        const v = line.substring(idx + 1).trim();
        if (k.length > 0) {
          hdr[k] = v;
        }
      }
    }
    return hdr;
  }

  private handleHttp(job: BridgeJob): void {
    const req = http.createHttp();
    let method: http.RequestMethod = http.RequestMethod.GET;
    if (job.method === 'POST') {
      method = http.RequestMethod.POST;
    } else if (job.method === 'PUT') {
      method = http.RequestMethod.PUT;
    } else if (job.method === 'DELETE') {
      method = http.RequestMethod.DELETE;
    } else if (job.method === 'HEAD') {
      method = http.RequestMethod.HEAD;
    }
    const options: http.HttpRequestOptions = {
      method: method,
      header: this.parseHeaders(job.headers),
      connectTimeout: job.connectTimeout ?? 30000,
      readTimeout: job.readTimeout ?? 30000,
      expectDataType: http.HttpDataType.STRING
    };
    if (job.bodyBase64 && job.bodyBase64.length > 0) {
      /* 二进制请求体（文件上传等）：base64 解码为 ArrayBuffer 原样发送，避免字符串编码损坏字节 */
      try {
        const helper: util.Base64Helper = new util.Base64Helper();
        const src: Uint8Array = helper.decodeSync(job.bodyBase64);
        const copy: Uint8Array = new Uint8Array(src.byteLength);
        copy.set(src);
        options.extraData = copy.buffer as ArrayBuffer;
      } catch (e) {
        xizhao.completeJob(job.id, 0, '', '', 0, 'bodyBase64 decode failed');
        req.destroy();
        return;
      }
    } else if (job.body) {
      options.extraData = job.body;
    }
    req.request(job.url ?? '', options).then((resp: http.HttpResponse) => {
      const body: string = typeof resp.result === 'string' ? resp.result as string : JSON.stringify(resp.result);
      xizhao.completeJob(job.id, resp.responseCode as number, JSON.stringify(resp.header ?? {}), body, body.length, '');
      req.destroy();
    }).catch((err: Object) => {
      xizhao.completeJob(job.id, 0, '', '', 0, JSON.stringify(err));
      req.destroy();
    });
  }

  private handleWsOpen(job: BridgeJob): void {
    const ws = webSocket.createWebSocket();
    this.wsMap.set(job.id, ws);
    this.diagLog('wsOpen id=' + job.id + ' url=' + (job.url ?? ''));
    ws.on('open', () => {
      this.diagLog('wsOpenOk id=' + job.id);
      xizhao.completeJob(job.id, 1, '', '', 0, '');
    });
    ws.on('message', (err: BusinessError, value: string | ArrayBuffer) => {
      let s = '';
      if (typeof value === 'string') {
        s = value as string;
      } else {
        const dec = util.TextDecoder.create('utf-8');
        s = dec.decodeToString(new Uint8Array(value as ArrayBuffer));
      }
      xizhao.wsEvent(job.id, 1, s, s.length);
    });
    ws.on('close', () => {
      xizhao.wsEvent(job.id, 2, '', 0);
      this.wsMap.delete(job.id);
    });
    ws.on('error', (err: BusinessError) => {
      this.diagLog('wsError id=' + job.id + ' ' + JSON.stringify(err));
      xizhao.completeJob(job.id, 0, '', '', 0, JSON.stringify(err));
      xizhao.wsEvent(job.id, 3, '', 0);
      this.wsMap.delete(job.id);
    });
    const opt: webSocket.WebSocketRequestOptions = {
      header: this.parseHeaders(job.headers)
    };
    ws.connect(job.url ?? '', opt, (err: BusinessError) => {
      if (err) {
        this.diagLog('wsConnectErr id=' + job.id + ' ' + JSON.stringify(err));
        xizhao.completeJob(job.id, 0, '', '', 0, JSON.stringify(err));
      }
    });
  }

  private handleWsSend(job: BridgeJob): void {
    const ws = this.wsMap.get(job.wsId ?? 0);
    if (!ws) {
      xizhao.completeJob(job.id, 0, '', '', 0, 'ws not found');
      return;
    }
    ws.send(job.body ?? '', (err: BusinessError) => {
      xizhao.completeJob(job.id, err ? 0 : 1, '', '', 0, err ? JSON.stringify(err) : '');
    });
  }

  private runJsForJob(job: BridgeJob, js: string): void {
    this.controller.runJavaScript(js).then((res: string) => {
      const r: string = typeof res === 'string' ? res as string : '';
      xizhao.completeJob(job.id, 1, '', r, r.length, '');
    }).catch((err: Object) => {
      xizhao.completeJob(job.id, 0, '', '', 0, JSON.stringify(err));
    });
  }

  private handleCdp(job: BridgeJob): void {
    const method: string = job.method ?? '';
    let p: CdpParams = {};
    try {
      p = JSON.parse(job.body ?? '{}') as CdpParams;
    } catch (e) {
    }
    if (method === 'Input.dispatchMouseEvent') {
      const x: number = p.x ?? 0;
      const y: number = p.y ?? 0;
      const ty: string = p.type ?? 'mousePressed';
      if (ty === 'mouseWheel') {
        /* web.scroll → CDP Input.dispatchMouseEvent(type=mouseWheel)：滚动页面或指针下的可滚动容器 */
        const dx: number = p.deltaX ?? 0;
        const dy: number = p.deltaY ?? 0;
        const js = '(function(){try{window.scrollBy({left:' + dx + ',top:' + dy + '});}catch(e){}' +
          'var el=document.elementFromPoint(' + x + ',' + y + ');' +
          'while(el&&el!==document.body&&el!==document.documentElement){' +
          'try{var s=window.getComputedStyle(el);' +
          'if(/(auto|scroll)/.test(s.overflowY)&&el.scrollHeight>el.clientHeight+2){el.scrollTop+=' + dy + ';return "scroll";}' +
          'if(/(auto|scroll)/.test(s.overflowX)&&el.scrollWidth>el.clientWidth+2){el.scrollLeft+=' + dx + ';return "scroll";}}catch(e2){}' +
          'el=el.parentElement;}return "ok";})()';
        this.runJsForJob(job, js);
        return;
      }
      let body = '';
      if (ty === 'mouseReleased') {
        body = "el.dispatchEvent(new MouseEvent('mouseup',o));el.click();return 'click';";
      } else if (ty === 'mouseMoved') {
        body = "el.dispatchEvent(new MouseEvent('mousemove',o));return 'move';";
      } else {
        body = "el.dispatchEvent(new MouseEvent('mousedown',o));return 'down';";
      }
      const js = '(function(){var el=document.elementFromPoint(' + x + ',' + y + ');if(!el)return "noel";' +
        'var o={bubbles:true,cancelable:true,clientX:' + x + ',clientY:' + y + ',button:0,view:window};' +
        body + '})()';
      this.runJsForJob(job, js);
    } else if (method === 'Input.insertText') {
      const text: string = p.text ?? '';
      const js = '(function(){var el=document.activeElement;if(!el)return "noel";' +
        'if("value" in el){el.value=(el.value||"")+' + JSON.stringify(text) + ';}else{el.textContent=(el.textContent||"")+' +
        JSON.stringify(text) + ';}' +
        'el.dispatchEvent(new Event("input",{bubbles:true}));return "ok";})()';
      this.runJsForJob(job, js);
    } else if (method === 'Input.dispatchKeyEvent') {
      const ty: string = p.type ?? 'keyDown';
      const key: string = p.key ?? '';
      const code: string = p.code ?? '';
      const text: string = p.text ?? '';
      let extra = '';
      if (ty !== 'keyUp') {
        /* 近似浏览器默认行为：Enter 提交/点击、Backspace 删除末尾字符、Tab 焦点下移 */
        extra = 'if(!ev.defaultPrevented){' +
          'if(K==="Enter"){var tg=(el.tagName||"").toUpperCase();' +
          'if(tg==="INPUT"&&el.form&&el.form.requestSubmit){try{el.form.requestSubmit();}catch(e2){}}' +
          'else if(tg==="BUTTON"||tg==="A"){try{el.click();}catch(e3){}}}' +
          'else if(K==="Backspace"){var t2=(el.tagName||"").toUpperCase();' +
          'if((t2==="INPUT"||t2==="TEXTAREA")&&typeof el.value==="string"&&el.value.length>0&&' +
          '(el.selectionStart==null||(el.selectionStart===el.selectionEnd&&el.selectionStart===el.value.length))){' +
          'el.value=el.value.slice(0,-1);el.dispatchEvent(new Event("input",{bubbles:true}));}}' +
          'else if(K==="Tab"){var fs=document.querySelectorAll("a[href],button,input,select,textarea,[tabindex]");' +
          'for(var i=0;i<fs.length;i++){if(fs[i]===el){for(var j=1;j<=fs.length;j++){' +
          'var n=fs[(i+j)%fs.length];if(n&&!n.disabled&&n.tabIndex>=0){n.focus();break;}}break;}}}' +
          '}';
      }
      const js = '(function(){var el=document.activeElement||document.body;' +
        'var K=' + JSON.stringify(key) + ';var C=' + JSON.stringify(code) + ';var T=' + JSON.stringify(text) + ';' +
        'var o={bubbles:true,cancelable:true,key:K,code:C,text:T};' +
        'var ev=new KeyboardEvent(' + JSON.stringify(ty === 'keyUp' ? 'keyup' : 'keydown') + ',o);' +
        'el.dispatchEvent(ev);' + extra + 'return "ok";})()';
      this.runJsForJob(job, js);
    } else {
      xizhao.completeJob(job.id, 0, '', '', 0, 'unsupported cdp: ' + method);
    }
  }

  private handleWsClose(job: BridgeJob): void {
    const wsId = job.wsId ?? 0;
    const ws = this.wsMap.get(wsId);
    xizhao.completeJob(job.id, 1, '', '', 0, '');
    if (ws) {
      ws.close(() => {
      });
      this.wsMap.delete(wsId);
    }
  }

  build() {
    Stack() {
      if (this.backendReady) {
      Web({ src: UI_ENTRY_URL, controller: this.controller })
        .javaScriptAccess(true)
        .domStorageAccess(true)
        .fileAccess(true)
        .mixedMode(MixedMode.All)
        .zoomAccess(false)
        .javaScriptProxy({
          object: this.nativeProxy,
          name: 'xzNative',
          methodList: ['postHostMessage', 'getSyncToken', 'setWindowMode', 'openUrl', 'hostCall'],
          controller: this.controller
        })
        .runJavaScriptOnDocumentStart([
          {
            script: this.shimScript,
            scriptRules: ['*']
          }
        ])
        .onPageEnd((event) => {
          const url: string = event ? event.url : '';
          this.diagLog('pageEnd ' + url);
          this.setupDownloadDelegate();
          /* 首次窗口化启动时 ArkWeb 偶发未绘制首帧（窗口尺寸变化后才显示）：
           * 加载完成后对窗口做一次 4vp 的尺寸微调并恢复，强制 ArkWeb 重建绘制表面。 */
          if (!this.pageNudged) {
            this.pageNudged = true;
            setTimeout(() => {
              try {
                this.layoutNudge = 1;
                setTimeout(() => { try { this.layoutNudge = 0; } catch (e) {} }, 260);
              } catch (e) {}
              this.nudgeWindowSize();
            }, 900);
          }
          this.controller.runJavaScript(
            'JSON.stringify({c:!!(window.chrome&&window.chrome.webview),n:!!window.xzNative,s:!!window.__xzHostShimInstalled,r:typeof window.__xzResolve,t:document.title,w:window.innerWidth,h:window.innerHeight,dpr:window.devicePixelRatio})'
          ).then((res: string) => {
            this.diagLog('diag ' + res);
          }).catch((err: Object) => {
            this.diagLog('diagErr ' + JSON.stringify(err));
          });
        })
        .onErrorReceive((event) => {
          if (event) {
            this.diagLog('httpErr ' + event.request.getRequestUrl() + ' ' + event.error.getErrorInfo());
          }
        })
        .onRenderExited((event) => {
          const reason: number = event ? event.renderExitReason : -1;
          this.diagLog('renderExited reason=' + reason);
          /* 渲染进程异常退出后自动恢复页面（登录态与数据在后端，不受影响） */
          setTimeout(() => {
            try {
              this.controller.loadUrl(UI_ENTRY_URL);
            } catch (e) {
            }
          }, 800);
        })
        .onInterceptRequest((event) => {
          const reqUrl: string = event.request.getRequestUrl();
          if (!this.isAppLocalUrl(reqUrl)) {
            /* 非前端静态资源（如本机 876x 接口）交回 Web 内核正常加载 */
            return null;
          }
          const path: string | undefined = this.resolveAppLocalPath(reqUrl);
          if (path === undefined) {
            return this.makeNotFoundResponse();
          }
          const data: ArrayBuffer | undefined = this.readUiResource(path);
          if (data === undefined) {
            return this.makeNotFoundResponse();
          }
          const mime: string = this.mimeForPath(path);
          const resp: WebResourceResponse = new WebResourceResponse();
          resp.setResponseCode(200);
          resp.setResponseMimeType(mime);
          if (this.isTextMime(mime)) {
            resp.setResponseEncoding('utf-8');
          }
          resp.setResponseData(data);
          resp.setResponseIsReady(true);
          return resp;
        })
        .onShowFileSelector((event: OnShowFileSelectorEvent) => {
          this.handleFileSelector(event);
          return true;
        })
        .onPermissionRequest((event) => {
          try {
            const origin: string = event.request.getOrigin();
            if (origin === APP_LOCAL_ORIGIN || origin.startsWith(APP_LOCAL_ORIGIN)) {
              event.request.grant(event.request.getAccessibleResource());
            } else {
              event.request.deny();
            }
          } catch (e) {
          }
        })
        .width('100%')
        .height('100%')
      } else {
        Column({ space: 14 }) {
          Text(this.backendError.length > 0 ? this.backendError : '犀照正在启动…')
            .fontColor(this.backendError.length > 0 ? '#FF8FB8' : '#88A0B8')
            .fontSize(16)
            .textAlign(TextAlign.Center)
          if (this.backendError.length > 0) {
            Button('重试启动')
              .fontSize(15)
              .height(40)
              .backgroundColor('#5B6CFF')
              .onClick(() => {
                this.launchBackend(this.dataDir);
              })
          }
        }
        .width('100%')
        .height('100%')
        .justifyContent(FlexAlign.Center)
      }
    }
    .width('100%')
    .height('100%')
    .padding({ bottom: this.avoidBottomVp + this.layoutNudge })
    .backgroundColor('#0a0c13')
  }
}

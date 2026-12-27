// components/ModelViewer.ets — 3DGS 户型模型自由查看器（支持多房间拼接）
// 用 SpatialReconKit spatialRender 加载 Native 导出的 result.ply（真实高斯泼溅），
// 再用 ArkGraphics3D + Component3D 显示，支持单指旋转、双指缩放。
// modelsJson: JSON 字符串 [{path, room}, ...]，多个房间时按 X 轴偏移拼接显示。
import { Scene, Camera, RenderContext, SceneNodeParameters, Quaternion } from '@kit.ArkGraphics3D';
import { spatialRender } from '@kit.SpatialReconKit';
import { fileIo as fs } from '@kit.CoreFileKit';

interface RoomModel {
  path: string;
  room: string;
}

@Component
export struct ModelViewer {
  @Prop @Watch('onSourceChange') modelsJson: string = '';
  @Prop @Watch('onSourceChange') transformJson: string = '{}';

  private nodeOffsets: number[] = [];
  private loadSeq: number = 0;

  private onSourceChange(): void {
    this.ready = false;
    this.errorMsg = '';
    this.initViewer();
  }

  @State ready: boolean = false;
  @State errorMsg: string = '';

  private renderContext: RenderContext | null = null;
  private scene: Scene | null = null;
  private camera: Camera | null = null;
  private gsNodes: spatialRender.GSNode[] = [];
  private sceneOptions: SceneOptions | null = null;

  private rotX: number = 0;
  private rotY: number = 0;
  private zoomScale: number = 1;
  private pinchBase: number = 1;
  private lastPanX: number = 0;
  private lastPanY: number = 0;
  private baseScaleX: number = 1; private baseScaleY: number = 1; private baseScaleZ: number = 1;
  private baseRotX: number = 0; private baseRotY: number = 0; private baseRotZ: number = 0;
  private basePosX: number = 0; private basePosY: number = 0; private basePosZ: number = 0;
  private userPanX: number = 0; private userPanY: number = 0; private userPanZ: number = 0;
  private lastTwoX: number = 0; private lastTwoY: number = 0;

  aboutToAppear(): void {
    this.initViewer();
  }

  aboutToDisappear(): void {
    this.scene = null;
    this.camera = null;
    this.gsNodes = [];
    this.sceneOptions = null;
    this.renderContext = null;
  }

  private async initViewer(): Promise<void> {
    const seq: number = ++this.loadSeq;
    this.gsNodes = [];
    this.nodeOffsets = [];
    try {
      const t = JSON.parse(this.transformJson) as Record<string, number>;
      this.baseScaleX = Number(t['scale_x'] ?? 1); this.baseScaleY = Number(t['scale_y'] ?? 1); this.baseScaleZ = Number(t['scale_z'] ?? 1);
      this.baseRotX = Number(t['rotation_x'] ?? 0); this.baseRotY = Number(t['rotation_y'] ?? 0); this.baseRotZ = Number(t['rotation_z'] ?? 0);
      this.basePosX = Number(t['offset_x'] ?? 0); this.basePosY = Number(t['offset_y'] ?? 0); this.basePosZ = Number(t['offset_z'] ?? 0);
    } catch (e) {}
    let models: RoomModel[] = [];
    try {
      models = JSON.parse(this.modelsJson) as RoomModel[];
    } catch (e) {
      this.errorMsg = '模型列表解析失败';
      return;
    }
    if (models.length === 0) {
      this.errorMsg = '模型路径为空';
      return;
    }

    try {
      const rc: RenderContext | null = Scene.getDefaultRenderContext();
      if (rc == null) {
        this.errorMsg = '当前设备不支持 3D 渲染';
        return;
      }
      this.renderContext = rc;

      const pluginLoaded: boolean = await rc.loadPlugin(spatialRender.GSPlugin.PLUGIN_ID);
      if (!pluginLoaded) {
        this.errorMsg = 'GS 插件加载失败（设备可能不支持 3DGS 渲染）';
        return;
      }

      const scene: Scene = await Scene.load();
      if (seq !== this.loadSeq) { return; }
      this.scene = scene;

      const cameraParams: SceneNodeParameters = { name: 'camera' };
      const cam: Camera = await scene.getResourceFactory().createCamera(cameraParams);
      cam.enabled = true;
      cam.position = { x: 0, y: 0, z: 6 };
      this.camera = cam;

      // 逐房间加载 3DGS 模型，按 X 轴偏移拼接（简单拼接，精确门对门对齐后续做）
      for (let i = 0; i < models.length; i++) {
        const m = models[i];
        try {
          const f = fs.openSync(m.path, fs.OpenMode.READ_ONLY);
          fs.closeSync(f);
        } catch (e) {
          continue; // 该房间文件不存在，跳过
        }
        const uri: string = `file://${m.path}`;
        const node: spatialRender.GSNode = await spatialRender.GSPlugin.loadGSNode(scene, { uri: uri });
        if (seq !== this.loadSeq) {
          // 期间来源已切换：丢弃本次加载结果，避免新旧节点混入同一实例
          return;
        }
        // 记住每个房间的基础偏移，applyTransform 时在此基础上叠加用户变换
        this.nodeOffsets.push(i * 6.0);
        node.position = { x: i * 6.0, y: 0, z: 0 };
        this.gsNodes.push(node);
      }
      if (seq !== this.loadSeq) return;

      if (this.gsNodes.length === 0) {
        this.errorMsg = '没有可加载的模型文件';
        return;
      }

      this.sceneOptions = { scene: scene, modelType: ModelType.SURFACE };
      this.ready = true;
      this.applyTransform();
    } catch (e) {
      this.errorMsg = `加载模型失败：${JSON.stringify(e)}`;
    }
  }

  private applyTransform(): void {
    const rx: number = this.rotX + this.baseRotX;
    const ry: number = this.rotY + this.baseRotY;
    const halfX: number = rx / 2;
    const halfY: number = ry / 2;
    const qX: Quaternion = { x: Math.sin(halfX), y: 0, z: 0, w: Math.cos(halfX) };
    const qY: Quaternion = { x: 0, y: Math.sin(halfY), z: 0, w: Math.cos(halfY) };
    let rot = this.mulQuat(qY, qX);
    if (Math.abs(this.baseRotZ) > 0.0001) {
      const halfZ: number = this.baseRotZ / 2;
      const qZ: Quaternion = { x: 0, y: 0, z: Math.sin(halfZ), w: Math.cos(halfZ) };
      rot = this.mulQuat(qZ, rot);
    }
    for (let i = 0; i < this.gsNodes.length; i++) {
      const node = this.gsNodes[i];
      const roomOffset: number = (i < this.nodeOffsets.length) ? this.nodeOffsets[i] : 0;
      node.rotation = rot;
      node.scale = {
        x: this.zoomScale * this.baseScaleX,
        y: this.zoomScale * this.baseScaleY,
        z: this.zoomScale * this.baseScaleZ
      };
      node.position = {
        x: this.basePosX + this.userPanX + roomOffset,
        y: this.basePosY + this.userPanY,
        z: this.basePosZ + this.userPanZ
      };
    }
  }

  private mulQuat(a: Quaternion, b: Quaternion): Quaternion {
    return {
      x: a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
      y: a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
      z: a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
      w: a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z
    };
  }

  private onPanUpdate(x: number, y: number): void {
    const dx: number = x - this.lastPanX;
    const dy: number = y - this.lastPanY;
    this.lastPanX = x;
    this.lastPanY = y;

    this.rotY += dx * 0.01;
    this.rotX += dy * 0.01;
    this.rotX = Math.max(-1.2, Math.min(1.2, this.rotX));
    this.applyTransform();
  }

  private onPinchStart(): void {
    this.pinchBase = this.zoomScale;
  }

  /** 双指无级缩放：以本次手势起点为基准累乘，不设上下限（仅防 0/负数） */
  private onPinchUpdate(scale: number): void {
    this.zoomScale = Math.max(0.01, this.pinchBase * scale);
    this.applyTransform();
  }

  private move(dx: number, dy: number, dz: number): void {
    this.userPanX += dx;
    this.userPanY += dy;
    this.userPanZ += dz;
    this.applyTransform();
  }

  private resetView(): void {
    this.rotX = 0; this.rotY = 0; this.zoomScale = 1;
    this.userPanX = 0; this.userPanY = 0; this.userPanZ = 0;
    this.applyTransform();
  }

  build() {
    Column({ space: 8 }) {
      if (this.ready && this.sceneOptions != null) {
        Stack() {
          Component3D(this.sceneOptions)
            .width('100%')
            .height('100%')

          Text('单指旋转 · 双指无级缩放 · 三指平移 · 下方六向移动')
            .fontSize(12)
            .fontColor('#aeb6c8')
            .backgroundColor('#800b1420')
            .borderRadius(12)
            .padding({ left: 10, right: 10, top: 4, bottom: 4 })
            .position({ x: '50%', y: 16 })
            .translate({ x: '-50%' })
        }
        .width('100%')
        .height(380)
        .borderRadius(18)
        .clip(true)
        .backgroundColor('#0b1420')
        .gesture(
          GestureGroup(GestureMode.Parallel,
            PanGesture()
              .onActionStart(() => {
                this.lastPanX = 0;
                this.lastPanY = 0;
              })
              .onActionUpdate((event: GestureEvent) => {
                this.onPanUpdate(event.offsetX, event.offsetY);
              }),
            PinchGesture()
              .onActionStart(() => { this.onPinchStart(); })
              .onActionUpdate((event: GestureEvent) => {
                this.onPinchUpdate(event.scale);
              }),
            PanGesture({ fingers: 3 })
              .onActionStart(() => {
                this.lastTwoX = 0; this.lastTwoY = 0;
              })
              .onActionUpdate((event: GestureEvent) => {
                const dx = event.offsetX - this.lastTwoX;
                const dy = event.offsetY - this.lastTwoY;
                this.lastTwoX = event.offsetX;
                this.lastTwoY = event.offsetY;
                this.userPanX += dx * 0.01;
                this.userPanY -= dy * 0.01;
                this.applyTransform();
              })
          )
        )
        Row({ space: 5 }) {
          Text('←').fontSize(14).fontColor('#FFFFFF').padding(8).backgroundColor('#33FFFFFF').borderRadius(8)
            .onClick(() => { this.move(-0.3, 0, 0); })
          Text('→').fontSize(14).fontColor('#FFFFFF').padding(8).backgroundColor('#33FFFFFF').borderRadius(8)
            .onClick(() => { this.move(0.3, 0, 0); })
          Text('↑').fontSize(14).fontColor('#FFFFFF').padding(8).backgroundColor('#33FFFFFF').borderRadius(8)
            .onClick(() => { this.move(0, 0.3, 0); })
          Text('↓').fontSize(14).fontColor('#FFFFFF').padding(8).backgroundColor('#33FFFFFF').borderRadius(8)
            .onClick(() => { this.move(0, -0.3, 0); })
          Text('近').fontSize(12).fontColor('#FFFFFF').padding(8).backgroundColor('#33FFFFFF').borderRadius(8)
            .onClick(() => { this.move(0, 0, 0.5); })
          Text('远').fontSize(12).fontColor('#FFFFFF').padding(8).backgroundColor('#33FFFFFF').borderRadius(8)
            .onClick(() => { this.move(0, 0, -0.5); })
          Text('复位').fontSize(11).fontColor('#4dd6ff').padding(8).backgroundColor('#22FFFFFF').borderRadius(8)
            .onClick(() => { this.resetView(); })
        }
        .width('100%')
        .justifyContent(FlexAlign.Center)
      } else {
        Column({ space: 8 }) {
          LoadingProgress()
            .width(36)
            .height(36)
            .color('#4dd6ff')
          Text(this.errorMsg ? this.errorMsg : '正在加载 3D 模型…')
            .fontSize(13)
            .fontColor('#aeb6c8')
            .textAlign(TextAlign.Center)
        }
        .width('100%')
        .height(380)
        .justifyContent(FlexAlign.Center)
        .borderRadius(18)
        .backgroundColor('#0b1420')
      }
    }
    .width('100%')
  }
}

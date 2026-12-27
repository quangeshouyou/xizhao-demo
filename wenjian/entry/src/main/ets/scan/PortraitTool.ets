// 闻简「模拟画像」工具：口述/群众描述 → 大模型抽取特征（或现场结构）→ 犀照后端照片级写实画像/现场还原图
// （后端未配置云端图像 Key 时自动使用桌面端本地离线写实引擎 SD1.5 Realistic Vision，离线照片级）
// → 可保存入库并存入案件证据链（/portrait/ai_features、/portrait/ai_image、/portrait/scene_recon、/portrait/save）。
import { http } from '@kit.NetworkKit';
import { webview } from '@kit.ArkWeb';
import { BusinessError } from '@kit.BasicServicesKit';
import { Theme } from '../theme/Theme';
import { AgentConfig } from '../agent/AgentTypes';
import { agentRepo } from '../agent/AgentRepository';
import { syncAuthHeaders } from '../agent/SyncAuth';
import { networkMonitor } from '../common/NetworkMonitor';

interface FieldDef {
  k: string;
  label: string;
  options: string[];
}

interface PtTune {
  x: number;
  y: number;
  scale: number;
  rotY: number;
  rotX: number;
  faceW: number;
  faceH: number;
}

interface Pt3DOpts {
  type: string;
  scene: Record<string, Object>;
  tune: PtTune;
}

interface Pt3DPayload {
  features: Record<string, Object>;
  opts: Pt3DOpts;
}

interface PortraitItem {
  id: string;
  targetType: string;
  name: string;
  note: string;
  featuresJson: string;
  pngB64: string;
  aiGenerated: boolean;
  evidenceId: string;
}

const FORMS: Record<string, FieldDef[]> = {
  'suspect': [
    { k: 'gender', label: '性别', options: ['男', '女', '不确定'] },
    { k: 'age_range', label: '年龄段', options: ['10-20岁', '20-30岁', '30-40岁', '40-50岁', '50-60岁', '60岁以上'] },
    { k: 'face_shape', label: '脸型', options: ['圆脸', '方脸', '长脸', '瓜子脸', '菱形脸', '鹅蛋脸', '国字脸', '心形脸', '三角脸', '梨形脸'] },
    { k: 'skin_tone', label: '肤色', options: ['白皙', '偏白', '正常', '偏黄', '偏黑', '黝黑'] },
    { k: 'hair_style', label: '发型', options: ['短发', '长发', '寸头', '平头', '光头', '卷发', '马尾', '丸子头', '刘海', '偏分', '背头', '刺猬头', '波波头', '双马尾', '脏辫', '爆炸头', '地中海', '盘发', '中分', '齐耳短发'] },
    { k: 'hair_color', label: '发色', options: ['黑色', '棕色', '黄色', '白色', '花白', '红色', '蓝色', '绿色', '紫色', '灰色', '金色', '染发'] },
    { k: 'eyebrows', label: '眉毛', options: ['浓眉', '细眉', '柳叶眉', '剑眉', '一字眉', '八字眉', '弯眉', '断眉', '挑眉', '稀疏眉'] },
    { k: 'eyes', label: '眼睛', options: ['大眼', '小眼', '双眼皮', '单眼皮', '三角眼', '丹凤眼', '下垂眼', '上挑眼', '杏眼', '细长眼', '圆眼'] },
    { k: 'eye_color', label: '眼色', options: ['黑色', '棕色', '深褐色', '蓝色', '绿色', '灰色', '其他'] },
    { k: 'nose', label: '鼻子', options: ['高鼻梁', '塌鼻梁', '鹰钩鼻', '宽鼻', '蒜头鼻', '朝天鼻', '直鼻', '歪鼻', '短鼻', '长鼻'] },
    { k: 'mouth', label: '嘴型', options: ['薄唇', '厚唇', '宽嘴', '小嘴', '嘴角上扬', '嘴角下垂', '歪嘴', '咧嘴', '抿嘴'] },
    { k: 'beard', label: '胡须', options: ['无', '胡茬', '络腮胡', '山羊胡', '八字胡', '全须', '下巴短须', '青皮胡'] },
    { k: 'mustache', label: '唇须', options: ['无', '短须', '八字胡', '一字胡', '浓密唇须'] },
    { k: 'glasses', label: '眼镜', options: ['无', '黑框眼镜', '金属框眼镜', '无框眼镜', '半框眼镜', '墨镜', '老花镜', '护目镜', '圆框眼镜', '方框眼镜'] },
    { k: 'hat', label: '帽子', options: ['无', '鸭舌帽', '棒球帽', '毛线帽', '渔夫帽', '安全帽', '礼帽', '头巾', '头盔', '草帽', '贝雷帽', '头套'] },
    { k: 'mask', label: '口罩面罩', options: ['无', '口罩', '医用口罩', 'N95口罩', '面罩', '围巾遮脸', '头套', '丝巾遮脸'] },
    { k: 'build', label: '体型', options: ['瘦', '偏瘦', '中等', '壮实', '偏胖', '健壮', '肌肉型'] },
    { k: 'expression', label: '表情', options: ['自然', '平静', '凶狠', '慌张', '阴沉', '微笑', '愤怒', '痛苦', '紧张', '惊恐', '冷漠', '得意', '疲惫', '悲伤', '警惕'] },
    { k: 'clothing_style', label: '上衣款式', options: ['T恤', '衬衫', 'POLO衫', '卫衣', '连帽卫衣', '针织衫', '毛衣', '夹克', '皮夹克', '牛仔外套', '西装外套', '风衣', '大衣', '羽绒服', '棉服', '冲锋衣', '运动服', '背心', '马甲', '连衣裙', '制服', '工装', '雨衣', '其他'] },
    { k: 'clothing_pattern', label: '衣着花纹', options: ['纯色', '条纹', '横条纹', '竖条纹', '格子', '波点', '印花', '字母', '数字', '迷彩', '拼色', '撞色', '刺绣', '破洞', '做旧', '其他'] },
    { k: 'clothing_top', label: '上衣描述', options: [] },
    { k: 'clothing_bottom', label: '下装', options: [] },
    { k: 'shoes_type', label: '鞋类', options: ['运动鞋', '皮鞋', '靴子', '凉鞋', '拖鞋', '布鞋', '高跟鞋', '雪地靴', '解放鞋', '雨靴', '帆布鞋', '其他'] },
    { k: 'bag_style', label: '包袋款式', options: ['双肩包', '单肩包', '斜挎包', '手提包', '公文包', '帆布包', '腰包', '塑料袋', '纸袋', '编织袋', '拉杆箱', '其他'] },
    { k: 'accessories', label: '饰品配件', options: [] },
    { k: 'scar_mark', label: '疤痕/痣/纹身', options: [] }
  ],
  'vehicle': [
    { k: 'vehicle_type', label: '车辆类型', options: ['轿车', '两厢轿车', '三厢轿车', 'SUV', 'MPV面包车', '面包车', '商务车', '皮卡', '小货车', '厢式货车', '平板货车', '自卸车', '客车', '大巴', '公交车', '出租车', '警车', '摩托车', '踏板摩托', '电动自行车', '自行车', '三轮车', '船', '其他', '不确定'] },
    { k: 'color', label: '主色', options: ['黑色', '白色', '银灰', '灰色', '红色', '酒红', '蓝色', '深蓝', '黄色', '绿色', '军绿', '棕色', '橙色', '紫色', '粉色', '双拼色', '其他'] },
    { k: 'color2', label: '副色/双拼', options: ['无', '黑色', '白色', '银灰', '灰色', '红色', '蓝色', '黄色', '绿色', '棕色', '橙色'] },
    { k: 'pattern', label: '涂装样式', options: ['纯色', '双拼', '条纹', '迷彩', '贴膜', '警用涂装', '反光条', '广告涂装', '其他'] },
    { k: 'body_style', label: '车身形式', options: ['两厢', '三厢', '高顶', '厢式', '平板', 'MPV', '越野', '敞篷', '皮卡', '厢货', '溜背', '加长'] },
    { k: 'windows', label: '车窗', options: ['透明', '深色', '贴膜', '部分遮挡', '无窗', '后窗贴纸', '窗帘遮挡'] },
    { k: 'lights', label: '车灯', options: ['普通', '圆形大灯', '方形大灯', '贯穿尾灯', 'LED', '破损', '关闭', '加装射灯'] },
    { k: 'plate', label: '车牌', options: [] },
    { k: 'brand_mark', label: '车标/品牌', options: [] },
    { k: 'text_mark', label: '车身文字标识', options: [] },
    { k: 'roof_sign', label: '车顶标识', options: ['无', '警灯', '出租车顶灯', '网约车标识', '行李架', '广告牌', '大喇叭', '遮阳棚', '备胎架'] },
    { k: 'cargo', label: '载物', options: ['无', '货物', '箱体', '梯子', '油桶', '篷布', '家具', '建材', '液化气罐', '包裹', '散货', '其他'] },
    { k: 'damage', label: '破损', options: ['无', '划痕', '凹陷', '破损', '多处破损', '泥渍', '锈蚀', '缺件', '追尾痕迹', '玻璃碎裂', '其他'] },
    { k: 'modification', label: '改装', options: ['无', '尾翼', '行李架', '警灯', '喇叭', '贴膜', '改色', '升高底盘', '大轮毂', '排气改装', '加装棚架', '其他'] },
    { k: 'direction', label: '行驶方向/朝向', options: ['由东向西', '由西向东', '由南向北', '由北向南', '向左侧', '向右侧', '背向镜头', '面向镜头', '斜向行驶', '停放中'] },
    { k: 'size', label: '尺寸大小', options: ['小型', '紧凑型', '中型', '中大型', '大型', '不确定'] }
  ],
  'evidence': [
    { k: 'category', label: '物品类别', options: ['手机', '平板', '笔记本电脑', '移动硬盘', 'U盘', '相机', '耳机', '充电宝', '电子设备', '双肩包', '手提包', '斜挎包', '单肩包', '拉杆箱', '行李箱', '纸袋', '塑料袋', '编织袋', '刀具', '棍棒', '工具', '扳手', '螺丝刀', '剪钳', '锤子', '鞋', '帽子', '手套', '衣物', '丝巾', '手表', '首饰', '证件', '银行卡', '钥匙', '雨伞', '口罩', '水杯', '瓶子', '酒瓶', '烟盒', '打火机', '纸箱', '木箱', '锁具', '绳索', '胶带', '现金', '药品', '其他'] },
    { k: 'shape', label: '形状', options: ['圆形', '方形', '长方形', '长条形', '椭圆形', '圆柱形', '扁平', '不规则'] },
    { k: 'color', label: '主色', options: ['黑色', '白色', '灰色', '红色', '蓝色', '黄色', '绿色', '棕色', '银色', '金色', '橙色', '紫色', '粉色', '透明', '花色', '迷彩', '其他'] },
    { k: 'color2', label: '副色', options: ['无', '黑色', '白色', '红色', '蓝色', '银色', '金色', '绿色', '黄色'] },
    { k: 'material', label: '材质', options: ['塑料', '金属', '皮革', '帆布', '尼龙', '玻璃', '木质', '纸质', '织物', '陶瓷', '橡胶', '其他'] },
    { k: 'brand', label: '品牌/型号', options: [] },
    { k: 'size', label: '尺寸', options: [] },
    { k: 'text_mark', label: '文字/编号/logo', options: [] },
    { k: 'damage', label: '破损', options: ['无', '划痕', '污渍', '破损', '缺失部件', '变形', '烧灼', '水渍', '其他'] },
    { k: 'features', label: '明显特征', options: [] },
    { k: 'quantity', label: '数量', options: [] },
    { k: 'stains', label: '污渍/残留物', options: [] }
  ]
};

const TARGETS: string[] = ['suspect', 'evidence', 'vehicle', 'scene'];
const TARGET_NAMES: string[] = ['嫌疑人', '物证/物体', '车辆/交通', '现场还原'];

@Component
export struct PortraitTool {
  @Prop caseId: string = '';
  @Prop caseLabel: string = '';
  @Prop deviceName: string = '';
  onDone: () => void = (): void => {};

  @State private target: string = 'suspect';
  @State private desc: string = '';
  @State private name: string = '';
  @State private note: string = '';
  @State private features: Record<string, string> = {};
  @State private sceneFeaturesJson: string = '';
  @State private busy: boolean = false;
  @State private status: string = '';
  @State private errorMsg: string = '';
  @State private imageB64: string = '';
  @State private imageInfo: string = '';
  @State private savedInfo: string = '';
  @State private asEvidence: boolean = true;
  @State private webReady: boolean = false;
  @State private saved: PortraitItem[] = [];
  @State private galleryMsg: string = '';
  @State private previewB64: string = '';
  @State private previewName: string = '';
  @State private previewIndex: number = -1;
  private webCtl: webview.WebviewController = new webview.WebviewController();

  private apiBase(): string {
    const cfg: AgentConfig = agentRepo.getConfig();
    return cfg.baseUrl.trim().replace(/\/+$/, '');
  }

  private strOf(o: Record<string, Object> | null, k: string): string {
    if (o === null) {
      return '';
    }
    const v: Object | undefined = o[k];
    return typeof v === 'string' ? v as string : '';
  }

  private copyFeatures(): Record<string, Object> {
    const out: Record<string, Object> = {};
    const ks: string[] = Object.keys(this.features);
    for (let i = 0; i < ks.length; i++) {
      out[ks[i]] = this.features[ks[i]];
    }
    return out;
  }

  private tryParseObj(json: string): Record<string, Object> {
    const empty: Record<string, Object> = {};
    if (json.length === 0) {
      return empty;
    }
    try {
      const o: Object = JSON.parse(json) as Object;
      if (o !== null && typeof o === 'object' && !Array.isArray(o)) {
        return o as Record<string, Object>;
      }
    } catch (e) {
      return empty;
    }
    return empty;
  }

  private async postJson(path: string, payload: Record<string, Object>): Promise<Record<string, Object> | null> {
    const base: string = this.apiBase();
    if (base.length === 0) {
      this.errorMsg = '未配置犀照地址：请先在设置中连接桌面端（犀照后端）';
      return null;
    }
    if (!networkMonitor.isOnline()) {
      this.errorMsg = '当前离线，无法连接犀照后端生成写实画像';
      return null;
    }
    const cfg: AgentConfig = agentRepo.getConfig();
    const req: http.HttpRequest = http.createHttp();
    try {
      const res: http.HttpResponse = await req.request(`${base}${path}`, {
        method: http.RequestMethod.POST,
        header: syncAuthHeaders(cfg, true),
        extraData: JSON.stringify(payload),
        expectDataType: http.HttpDataType.STRING,
        connectTimeout: 8000,
        readTimeout: 180000
      });
      const text: string = typeof res.result === 'string' ? res.result as string : '';
      if (res.responseCode >= 200 && res.responseCode < 300) {
        try {
          return JSON.parse(text) as Record<string, Object>;
        } catch (e) {
          this.errorMsg = '后端返回不是合法 JSON';
          return null;
        }
      }
      this.errorMsg = `请求失败：HTTP ${res.responseCode} ${text.slice(0, 140)}`;
      return null;
    } catch (e) {
      const msg: string = e instanceof Error ? e.message : `${e}`;
      this.errorMsg = `网络请求失败：${msg}`;
      return null;
    } finally {
      req.destroy();
    }
  }

  private async getJson(path: string): Promise<Record<string, Object> | null> {
    const base: string = this.apiBase();
    if (base.length === 0 || !networkMonitor.isOnline()) {
      return null;
    }
    const cfg: AgentConfig = agentRepo.getConfig();
    const req: http.HttpRequest = http.createHttp();
    try {
      const res: http.HttpResponse = await req.request(`${base}${path}`, {
        method: http.RequestMethod.GET,
        header: syncAuthHeaders(cfg, false),
        expectDataType: http.HttpDataType.STRING,
        connectTimeout: 6000,
        readTimeout: 30000
      });
      const text: string = typeof res.result === 'string' ? res.result as string : '';
      if (res.responseCode >= 200 && res.responseCode < 300) {
        try {
          return JSON.parse(text) as Record<string, Object>;
        } catch (e) {
          return null;
        }
      }
      return null;
    } catch (e) {
      return null;
    } finally {
      req.destroy();
    }
  }

  private strOfAny(o: Record<string, Object> | null, k: string): string {
    if (o === null) {
      return '';
    }
    const v: Object | undefined = o[k];
    if (typeof v === 'string') {
      return v as string;
    }
    if (typeof v === 'number' || typeof v === 'boolean') {
      return `${v}`;
    }
    return '';
  }

  private iconOf(k: string, opt: string): string {
    const o: string = opt;
    if (k === 'gender') { return o.indexOf('男') >= 0 ? '👨' : (o.indexOf('女') >= 0 ? '👩' : '❓'); }
    if (k === 'age_range') {
      if (o.indexOf('10') >= 0 || o.indexOf('20') >= 0) { return '🧒'; }
      if (o.indexOf('30') >= 0) { return '👨'; }
      if (o.indexOf('40') >= 0 || o.indexOf('50') >= 0) { return '🧔'; }
      return '👴';
    }
    if (k === 'color' || k === 'color2' || k === 'hair_color' || k === 'eye_color') {
      if (o.indexOf('黑') >= 0) { return '⚫'; }
      if (o.indexOf('白') >= 0 || o.indexOf('银') >= 0 || o.indexOf('透明') >= 0) { return '⚪'; }
      if (o.indexOf('灰') >= 0) { return '🔘'; }
      if (o.indexOf('红') >= 0 || o.indexOf('酒红') >= 0) { return '🔴'; }
      if (o.indexOf('蓝') >= 0) { return '🔵'; }
      if (o.indexOf('黄') >= 0 || o.indexOf('金') >= 0) { return '🟡'; }
      if (o.indexOf('绿') >= 0) { return '🟢'; }
      if (o.indexOf('棕') >= 0 || o.indexOf('褐') >= 0) { return '🟤'; }
      if (o.indexOf('橙') >= 0) { return '🟠'; }
      if (o.indexOf('紫') >= 0) { return '🟣'; }
      if (o.indexOf('粉') >= 0) { return '🌸'; }
      return '🎨';
    }
    if (k === 'skin_tone') { return o.indexOf('黝黑') >= 0 || o.indexOf('偏黑') >= 0 ? '🧑🏿' : (o.indexOf('白') >= 0 ? '🧑🏻' : '🧑'); }
    if (k === 'face_shape') {
      if (o.indexOf('圆') >= 0) { return '⭕'; }
      if (o.indexOf('方') >= 0 || o.indexOf('国') >= 0) { return '⬛'; }
      if (o.indexOf('长') >= 0) { return '▯'; }
      if (o.indexOf('瓜子') >= 0 || o.indexOf('心') >= 0) { return '🌰'; }
      if (o.indexOf('菱') >= 0) { return '◆'; }
      return '🥚';
    }
    if (k === 'hair_style') {
      if (o.indexOf('光头') >= 0) { return '🥚'; }
      if (o.indexOf('寸头') >= 0 || o.indexOf('平头') >= 0) { return '💇'; }
      if (o.indexOf('长') >= 0 || o.indexOf('中分') >= 0) { return '💇‍♀️'; }
      if (o.indexOf('马尾') >= 0) { return '🎀'; }
      if (o.indexOf('丸子') >= 0 || o.indexOf('盘发') >= 0) { return '🍡'; }
      if (o.indexOf('刘海') >= 0 || o.indexOf('齐耳') >= 0) { return '👧'; }
      if (o.indexOf('偏分') >= 0) { return '↗️'; }
      if (o.indexOf('背头') >= 0) { return '↖️'; }
      if (o.indexOf('卷') >= 0) { return '🌀'; }
      if (o.indexOf('爆炸') >= 0) { return '💥'; }
      if (o.indexOf('地中') >= 0) { return '🌾'; }
      return '✂️';
    }
    if (k === 'eyebrows') { return o.indexOf('浓') >= 0 ? '〰️' : (o.indexOf('剑') >= 0 ? '⚔️' : '➰'); }
    if (k === 'eyes') { return o.indexOf('大') >= 0 ? '👁️' : (o.indexOf('小') >= 0 ? '👀' : '👁'); }
    if (k === 'nose') { return '👃'; }
    if (k === 'mouth') { return o.indexOf('上扬') >= 0 || o.indexOf('笑') >= 0 ? '🙂' : (o.indexOf('下垂') >= 0 ? '🙁' : '👄'); }
    if (k === 'beard' || k === 'mustache') { return o.indexOf('无') >= 0 ? '🚫' : '🧔'; }
    if (k === 'glasses') { return o.indexOf('墨镜') >= 0 ? '🕶️' : (o.indexOf('无') >= 0 ? '🚫' : '👓'); }
    if (k === 'hat') { return o.indexOf('礼帽') >= 0 ? '🎩' : (o.indexOf('安全') >= 0 || o.indexOf('头盔') >= 0 ? '⛑️' : (o.indexOf('无') >= 0 ? '🚫' : '🧢')); }
    if (k === 'mask') { return o.indexOf('无') >= 0 ? '🚫' : '😷'; }
    if (k === 'expression') {
      if (o.indexOf('笑') >= 0 || o.indexOf('自然') >= 0) { return '🙂'; }
      if (o.indexOf('愤怒') >= 0 || o.indexOf('凶狠') >= 0) { return '😡'; }
      if (o.indexOf('慌张') >= 0 || o.indexOf('紧张') >= 0) { return '😰'; }
      if (o.indexOf('惊恐') >= 0) { return '😱'; }
      if (o.indexOf('痛苦') >= 0) { return '😣'; }
      if (o.indexOf('悲伤') >= 0) { return '😢'; }
      if (o.indexOf('得意') >= 0) { return '😏'; }
      if (o.indexOf('阴沉') >= 0 || o.indexOf('冷漠') >= 0) { return '😒'; }
      if (o.indexOf('疲惫') >= 0) { return '😪'; }
      if (o.indexOf('警惕') >= 0) { return '👀'; }
      return '😐';
    }
    if (k === 'clothing_style') {
      if (o.indexOf('西装') >= 0) { return '🤵'; }
      if (o.indexOf('夹克') >= 0 || o.indexOf('外套') >= 0 || o.indexOf('风衣') >= 0 || o.indexOf('大衣') >= 0 || o.indexOf('冲锋') >= 0 || o.indexOf('羽绒') >= 0) { return '🧥'; }
      if (o.indexOf('裙') >= 0) { return '👗'; }
      if (o.indexOf('制服') >= 0 || o.indexOf('工装') >= 0) { return '🦺'; }
      if (o.indexOf('背心') >= 0 || o.indexOf('马甲') >= 0) { return '🎽'; }
      if (o.indexOf('衬衫') >= 0) { return '👔'; }
      return '👕';
    }
    if (k === 'clothing_pattern') { return o.indexOf('条纹') >= 0 ? '📏' : (o.indexOf('格') >= 0 ? '▦' : (o.indexOf('点') >= 0 ? '🔴' : '🎨')); }
    if (k === 'shoes_type') { return o.indexOf('靴') >= 0 ? '🥾' : (o.indexOf('高跟') >= 0 ? '👠' : '👟'); }
    if (k === 'bag_style') { return o.indexOf('双肩') >= 0 ? '🎒' : (o.indexOf('拉杆') >= 0 || o.indexOf('箱') >= 0 ? '🧳' : '👜'); }
    if (k === 'vehicle_type') {
      if (o.indexOf('SUV') >= 0 || o.indexOf('越野') >= 0) { return '🚙'; }
      if (o.indexOf('货车') >= 0 || o.indexOf('卡车') >= 0 || o.indexOf('厢') >= 0) { return '🚚'; }
      if (o.indexOf('客车') >= 0 || o.indexOf('公交') >= 0 || o.indexOf('大巴') >= 0) { return '🚌'; }
      if (o.indexOf('出租') >= 0) { return '🚕'; }
      if (o.indexOf('警') >= 0) { return '🚓'; }
      if (o.indexOf('摩托') >= 0) { return '🏍️'; }
      if (o.indexOf('电动') >= 0) { return '🛵'; }
      if (o.indexOf('自行车') >= 0) { return '🚲'; }
      if (o.indexOf('三轮') >= 0) { return '🛺'; }
      if (o.indexOf('船') >= 0) { return '⛵'; }
      if (o.indexOf('面包') >= 0 || o.indexOf('MPV') >= 0 || o.indexOf('商务') >= 0) { return '🚐'; }
      return '🚗';
    }
    if (k === 'category') {
      if (o.indexOf('手机') >= 0 || o.indexOf('平板') >= 0) { return '📱'; }
      if (o.indexOf('包') >= 0) { return '🎒'; }
      if (o.indexOf('箱') >= 0) { return '🧳'; }
      if (o.indexOf('刀') >= 0) { return '🔪'; }
      if (o.indexOf('鞋') >= 0) { return '👟'; }
      if (o.indexOf('手表') >= 0) { return '⌚'; }
      if (o.indexOf('电脑') >= 0) { return '💻'; }
      if (o.indexOf('钥匙') >= 0) { return '🔑'; }
      if (o.indexOf('伞') >= 0) { return '☂️'; }
      if (o.indexOf('口罩') >= 0) { return '😷'; }
      if (o.indexOf('手套') >= 0) { return '🧤'; }
      if (o.indexOf('帽') >= 0) { return '🧢'; }
      if (o.indexOf('杯') >= 0 || o.indexOf('瓶') >= 0) { return '🍶'; }
      if (o.indexOf('工具') >= 0 || o.indexOf('扳') >= 0 || o.indexOf('锤') >= 0) { return '🔧'; }
      if (o.indexOf('现金') >= 0) { return '💵'; }
      if (o.indexOf('证件') >= 0 || o.indexOf('卡') >= 0) { return '🪪'; }
      if (o.indexOf('首饰') >= 0) { return '💍'; }
      return '📦';
    }
    if (k === 'material') { return o.indexOf('金属') >= 0 ? '⛓️' : (o.indexOf('玻璃') >= 0 ? '🪟' : (o.indexOf('木头') >= 0 || o.indexOf('木质') >= 0 ? '🪵' : (o.indexOf('纸') >= 0 ? '📄' : '🧵'))); }
    if (k === 'env_type') {
      if (o.indexOf('街') >= 0 || o.indexOf('巷') >= 0) { return '🏙️'; }
      if (o.indexOf('室内') >= 0 || o.indexOf('房间') >= 0) { return '🏠'; }
      if (o.indexOf('商铺') >= 0 || o.indexOf('便利') >= 0 || o.indexOf('超市') >= 0 || o.indexOf('药') >= 0 || o.indexOf('餐') >= 0 || o.indexOf('饭') >= 0) { return '🏪'; }
      if (o.indexOf('办公室') >= 0) { return '🏢'; }
      if (o.indexOf('工地') >= 0) { return '🏗️'; }
      if (o.indexOf('公园') >= 0 || o.indexOf('绿化') >= 0) { return '🌳'; }
      if (o.indexOf('乡村') >= 0 || o.indexOf('村') >= 0) { return '🏡'; }
      if (o.indexOf('公路') >= 0) { return '🛣️'; }
      if (o.indexOf('停车') >= 0) { return '🅿️'; }
      if (o.indexOf('车站') >= 0) { return '🚉'; }
      if (o.indexOf('码头') >= 0) { return '⚓'; }
      if (o.indexOf('野外') >= 0 || o.indexOf('山') >= 0 || o.indexOf('林') >= 0) { return '🏔️'; }
      if (o.indexOf('娱乐') >= 0 || o.indexOf('酒吧') >= 0 || o.indexOf('KTV') >= 0 || o.indexOf('网吧') >= 0) { return '🎵'; }
      return '📍';
    }
    if (k === 'time_of_day') {
      if (o.indexOf('清晨') >= 0) { return '🌅'; }
      if (o.indexOf('正午') >= 0) { return '🌞'; }
      if (o.indexOf('傍晚') >= 0) { return '🌇'; }
      if (o.indexOf('深夜') >= 0) { return '🌌'; }
      if (o.indexOf('夜') >= 0) { return '🌙'; }
      return '☀️';
    }
    if (k === 'weather') {
      if (o.indexOf('雨') >= 0) { return '🌧️'; }
      if (o.indexOf('雪') >= 0) { return '❄️'; }
      if (o.indexOf('雾') >= 0) { return '🌫️'; }
      if (o.indexOf('风') >= 0) { return '🌬️'; }
      if (o.indexOf('阴') >= 0) { return '☁️'; }
      if (o.indexOf('多云') >= 0) { return '⛅'; }
      return '☀️';
    }
    if (k === 'lighting') {
      if (o.indexOf('路灯') >= 0) { return '🏮'; }
      if (o.indexOf('霓虹') >= 0) { return '🌈'; }
      if (o.indexOf('火') >= 0) { return '🔥'; }
      if (o.indexOf('昏暗') >= 0) { return '🌑'; }
      if (o.indexOf('强光') >= 0) { return '🔆'; }
      return '💡';
    }
    if (k === 'ground') { return o.indexOf('草') >= 0 ? '🌿' : (o.indexOf('木') >= 0 ? '🪵' : (o.indexOf('泥') >= 0 ? '🟤' : (o.indexOf('地毯') >= 0 ? '🟥' : (o.indexOf('台阶') >= 0 ? '🪜' : '🛣️')))); }
    if (k === 'atmosphere') { return o.indexOf('紧张') >= 0 || o.indexOf('混乱') >= 0 ? '⚡' : (o.indexOf('拥挤') >= 0 ? '👥' : '🌫️'); }
    return '●';
  }

  private targetTypeLabel(t: string): string {
    if (t === 'suspect') { return '嫌疑人'; }
    if (t === 'vehicle') { return '车辆'; }
    if (t === 'evidence') { return '物证'; }
    if (t === 'scene') { return '现场还原'; }
    return '画像';
  }

  private push3D(): void {
    if (!this.webReady) {
      return;
    }
    try {
      const sceneObj: Record<string, Object> = this.target === 'scene' && this.sceneFeaturesJson.length > 0 ? this.tryParseObj(this.sceneFeaturesJson) : {};
      const fObj: Record<string, Object> = this.target === 'scene' ? sceneObj : this.copyFeatures();
      const tune: PtTune = { x: 0, y: 0, scale: 1, rotY: 0, rotX: 0, faceW: 1, faceH: 1 };
      const opts: Pt3DOpts = { type: this.target, scene: sceneObj, tune: tune };
      const payload: Pt3DPayload = { features: fObj, opts: opts };
      const arg: string = JSON.stringify(JSON.stringify(payload));
      this.webCtl.runJavaScript(`window.__apply(${arg})`, (err: BusinessError, res: string): void => {
        if (err) {
          return;
        }
      });
    } catch (e) {
    }
  }

  private async loadSaved(): Promise<void> {
    const q: string = `/portrait/list?limit=16&with_png=1` + (this.caseId.length > 0 ? `&case_id=${encodeURIComponent(this.caseId)}` : '');
    const res: Record<string, Object> | null = await this.getJson(q);
    if (res === null) {
      this.galleryMsg = '暂无法读取已保存画像（需连接犀照后端）';
      return;
    }
    const arrObj: Object | undefined = res['portraits'];
    const out: PortraitItem[] = [];
    if (arrObj !== undefined && arrObj !== null && Array.isArray(arrObj)) {
      const arr: Object[] = arrObj as Object[];
      for (let i = 0; i < arr.length && out.length < 16; i++) {
        const it: Object = arr[i];
        if (it === null || typeof it !== 'object') {
          continue;
        }
        const r: Record<string, Object> = it as Record<string, Object>;
        let fj: string = '{}';
        try {
          const fv: Object | undefined = r['features'];
          if (fv !== undefined && fv !== null) {
            fj = typeof fv === 'string' ? fv as string : JSON.stringify(fv);
          }
        } catch (e) {
          fj = '{}';
        }
        out.push({
          id: this.strOfAny(r, 'id'),
          targetType: this.strOfAny(r, 'target_type'),
          name: this.strOfAny(r, 'name'),
          note: this.strOfAny(r, 'note'),
          featuresJson: fj,
          pngB64: this.strOfAny(r, 'png_b64'),
          aiGenerated: r['ai_generated'] === 1 || r['ai_generated'] === true,
          evidenceId: this.strOfAny(r, 'evidence_id')
        });
      }
    }
    this.saved = out;
    this.galleryMsg = out.length === 0 ? (this.caseId.length > 0 ? '本案暂无已保存画像' : '暂无已保存画像') : '';
  }

  private applySaved(idx: number): void {
    if (idx < 0 || idx >= this.saved.length) {
      return;
    }
    const it: PortraitItem = this.saved[idx];
    const tt: string = it.targetType.length > 0 ? it.targetType : 'suspect';
    this.target = TARGETS.indexOf(tt) >= 0 ? tt : 'suspect';
    this.features = {};
    this.sceneFeaturesJson = '';
    const fo: Record<string, Object> = this.tryParseObj(it.featuresJson);
    if (this.target === 'scene') {
      this.sceneFeaturesJson = it.featuresJson;
    } else {
      const next: Record<string, string> = {};
      const ks: string[] = Object.keys(fo);
      for (let i = 0; i < ks.length; i++) {
        const v: Object = fo[ks[i]];
        if (typeof v === 'string') {
          next[ks[i]] = v as string;
        } else if (typeof v === 'number' || typeof v === 'boolean') {
          next[ks[i]] = `${v}`;
        }
      }
      this.features = next;
    }
    if (it.name.length > 0) {
      this.name = it.name;
    }
    this.note = it.note;
    this.imageB64 = it.pngB64;
    this.imageInfo = '已加载已保存画像（' + this.targetTypeLabel(this.target) + '）';
    this.status = '已载入画像，可继续与目击证人核对调整';
    this.savedInfo = '';
    this.errorMsg = '';
    this.push3D();
  }

  aboutToAppear(): void {
    this.loadSaved();
  }

  private fields(): FieldDef[] {
    const arr: FieldDef[] | undefined = FORMS[this.target];
    return arr !== undefined ? arr : FORMS['suspect'];
  }

  private featureVal(k: string): string {
    const v: string | undefined = this.features[k];
    return v !== undefined ? v : '';
  }

  private setFeature(k: string, v: string): void {
    const next: Record<string, string> = {};
    const ks: string[] = Object.keys(this.features);
    for (let i = 0; i < ks.length; i++) {
      if (ks[i] !== k) {
        next[ks[i]] = this.features[ks[i]];
      }
    }
    if (v.length > 0) {
      next[k] = v;
    }
    this.features = next;
    this.push3D();
  }

  private buildOptions(list: string[]): SelectOption[] {
    const out: SelectOption[] = [{ value: '（未选）' }];
    for (let i = 0; i < list.length; i++) {
      out.push({ value: list[i] });
    }
    return out;
  }

  private selIndex(k: string, list: string[]): number {
    const cur: string = this.featureVal(k);
    if (cur.length === 0) {
      return 0;
    }
    for (let i = 0; i < list.length; i++) {
      if (list[i] === cur) {
        return i + 1;
      }
    }
    return 0;
  }

  private switchTarget(t: string): void {
    if (this.busy || this.target === t) {
      return;
    }
    this.target = t;
    this.features = {};
    this.sceneFeaturesJson = '';
    this.imageB64 = '';
    this.imageInfo = '';
    this.savedInfo = '';
    this.status = '';
    this.errorMsg = '';
    this.push3D();
  }

  private async parseDesc(): Promise<void> {
    if (this.busy) {
      return;
    }
    const text: string = this.desc.trim();
    if (text.length === 0) {
      this.errorMsg = '请先输入群众/目击者口述描述';
      return;
    }
    this.busy = true;
    this.errorMsg = '';
    this.savedInfo = '';
    this.status = this.target === 'scene' ? '正在解析现场结构（环境 + 人物/车辆/物证）…' : '正在解析口述特征…';
    const payload: Record<string, Object> = {
      'text': text, 'target_type': this.target, 'case_id': this.caseId
    };
    const res: Record<string, Object> | null = await this.postJson('/portrait/ai_features', payload);
    this.busy = false;
    if (res === null) {
      this.status = '';
      return;
    }
    if (res['ok'] !== true) {
      this.status = '';
      this.errorMsg = this.strOf(res, 'error').length > 0 ? this.strOf(res, 'error') : '解析失败（请检查桌面端大模型配置）';
      return;
    }
    const fo: Object | undefined = res['features'];
    if (this.target === 'scene') {
      if (fo !== undefined && fo !== null && typeof fo === 'object') {
        try {
          this.sceneFeaturesJson = JSON.stringify(fo as Object);
          const fr: Record<string, Object> = fo as Record<string, Object>;
          const tv: Object | undefined = fr['title'];
          if (typeof tv === 'string' && (tv as string).length > 0 && this.name.trim().length === 0) {
            this.name = tv as string;
          }
        } catch (e) {
          this.sceneFeaturesJson = '';
        }
      }
      this.status = '已解析现场结构（环境 + 实体），可直接生成现场还原图；AI 结果仅供参考';
      this.push3D();
      return;
    }
    const next: Record<string, string> = {};
    if (fo !== undefined && fo !== null && typeof fo === 'object') {
      const fr: Record<string, Object> = fo as Record<string, Object>;
      const ks: string[] = Object.keys(fr);
      for (let i = 0; i < ks.length; i++) {
        const v: Object = fr[ks[i]];
        if (typeof v === 'string') {
          next[ks[i]] = v as string;
        } else if (typeof v === 'number' || typeof v === 'boolean') {
          next[ks[i]] = `${v}`;
        }
      }
    }
    this.features = next;
    this.push3D();
    this.status = '已从口述解析并填入下方特征（AI 仅供参考，可手动调整）；可继续生成照片级写实画像';
  }

  private async generateImage(): Promise<void> {
    if (this.busy) {
      return;
    }
    if (this.target === 'scene') {
      await this.generateScene();
      return;
    }
    const fcount: number = Object.keys(this.features).length;
    if (this.desc.trim().length === 0 && fcount === 0) {
      this.errorMsg = '请先输入口述描述或选择至少一项特征';
      return;
    }
    this.busy = true;
    this.errorMsg = '';
    this.savedInfo = '';
    this.imageB64 = '';
    this.imageInfo = '';
    this.status = '正在编译提示词并生成照片级写实画像（约 5–15 秒）…';
    const payload: Record<string, Object> = {
      'case_id': this.caseId, 'target_type': this.target, 'name': this.name.trim(),
      'description': this.desc.trim(), 'features': this.copyFeatures()
    };
    const res: Record<string, Object> | null = await this.postJson('/portrait/ai_image', payload);
    this.busy = false;
    if (res === null) {
      this.status = '';
      return;
    }
    if (res['ok'] === true) {
      const b64: string = this.strOf(res, 'image_b64');
      if (b64.length === 0) {
        const u: string = this.strOf(res, 'image_url');
        this.status = '';
        this.errorMsg = u.length > 0 ? `返回图片 URL（本端仅支持 base64 显示）：${u}` : '生成成功但未返回图片';
        return;
      }
      this.imageB64 = b64;
      const backend: string = this.strOf(res, 'backend');
      const model: string = this.strOf(res, 'model');
      const note: string = this.strOf(res, 'note');
      const mode: string = backend === 'local-diffusion' ? '本地离线写实引擎（照片级）' : 'AI 图像生成服务';
      this.imageInfo = `${mode} · ${model}${note.length > 0 ? ' · ' + note : ''}`;
      this.status = '照片级写实画像已生成；可保存入库' + (this.asEvidence ? '并存入证据链' : '');
    } else {
      this.status = '';
      this.errorMsg = this.strOf(res, 'error').length > 0 ? this.strOf(res, 'error') : (this.strOf(res, 'message').length > 0 ? this.strOf(res, 'message') : '生成失败');
    }
  }

  private async generateScene(): Promise<void> {
    if (this.desc.trim().length === 0) {
      this.errorMsg = '请先输入案发瞬间的现场描述（环境/人物/车辆/动作/位置）';
      return;
    }
    this.busy = true;
    this.errorMsg = '';
    this.savedInfo = '';
    this.imageB64 = '';
    this.imageInfo = '';
    this.status = '正在编译现场提示词并生成照片级还原图（约 8–20 秒）…';
    const payload: Record<string, Object> = {
      'case_id': this.caseId,
      'title': this.name.trim().length > 0 ? this.name.trim() : '现场瞬间还原',
      'description': this.desc.trim(),
      'polish': true
    };
    if (this.sceneFeaturesJson.length > 0) {
      payload['features'] = this.tryParseObj(this.sceneFeaturesJson);
    }
    const res: Record<string, Object> | null = await this.postJson('/portrait/scene_recon', payload);
    this.busy = false;
    if (res === null) {
      this.status = '';
      return;
    }
    if (res['ok'] === true) {
      const b64: string = this.strOf(res, 'image_b64');
      if (b64.length === 0) {
        this.status = '';
        this.errorMsg = '生成成功但未返回图片（请检查图像服务返回格式）';
        return;
      }
      this.imageB64 = b64;
      const backend: string = this.strOf(res, 'backend');
      const model: string = this.strOf(res, 'model');
      const note: string = this.strOf(res, 'note');
      const mode: string = backend === 'local-diffusion' ? '本地离线写实引擎（照片级）' : '云端图像生成服务';
      this.imageInfo = `${mode} · ${model}${note.length > 0 ? ' · ' + note : ''}`;
      this.status = '现场还原图已生成；可保存入库' + (this.asEvidence ? '并存入证据链' : '');
    } else {
      this.status = '';
      this.errorMsg = this.strOf(res, 'error').length > 0 ? this.strOf(res, 'error') : '现场还原图生成失败';
    }
  }

  private async saveImage(): Promise<void> {
    if (this.busy || this.imageB64.length === 0) {
      return;
    }
    if (this.caseId.length === 0) {
      this.errorMsg = '未选择案件，无法保存入库（请先返回选择案件）';
      return;
    }
    this.busy = true;
    this.errorMsg = '';
    this.status = '正在保存入库…';
    const payload: Record<string, Object> = {
      'case_id': this.caseId,
      'target_type': this.target,
      'name': this.name.trim(),
      'features': this.target === 'scene' && this.sceneFeaturesJson.length > 0 ? this.tryParseObj(this.sceneFeaturesJson) : this.copyFeatures(),
      'note': this.note.trim(),
      'png_b64': this.imageB64,
      'source': 'wenjian',
      'ai_generated': true,
      'as_evidence': this.asEvidence,
      'by': '闻简'
    };
    const res: Record<string, Object> | null = await this.postJson('/portrait/save', payload);
    this.busy = false;
    if (res === null) {
      this.status = '';
      return;
    }
    if (res['ok'] === true) {
      const ev: string = this.strOf(res, 'evidence_id');
      const code: string = this.strOf(res, 'evidence_code');
      const sha: string = this.strOf(res, 'sha256');
      const id: string = this.strOf(res, 'id');
      const evTxt: string = ev.length > 0 ? `；已存入案件证据 ${code.length > 0 ? code : ev}` : '';
      this.savedInfo = `已保存入库（id ${id}，SHA-256 ${sha.slice(0, 12)}…）${evTxt}`;
      this.status = '已保存';
      this.loadSaved();
    } else {
      this.status = '';
      this.errorMsg = this.strOf(res, 'message').length > 0 ? this.strOf(res, 'message') : (this.strOf(res, 'error').length > 0 ? this.strOf(res, 'error') : '保存失败');
    }
  }

  @Builder
  private targetBar() {
    Row({ space: 6 }) {
      ForEach(TARGETS, (t: string, i: number) => {
        Text(this.shortName(t))
          .fontSize(12)
          .fontWeight(this.target === t ? FontWeight.Bold : FontWeight.Regular)
          .fontColor(this.target === t ? '#FFFFFF' : Theme.TEXT_PRIMARY)
          .textAlign(TextAlign.Center)
          .padding({ top: 8, bottom: 8, left: 4, right: 4 })
          .layoutWeight(1)
          .backgroundColor(this.target === t ? Theme.QUANTUM_BLUE : Theme.GLASS_STRONG)
          .borderRadius(10)
          .onClick((): void => { this.switchTarget(t); })
      }, (t: string, i: number) => `${i}_${t}`)
    }.width('100%')
  }

  private shortName(t: string): string {
    if (t === 'suspect') { return '嫌疑人'; }
    if (t === 'evidence') { return '物证'; }
    if (t === 'vehicle') { return '车辆'; }
    return '现场还原';
  }

  private targetLabel(): string {
    if (this.target === 'suspect') { return '嫌疑人画像'; }
    if (this.target === 'evidence') { return '物证/物体画像'; }
    if (this.target === 'vehicle') { return '车辆/交通工具画像'; }
    return '现场瞬间还原图';
  }

  private descPlaceholder(): string {
    if (this.target === 'scene') {
      return '群众/目击者描述的案发瞬间：地点、时间、天气；嫌疑人/被害人/车辆/物证的动作、穿着、位置、环境…（如：晚上八点便利店门口下着小雨，一个三十多岁穿深蓝色夹克的男子持刀站在左侧，被害人倒在右侧，旁边停着一辆白色SUV）';
    }
    if (this.target === 'vehicle') {
      return '如：白色SUV，车顶有行李架，后窗贴深色膜，车牌看不清，右前门有划痕…';
    }
    if (this.target === 'evidence') {
      return '如：黑色双肩包，帆布材质，正面有红色logo，拉链损坏…';
    }
    return '如：男，三十多岁，圆脸，短发偏分，浓眉，黑框眼镜，胡茬，左脸有疤，穿深蓝色夹克…';
  }

  @Builder
  private featureList() {
    Column({ space: 6 }) {
      ForEach(this.fields(), (f: FieldDef, idx: number) => {
        Column({ space: 3 }) {
          Row({ space: 6 }) {
            Text(f.label)
              .fontSize(12)
              .fontColor(Theme.TEXT_SECONDARY)
              .width(74)
              .textAlign(TextAlign.End)
            if (f.options.length > 0) {
              Scroll() {
                Row({ space: 6 }) {
                  ForEach(f.options, (opt: string, oi: number) => {
                    Column({ space: 2 }) {
                      Text(this.iconOf(f.k, opt)).fontSize(20).lineHeight(24)
                      Text(opt)
                        .fontSize(10)
                        .lineHeight(12)
                        .fontColor(this.featureVal(f.k) === opt ? '#FFFFFF' : Theme.TEXT_PRIMARY)
                        .textAlign(TextAlign.Center)
                        .maxLines(2)
                        .textOverflow({ overflow: TextOverflow.Ellipsis })
                    }
                    .width(66)
                    .height(62)
                    .justifyContent(FlexAlign.Center)
                    .padding({ left: 2, right: 2, top: 2, bottom: 2 })
                    .backgroundColor(this.featureVal(f.k) === opt ? Theme.QUANTUM_BLUE : Theme.GLASS_STRONG)
                    .borderRadius(10)
                    .border({
                      width: this.featureVal(f.k) === opt ? 2 : 1,
                      color: this.featureVal(f.k) === opt ? '#9CC0FF' : Theme.GLASS_BORDER
                    })
                    .onClick((): void => {
                      this.setFeature(f.k, this.featureVal(f.k) === opt ? '' : opt);
                    })
                  }, (opt: string, oi: number) => `${this.target}_${f.k}_${oi}_${opt}`)
                }
                .padding({ left: 2, right: 2 })
              }
              .scrollable(ScrollDirection.Horizontal)
              .scrollBar(BarState.Off)
              .edgeEffect(EdgeEffect.None)
              .layoutWeight(1)
            } else {
              TextInput({ text: this.featureVal(f.k), placeholder: '可手动填写或由 AI 解析填入' })
                .fontSize(13)
                .height(38)
                .backgroundColor(Theme.GLASS_STRONG)
                .borderRadius(8)
                .layoutWeight(1)
                .onChange((v: string): void => { this.setFeature(f.k, v); })
            }
          }.width('100%').alignItems(VerticalAlign.Center)
        }.width('100%')
      }, (f: FieldDef, idx: number) => `${this.target}_${idx}_${f.k}`)
    }.width('100%')
  }

  @Builder
  private threeDCard() {
    Column({ space: 6 }) {
      Row({ space: 8 }) {
        Text('真实 3D 人像预览（供目击证人辨认）').fontSize(12).fontWeight(FontWeight.Medium).fontColor(Theme.TEXT_PRIMARY).layoutWeight(1)
        Text(this.target === 'scene' ? '现场 3D 示意' : '拖动旋转').fontSize(10).fontColor(Theme.TEXT_SECONDARY)
      }.width('100%')
      Web({ src: $rawfile('portrait3d/index.html'), controller: this.webCtl })
        .width('100%')
        .height(300)
        .backgroundColor('#262b35')
        .borderRadius(12)
        .onPageEnd((event: OnPageEndEvent): void => {
          this.webReady = true;
          this.push3D();
        })
      Text('与目击证人沟通时边问边点下方图示卡片，3D 预览实时变化；生成照片级写实图后可让目击者查看确认，再保存入证。')
        .fontSize(10).fontColor(Theme.TEXT_SECONDARY).width('100%')
    }.width('100%').padding(10).backgroundColor(Theme.GLASS_CARD).borderRadius(14)
      .border({ width: 1, color: Theme.GLASS_BORDER })
  }

  @Builder
  private savedGallery() {
    Column({ space: 8 }) {
      Row({ space: 8 }) {
        Text('本案已保存画像（点击大图给目击证人辨认 / 载入继续调整）').fontSize(12).fontWeight(FontWeight.Medium).fontColor(Theme.TEXT_PRIMARY).layoutWeight(1)
        Button('刷新')
          .fontSize(11).height(28).padding({ left: 10, right: 10 })
          .backgroundColor(Theme.GLASS_STRONG).fontColor(Theme.QUANTUM_BLUE)
          .onClick((): void => { this.loadSaved(); })
      }.width('100%').alignItems(VerticalAlign.Center)
      if (this.saved.length === 0) {
        Text(this.galleryMsg.length > 0 ? this.galleryMsg : '暂无已保存画像').fontSize(11).fontColor(Theme.TEXT_SECONDARY).width('100%')
      } else {
        Scroll() {
          Row({ space: 8 }) {
            ForEach(this.saved, (it: PortraitItem, idx: number) => {
              Column({ space: 3 }) {
                if (it.pngB64.length > 0) {
                  Image('data:image/png;base64,' + it.pngB64)
                    .width(92).height(92).objectFit(ImageFit.Cover).backgroundColor('#FFFFFF').borderRadius(8)
                    .onClick((): void => {
                      this.previewB64 = it.pngB64;
                      this.previewName = (it.name.length > 0 ? it.name : '未命名画像') + ' · ' + this.targetTypeLabel(it.targetType);
                      this.previewIndex = idx;
                    })
                }
                Text((it.name.length > 0 ? it.name : '未命名') + ' · ' + this.targetTypeLabel(it.targetType))
                  .fontSize(10).fontColor(Theme.TEXT_SECONDARY).width(92).maxLines(1).textOverflow({ overflow: TextOverflow.Ellipsis })
                Button('载入编辑')
                  .fontSize(10).height(24).width(92)
                  .backgroundColor(Theme.GLASS_STRONG).fontColor(Theme.QUANTUM_BLUE)
                  .onClick((): void => { this.previewB64 = ''; this.previewIndex = -1; this.applySaved(idx); })
              }.alignItems(HorizontalAlign.Center)
            }, (it: PortraitItem, idx: number) => `${idx}_${it.id}_${it.name}`)
          }.padding({ top: 2, bottom: 2 })
        }
        .scrollable(ScrollDirection.Horizontal).scrollBar(BarState.Off).edgeEffect(EdgeEffect.None)
      }
    }.width('100%').padding(12).backgroundColor(Theme.GLASS_CARD).borderRadius(14)
      .border({ width: 1, color: Theme.GLASS_BORDER })
  }

  build() {
    Column() {
      // 顶栏
      Row({ space: 10 }) {
        Text('‹ 返回')
          .fontSize(13)
          .fontColor(Theme.QUANTUM_BLUE)
          .padding({ top: 6, bottom: 6, left: 8, right: 8 })
          .backgroundColor(Theme.GLASS_STRONG)
          .borderRadius(10)
          .onClick((): void => { if (!this.busy) { this.onDone(); } })
        Column({ space: 2 }) {
          Text('模拟画像 · 真实 3D 与照片级写实').fontSize(16).fontWeight(FontWeight.Bold).fontColor(Theme.TEXT_PRIMARY)
          Text(this.caseLabel.length > 0 ? `案件：${this.caseLabel}` : `案号：${this.caseId.length > 0 ? this.caseId : '未选择'}`)
            .fontSize(11).fontColor(Theme.TEXT_SECONDARY).maxLines(1).textOverflow({ overflow: TextOverflow.Ellipsis })
        }.alignItems(HorizontalAlign.Start).layoutWeight(1)
      }.width('100%').padding({ left: 12, right: 12, top: 10, bottom: 8 })

      Scroll() {
        Column({ space: 12 }) {
          this.targetBar()

          this.threeDCard()

          // 描述卡
          Column({ space: 8 }) {
            Text(this.target === 'scene' ? '现场瞬间描述（口述）' : '群众/目击者口述描述').fontSize(13).fontWeight(FontWeight.Medium).fontColor(Theme.TEXT_PRIMARY).width('100%')
            TextArea({ text: this.desc, placeholder: this.descPlaceholder() })
              .fontSize(13)
              .height(112)
              .backgroundColor(Theme.GLASS_STRONG)
              .borderRadius(10)
              .onChange((v: string): void => { this.desc = v; })
            Row({ space: 8 }) {
              Button(this.target === 'scene' ? 'AI 解析现场结构' : 'AI 解析为特征')
                .fontSize(13)
                .height(38)
                .layoutWeight(1)
                .backgroundColor(Theme.GLASS_STRONG)
                .fontColor(Theme.QUANTUM_BLUE)
                .enabled(!this.busy)
                .onClick((): void => { this.parseDesc(); })
              Button(this.target === 'scene' ? '生成照片级还原图' : 'AI 生成照片级写实画像')
                .fontSize(13)
                .height(38)
                .layoutWeight(2)
                .backgroundColor(Theme.QUANTUM_BLUE)
                .fontColor('#FFFFFF')
                .enabled(!this.busy)
                .onClick((): void => { this.generateImage(); })
            }.width('100%')
          }.width('100%').padding(12).backgroundColor(Theme.GLASS_CARD).borderRadius(14)
            .border({ width: 1, color: Theme.GLASS_BORDER })

          // 名称与特征
          Column({ space: 8 }) {
            Row({ space: 8 }) {
              Text(this.target === 'scene' ? '标题' : '画像名称').fontSize(12).fontColor(Theme.TEXT_SECONDARY).width(78).textAlign(TextAlign.End)
              TextInput({ text: this.name, placeholder: this.target === 'scene' ? '如：便利店门口持刀事件瞬间' : '如：嫌疑人甲（目击者描述）/ 白色SUV / 黑色双肩包' })
                .fontSize(13).height(38).backgroundColor(Theme.GLASS_STRONG).borderRadius(8).layoutWeight(1)
                .onChange((v: string): void => { this.name = v; })
            }.width('100%')
            if (this.target !== 'scene') {
              Text(`图示特征库（${this.fields().length} 项细节 · 横向滑动点选卡片，3D 实时更新）`).fontSize(12).fontColor(Theme.TEXT_SECONDARY).width('100%')
              this.featureList()
            } else {
              Text('提示：可先点「AI 解析现场结构」自动抽取环境与多个人物/车辆/物证，再生成还原图；也可直接生成。').fontSize(11).fontColor(Theme.TEXT_SECONDARY).width('100%')
            }
          }.width('100%').padding(12).backgroundColor(Theme.GLASS_CARD).borderRadius(14)
            .border({ width: 1, color: Theme.GLASS_BORDER })

          // 状态/错误
          if (this.busy || this.status.length > 0) {
            Text(this.status.length > 0 ? this.status : '处理中…').fontSize(12).fontColor(Theme.QUANTUM_BLUE).width('100%').padding({ left: 4, right: 4 })
          }
          if (this.errorMsg.length > 0) {
            Text(this.errorMsg).fontSize(12).fontColor(Theme.ERROR).width('100%')
              .padding(10).backgroundColor('rgba(239,68,68,0.08)').borderRadius(10)
          }

          // 已保存画像画廊（目击证人辨认 / 载入继续编辑）
          this.savedGallery()
          if (this.previewB64.length > 0) {
            Column({ space: 6 }) {
              Row({ space: 8 }) {
                Text('目击证人查看：' + this.previewName).fontSize(12).fontWeight(FontWeight.Medium).fontColor(Theme.TEXT_PRIMARY).layoutWeight(1).maxLines(1).textOverflow({ overflow: TextOverflow.Ellipsis })
                Button('关闭').fontSize(11).height(26).backgroundColor(Theme.GLASS_STRONG).fontColor(Theme.TEXT_PRIMARY).onClick((): void => { this.previewB64 = ''; this.previewIndex = -1; })
                Button('载入编辑').fontSize(11).height(26).backgroundColor(Theme.QUANTUM_BLUE).fontColor('#FFFFFF').onClick((): void => { if (this.previewIndex >= 0) { const i: number = this.previewIndex; this.previewB64 = ''; this.previewIndex = -1; this.applySaved(i); } })
              }.width('100%').alignItems(VerticalAlign.Center)
              Image('data:image/png;base64,' + this.previewB64)
                .width('100%').height(360).objectFit(ImageFit.Contain).backgroundColor('#FFFFFF').borderRadius(12)
              Text('请让目击证人仔细辨认：像 / 不像 / 哪些特征需要修改（可点下方卡片调整后重新生成）').fontSize(11).fontColor(Theme.TEXT_SECONDARY).width('100%')
            }.width('100%').padding(12).backgroundColor(Theme.GLASS_CARD).borderRadius(14).border({ width: 1, color: Theme.GLASS_BORDER })
          }

          // 结果卡
          if (this.imageB64.length > 0) {
            Column({ space: 8 }) {
              Text(this.targetLabel() + '（AI 生成，仅作办案辅助参考，不构成鉴定意见，须经办案人员核实）')
                .fontSize(12).fontColor(Theme.TEXT_SECONDARY).width('100%')
              Image('data:image/png;base64,' + this.imageB64)
                .width('100%')
                .height(320)
                .objectFit(ImageFit.Contain)
                .backgroundColor('#FFFFFF')
                .borderRadius(12)
              if (this.imageInfo.length > 0) {
                Text(this.imageInfo).fontSize(11).fontColor(Theme.TEXT_SECONDARY).width('100%')
              }
              TextInput({ text: this.note, placeholder: '备注（可留空）：如目击者张某描述；可疑程度等' })
                .fontSize(13).height(38).backgroundColor(Theme.GLASS_STRONG).borderRadius(8).width('100%')
                .onChange((v: string): void => { this.note = v; })
              Row({ space: 8 }) {
                Text('同时存入案件证据（SHA-256 + 保管链 + 审计）').fontSize(12).fontColor(Theme.TEXT_PRIMARY).layoutWeight(1)
                Toggle({ type: ToggleType.Switch, isOn: this.asEvidence })
                  .selectedColor(Theme.QUANTUM_BLUE)
                  .onChange((on: boolean): void => { this.asEvidence = on; })
              }.width('100%').alignItems(VerticalAlign.Center)
              Button(this.target === 'scene' ? '采用并保存还原图' : '保存画像入库')
                .fontSize(14).fontWeight(FontWeight.Medium).height(42).width('100%')
                .backgroundColor(Theme.SUCCESS).fontColor('#FFFFFF')
                .enabled(!this.busy)
                .onClick((): void => { this.saveImage(); })
              if (this.savedInfo.length > 0) {
                Text(this.savedInfo).fontSize(12).fontColor(Theme.SUCCESS).width('100%')
              }
            }.width('100%').padding(12).backgroundColor(Theme.GLASS_CARD).borderRadius(14)
              .border({ width: 1, color: Theme.GLASS_BORDER })
          }
        }.width('100%').padding({ left: 12, right: 12, top: 4, bottom: 24 })
      }
      .layoutWeight(1)
      .scrollBar(BarState.Auto)
      .edgeEffect(EdgeEffect.Spring)
    }
    .width('100%').height('100%').backgroundColor(Theme.BG_DEEP)
  }
}

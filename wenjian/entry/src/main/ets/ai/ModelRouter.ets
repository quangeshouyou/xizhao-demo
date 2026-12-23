// 模型路由：按任务挑选最合适的模型（云端优先、无 Key 自动切本地 Qwen/BGE 与端侧 Kit）。
import { ApiConfig } from '../adapters/ApiConfig';

export type ModelTask = 'asr' | 'ocr' | 'summary' | 'qa' | 'intent' | 'vision' | 'tts' | 'embedding';

export interface RouteDecision {
  task: string;
  provider: string;
  model: string;
  onDevice: boolean;
  reason: string;
}

export class ModelRouter {
  static label(task: ModelTask): string {
    if (task === 'asr') { return '语音识别'; }
    if (task === 'ocr') { return '文字识别'; }
    if (task === 'summary') { return '纪要摘要'; }
    if (task === 'qa') { return '会议问答'; }
    if (task === 'intent') { return '意图识别'; }
    if (task === 'vision') { return '画面理解'; }
    if (task === 'tts') { return '全双工实时语音'; }
    return '语义检索';
  }

  static decide(task: ModelTask): RouteDecision {
    const c = ApiConfig.getInstance().get();
    const name: string = ModelRouter.label(task);
    if (task === 'ocr') {
      return { task: name, provider: 'Core Vision Kit', model: '端侧 OCR', onDevice: true, reason: '文字识别始终端侧完成，不上传图片' };
    }
    if (task === 'asr') {
      if (c.asrBackend === 'deepseek' && c.deepseekConfigured) {
        return { task: name, provider: 'DeepSeek ASR', model: '/v1/tools/asr', onDevice: false, reason: '分段整段转写，约 3 秒出句' };
      }
      if (c.asrBackend === 'core') {
        return { task: name, provider: 'Core Speech Kit', model: '端侧流式', onDevice: true, reason: '端侧实时识别，离线可用' };
      }
      return c.doubaoConfigured
        ? { task: name, provider: '豆包 ASR', model: 'bigmodel', onDevice: false, reason: '已配置豆包，识别更准' }
        : { task: name, provider: 'Core Speech Kit', model: '端侧识别', onDevice: true, reason: '未配置豆包，走端侧离线识别' };
    }
    if (task === 'tts') {
      /* 不再使用任何语音合成：语音输出统一为豆包 Seeduplex 3.0 全双工实时语音 */
      return { task: name, provider: '豆包 Seeduplex 3.0', model: 'duplex-realtime', onDevice: false, reason: '端到端全双工实时语音（不使用 TTS / 语音合成）' };
    }
    if (task === 'vision') {
      if (c.visionConfigured) {
        return { task: name, provider: '视觉理解 API', model: c.visionModel.length > 0 ? c.visionModel : 'vision', onDevice: false, reason: '已单独配置视觉接口' };
      }
      if (c.deepseekConfigured) {
        return { task: name, provider: 'DeepSeek Vision', model: 'deepseek-flash', onDevice: false, reason: 'DeepSeek Key 同时用于文本与视觉' };
      }
      return { task: name, provider: 'Core Vision Kit', model: '端侧 OCR', onDevice: true, reason: '无云端视觉，仅做端侧文字识别' };
    }
    if (task === 'embedding') {
      return c.localConfigured
        ? { task: name, provider: '本地 BGE-M3', model: c.localEmbedModel, onDevice: true, reason: '本地向量模型，用于语义检索' }
        : { task: name, provider: '本地关键词', model: 'bigram', onDevice: true, reason: '无本地向量模型，退化到关键词匹配' };
    }
    // summary / qa / intent
    if (c.deepseekConfigured) {
      const model: string = c.deepseekModel.length > 0 ? c.deepseekModel : 'deepseek-chat';
      return { task: name, provider: 'DeepSeek', model: model, onDevice: false, reason: '已配置云端 Key，复杂生成质量更高' };
    }
    if (c.localConfigured) {
      return { task: name, provider: '本地 Qwen', model: c.localChatModel, onDevice: true, reason: '无云端 Key，使用本机 Qwen3.5 推理' };
    }
    if (task === 'qa') {
      return { task: name, provider: '端侧检索', model: 'LocalAnswer', onDevice: true, reason: '无可用生成模型，用会议记录检索回答（带依据）' };
    }
    if (task === 'intent') {
      return { task: name, provider: '待配置生成模型', model: '未配置', onDevice: true, reason: '意图解析须由大模型语义理解完成，不提供固定词表降级；请配置 DeepSeek 或本机 Qwen' };
    }
    return { task: name, provider: '端侧抽取', model: 'LocalSummary', onDevice: true, reason: '无可用生成模型，用抽取式摘要' };
  }

  static table(): RouteDecision[] {
    const tasks: ModelTask[] = ['asr', 'ocr', 'summary', 'qa', 'intent', 'vision', 'tts', 'embedding'];
    const out: RouteDecision[] = [];
    for (const t of tasks) {
      out.push(ModelRouter.decide(t));
    }
    return out;
  }
}

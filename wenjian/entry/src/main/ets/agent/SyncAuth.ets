// 桌面犀照同步鉴权头统一构建：token 为空时不附带 X-Sync-Token。
import { AgentConfig } from './AgentTypes';

export function syncAuthHeaders(cfg: AgentConfig, json: boolean): Record<string, string> {
  const h: Record<string, string> = {};
  if (json) {
    h['Content-Type'] = 'application/json';
    h['Accept'] = 'application/json';
  } else {
    h['Accept'] = 'application/json';
  }
  const token: string = cfg.token.trim();
  if (token.length > 0) {
    h['X-Sync-Token'] = token;
  }
  return h;
}

export function syncTokenHeader(token: string): Record<string, string> {
  const h: Record<string, string> = {};
  const t: string = token.trim();
  if (t.length > 0) {
    h['X-Sync-Token'] = t;
  }
  return h;
}

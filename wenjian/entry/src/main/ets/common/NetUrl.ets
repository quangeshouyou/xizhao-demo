// 纯函数 URL origin / 端口解析（无任何 @kit 依赖，可被离线 Node 测试直接转译加载）。
// 支持：无端口、带路径/查询、IPv6（[::1]）；只替换/补端口，保留协议与原始路径前缀。

export interface UrlParts {
  /** 协议前缀，含 "://"（无协议时为空串） */
  prefix: string;
  /** 主机部分，IPv6 保留方括号 */
  host: string;
  /** 原端口（无端口时为空串） */
  port: string;
  /** 是否显式带端口 */
  hasPort: boolean;
  /** 原始路径/查询前缀，去掉尾部多余的 '/' */
  path: string;
}

function isAllDigits(s: string): boolean {
  if (s.length === 0) {
    return false;
  }
  for (let i: number = 0; i < s.length; i++) {
    const c: string = s.charAt(i);
    if (c < '0' || c > '9') {
      return false;
    }
  }
  return true;
}

export function parseHttpUrlParts(raw: string): UrlParts {
  const trimmed: string = raw.trim();
  if (trimmed.length === 0) {
    return { prefix: '', host: '', port: '', hasPort: false, path: '' };
  }
  const schemeIdx: number = trimmed.indexOf('://');
  const hostStart: number = schemeIdx >= 0 ? schemeIdx + 3 : 0;
  const prefix: string = trimmed.substring(0, hostStart);
  const rest: string = trimmed.substring(hostStart);
  let authEnd: number = rest.length;
  for (let i: number = 0; i < rest.length; i++) {
    const c: string = rest.charAt(i);
    if (c === '/' || c === '?' || c === '#') {
      authEnd = i;
      break;
    }
  }
  const authority: string = rest.substring(0, authEnd);
  let path: string = rest.substring(authEnd);
  while (path.length > 0 && path.charAt(path.length - 1) === '/') {
    path = path.substring(0, path.length - 1);
  }
  let host: string = authority;
  let port: string = '';
  let hasPort: boolean = false;
  if (authority.length > 0 && authority.charAt(0) === '[') {
    const close: number = authority.indexOf(']');
    if (close > 0) {
      host = authority.substring(0, close + 1);
      const after: string = authority.substring(close + 1);
      if (after.length > 0 && after.charAt(0) === ':') {
        port = after.substring(1);
        hasPort = true;
      }
    }
  } else {
    const colon: number = authority.lastIndexOf(':');
    // 多于一个冒号且未加方括号：按裸 IPv6 处理，不切分端口
    const firstColon: number = authority.indexOf(':');
    if (colon >= 0 && colon === firstColon) {
      const maybePort: string = authority.substring(colon + 1);
      if (maybePort.length === 0 || isAllDigits(maybePort)) {
        host = authority.substring(0, colon);
        port = maybePort;
        hasPort = true;
      }
    }
  }
  return { prefix: prefix, host: host, port: port, hasPort: hasPort, path: path };
}

/** 用 newPort 替换或补齐 URL 的端口，保留原有协议与路径前缀 */
export function replaceUrlPort(raw: string, newPort: number | string): string {
  const parts: UrlParts = parseHttpUrlParts(raw);
  if (parts.host.length === 0) {
    return raw.trim();
  }
  const p: string = typeof newPort === 'number' ? `${newPort as number}` : `${newPort as string}`;
  return `${parts.prefix}${parts.host}:${p}${parts.path}`;
}

/** 由桌面 Agent 地址（8766）推导 ingest 服务基址（8767），保留路径前缀 */
export function deriveIngestBaseUrl(agentBase: string, port: number = 8767): string {
  const base: string = agentBase.trim();
  if (base.length === 0) {
    return '';
  }
  return replaceUrlPort(base, port);
}

/** 由桌面 Agent 地址（8766）推导协同扫描服务基址（8767），保留路径前缀 */
export function deriveScanBaseUrlPure(agentBase: string, port: number = 8767): string {
  const base: string = agentBase.trim();
  if (base.length === 0) {
    return '';
  }
  return replaceUrlPort(base, port);
}

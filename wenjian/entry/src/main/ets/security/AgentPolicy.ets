// 代码级 Agent 策略网关（2026 OWASP ASI01-10 / NIST CAISI / Meta Rule of Two）
// 设计原则：策略在代码中执行，而非写在提示词里（OWASP ASI02/ASI01）。
// 依据：OWASP Top 10 for Agentic Applications 2026；
//       NIST CAISI AI Agent Standards Initiative 2026-02；
//       《智能体规范应用与创新发展实施意见》2026-05（用户最终决定权）；
//       A2A Protocol v1.0（独立身份 + 短命窄域凭证 + 签名 Agent Card）。

import { AuditLog } from './AuditLog';

/** 会话能力面：Meta Agents Rule of Two 的三类能力 */
export enum Capability {
  UNTRUSTED_INPUT = 'untrusted_input',       // 处理不可信输入（ASR 文本/上传文档/外部内容）
  SENSITIVE_DATA = 'sensitive_data',         // 访问敏感系统或私密数据（声纹/逐字稿/密钥）
  STATE_CHANGE = 'state_change'             // 改变状态或对外通信（改纪要/导出/网络发送）
}

/** 决策边界：对应 2026-05 实施意见的三种决策方式 */
export enum DecisionBoundary {
  USER_ONLY = 'user_only',           // 仅限用户本人决策
  USER_AUTHORIZED = 'user_authorized', // 需用户授权决策
  AGENT_AUTONOMOUS = 'agent_autonomous' // 智能体自主决策（用户有知情权与最终决定权）
}

/** 工具权限档案：范围 + 速率限制 + 出站白名单（OWASP ASI02） */
export interface ToolProfile {
  toolName: string;
  allowedScopes: string[];
  maxCallsPerMinute: number;
  outboundAllowlist: string[];
  destructive: boolean;
  boundary: DecisionBoundary;
}

/** 短命窄域凭证（OWASP ASI03）：按任务签发，到期失效，智能体不可自签长期权限 */
export interface ScopedToken {
  agentId: string;
  scopes: string[];
  issuedAt: number;
  expiresAt: number;
  selfSigned: boolean;
}

export interface PolicyVerdict {
  allowed: boolean;
  reason: string;
  needsUserConfirmation: boolean;
  boundary: DecisionBoundary;
}

export class AgentPolicy {
  private static instance: AgentPolicy = new AgentPolicy();
  private toolProfiles: Map<string, ToolProfile> = new Map();
  private activeCapabilities: Set<Capability> = new Set();
  private tokens: Map<string, ScopedToken> = new Map();
  private callWindows: Map<string, number[]> = new Map();

  static getInstance(): AgentPolicy {
    return AgentPolicy.instance;
  }

  /** 注册工具权限档案（最小必要） */
  registerTool(profile: ToolProfile): void {
    this.toolProfiles.set(profile.toolName, profile);
  }

  /** 注册内置安全工具（纯本地查询，无出站）；会议启动时由编排器调用，可重复调用 */
  registerBuiltinTools(): void {
    this.registerTool({
      toolName: 'meeting_search',
      allowedScopes: ['tool:meeting_search'],
      maxCallsPerMinute: 30,
      outboundAllowlist: [],
      destructive: false,
      boundary: DecisionBoundary.AGENT_AUTONOMOUS
    });
  }

  /** 查询工具是否已注册 */
  hasTool(toolName: string): boolean {
    return this.toolProfiles.has(toolName);
  }

  /** 会话能力面声明；Meta Rule of Two：三类能力最多同时具备两类 */
  declareCapability(cap: Capability): PolicyVerdict {
    this.activeCapabilities.add(cap);
    if (this.activeCapabilities.size > 2) {
      const reason = '违反 Meta Rule of Two：会话同时具备三类能力，禁止自主运行';
      AuditLog.getInstance().append('POLICY_VIOLATION', 'agent_policy', reason);
      return { allowed: false, reason, needsUserConfirmation: true, boundary: DecisionBoundary.USER_ONLY };
    }
    return {
      allowed: true,
      reason: `能力面 ${this.activeCapabilities.size}/2`,
      needsUserConfirmation: false,
      boundary: DecisionBoundary.AGENT_AUTONOMOUS
    };
  }

  resetCapabilities(): void {
    this.activeCapabilities.clear();
  }

  /** 签发短命窄域凭证；敏感任务默认 5 分钟，禁止自签 */
  issueToken(agentId: string, scopes: string[], ttlMs: number = 5 * 60 * 1000): ScopedToken {
    const now = Date.now();
    const token: ScopedToken = {
      agentId: agentId,
      scopes: scopes.slice(),
      issuedAt: now,
      expiresAt: now + ttlMs,
      selfSigned: false
    };
    this.tokens.set(agentId, token);
    return token;
  }

  /** 校验工具调用：白名单 + 作用域 + 速率限制 + 出站白名单 + 决策边界 */
  checkToolCall(agentId: string, toolName: string, scope: string, outboundHost: string = ''): PolicyVerdict {
    const profile = this.toolProfiles.get(toolName);
    if (profile === undefined) {
      return this.deny(agentId, `工具 ${toolName} 未注册（默认拒绝）`);
    }
    if (profile.allowedScopes.indexOf(scope) < 0) {
      return this.deny(agentId, `作用域 ${scope} 超出 ${toolName} 授权范围`);
    }
    if (!this.withinRateLimit(toolName, profile.maxCallsPerMinute)) {
      return this.deny(agentId, `工具 ${toolName} 调用超过速率限制 ${profile.maxCallsPerMinute}/min`);
    }
    if (outboundHost.length > 0 && profile.outboundAllowlist.indexOf(outboundHost) < 0) {
      return this.deny(agentId, `出站目标 ${outboundHost} 不在白名单`);
    }
    const token = this.tokens.get(agentId);
    if (token === undefined || Date.now() > token.expiresAt) {
      return this.deny(agentId, `智能体 ${agentId} 凭证缺失或已过期`);
    }
    if (token.selfSigned) {
      return this.deny(agentId, '禁止自签长期凭证');
    }
    if (token.scopes.indexOf(scope) < 0) {
      return this.deny(agentId, `凭证作用域不含 ${scope}`);
    }
    if (profile.destructive || profile.boundary === DecisionBoundary.USER_AUTHORIZED
        || profile.boundary === DecisionBoundary.USER_ONLY) {
      return {
        allowed: false,
        reason: `高风险操作需用户确认（2026-05 实施意见：用户最终决定权）`,
        needsUserConfirmation: true,
        boundary: profile.boundary
      };
    }
    return {
      allowed: true,
      reason: '策略通过',
      needsUserConfirmation: false,
      boundary: profile.boundary
    };
  }

  private deny(agentId: string, reason: string): PolicyVerdict {
    AuditLog.getInstance().append('POLICY_DENY', agentId, reason);
    return {
      allowed: false,
      reason,
      needsUserConfirmation: false,
      boundary: DecisionBoundary.USER_ONLY
    };
  }

  private withinRateLimit(toolName: string, maxPerMinute: number): boolean {
    const now = Date.now();
    let calls = this.callWindows.get(toolName);
    if (calls === undefined) {
      calls = [];
      this.callWindows.set(toolName, calls);
    }
    while (calls.length > 0 && now - calls[0] > 60 * 1000) {
      calls.shift();
    }
    if (calls.length >= maxPerMinute) {
      return false;
    }
    calls.push(now);
    return true;
  }
}

export const agentPolicy: AgentPolicy = AgentPolicy.getInstance();

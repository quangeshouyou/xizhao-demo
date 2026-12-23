# -*- coding: utf-8 -*-
"""openJiuwen agent-core 真实接入演示脚本（犀照 × openJiuwen）。

把 xizhao_bridge.py 的 7 个犀照工具 + 卷宗六维审查工具，通过 openJiuwen 官方 SDK
（openjiuwen.core.foundation.tool.LocalFunction / ToolCard、openjiuwen.core.single_agent.ReActAgent、
openjiuwen.core.runner.Runner）注册到真实 openJiuwen ReActAgent 运行时，
由 openJiuwen 负责任务规划、工具选择/调用与观察循环，真实访问本机犀照 8766 服务。

用法（需 Python 3.11+ 与 openjiuwen）：
  export DEEPSEEK_API_KEY=sk-...
  python openjiuwen_xizhao_demo.py --base http://127.0.0.1:8766 --sync-token <X-Sync-Token> \
      --user admin --password Admin@123456 --case-id A2026-00001 --mode all
"""
from __future__ import annotations

import argparse
import asyncio
import json
import os
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
if HERE not in sys.path:
    sys.path.insert(0, HERE)

import xizhao_bridge as br  # 同目录 xizhao_bridge.py

from openjiuwen.core.foundation.tool import LocalFunction, ToolCard
from openjiuwen.core.runner import Runner
from openjiuwen.core.single_agent import AgentCard, ReActAgent, ReActAgentConfig

SIX_DIM_TOOL = {
    "type": "function",
    "function": {
        "name": "xizhao_six_dim_review",
        "description": "对指定案件执行卷宗六维审查（Leader + 6 个角色：程序/证据/期限/文书/一致性/七何要素），"
                       "调用犀照后端逐角色审查并汇总为 Markdown 报告。结论仅作办案辅助，须人工复核。",
        "parameters": {
            "type": "object",
            "properties": {"case_id": {"type": "string", "description": "案号或案件 ID，如 A2026-00001"}},
            "required": ["case_id"],
        },
    },
}


def build_agent(client: br.XizhaoClient, api_base: str, api_key: str, model: str, max_iter: int = 6):
    """把犀照工具注册进 openJiuwen agent-core ReActAgent，返回 agent 实例。"""
    toolkit = br.XizhaoToolkit(client)
    specs = list(br.FUNCTION_TOOLS) + [SIX_DIM_TOOL]
    local_tools = []
    for spec in specs:
        fn = spec["function"]
        name = fn["name"]
        if name == "xizhao_six_dim_review":
            def _exec_six(case_id: str = "", _c=client):
                res = br.run_six_dim_review(_c, case_id)
                return res.get("report_markdown", "")
            func = _exec_six
            render = lambda r: (r if isinstance(r, str) else json.dumps(r, ensure_ascii=False))[:8000]
        else:
            def _exec(_name=name, _tk=toolkit, **kwargs):
                return _tk.call(_name, kwargs)
            func = _exec
            render = lambda r: json.dumps(r, ensure_ascii=False)[:6000]
        lt = LocalFunction(
            card=ToolCard(
                id=name, name=name, description=fn.get("description", ""),
                input_params=fn.get("parameters", {"type": "object", "properties": {}}),
                call_timeout=300.0,
            ),
            func=func, render=render,
        )
        Runner.resource_mgr.add_tool(lt)
        local_tools.append(lt)

    agent = ReActAgent(card=AgentCard(
        id="xizhao_openjiuwen_agent",
        name="犀照刑侦办案助手（openJiuwen agent-core ReActAgent）",
        description="基于 openJiuwen agent-core 的刑侦办案助手，通过犀照工具查询案件/证据/文书/期限并执行六维审查。",
    ))
    sys_prompt = (
        "你是「犀照 · 刑侦全流程 AI 办案中枢」的办案助手，运行在 openJiuwen agent-core 的 ReActAgent 运行时上。\n"
        "规则：1) 涉及案件数据必须调用犀照工具（xizhao_list_cases / xizhao_case_overview / xizhao_agent_chat / "
        "xizhao_six_dim_review 等）获取真实结果，不得编造；2) 结论仅作辅助，须注明“须由办案人员人工复核”；"
        "3) 不得输出有罪/说谎/情绪判断；4) 最后用简体中文给出清晰、分点的最终答复。"
    )
    cfg = (
        ReActAgentConfig()
        .configure_model_client(provider="OpenAI", api_key=api_key, api_base=api_base,
                                model_name=model, verify_ssl=True)
        .configure_prompt_template([{"role": "system", "content": sys_prompt}])
        .configure_max_iterations(max_iter)
    )
    agent.configure(cfg)
    for lt in local_tools:
        agent.ability_manager.add(lt.card)
    return agent


async def run_query(agent, query: str):
    t0 = time.time()
    r = await Runner.run_agent(agent, {"query": query})
    out = r.get("output") if isinstance(r, dict) else r
    return out, time.time() - t0


def main(argv=None):
    ap = argparse.ArgumentParser(description="openJiuwen agent-core × 犀照 真实接入演示")
    ap.add_argument("--base", default=br.DEFAULT_BASE)
    ap.add_argument("--sync-token", default="")
    ap.add_argument("--user", default="")
    ap.add_argument("--password", default="")
    ap.add_argument("--case-id", default="A2026-00001")
    ap.add_argument("--api-base", default=os.environ.get("DEEPSEEK_API_BASE", "https://api.deepseek.com"))
    ap.add_argument("--api-key", default=os.environ.get("DEEPSEEK_API_KEY", ""))
    ap.add_argument("--model", default=os.environ.get("OPENJIUWEN_MODEL", "deepseek-chat"))
    ap.add_argument("--mode", choices=["all", "overview", "sixdim", "query"], default="all")
    ap.add_argument("--query", default="")
    ap.add_argument("--out", default="")
    a = ap.parse_args(argv)

    if not a.api_key:
        print("ERROR: 需要 DEEPSEEK_API_KEY 环境变量或 --api-key"); return 2
    client = br.XizhaoClient(a.base, sync_token=a.sync_token or None)
    ping = client.ping()
    print("[bridge] ping:", json.dumps(ping, ensure_ascii=False))
    if a.user and a.password:
        tok = client.login(a.user, a.password)
        print("[bridge] login:", "ok" if tok else "no token")

    agent = build_agent(client, a.api_base, a.api_key, a.model, max_iter=6)
    report = []

    async def go():
        if a.mode == "query":
            q = a.query or "列出案件库"
            out, dt = await run_query(agent, q)
            report.append(("query", q, out, dt))
            return
        if a.mode in ("all", "overview"):
            q1 = (f"请调用犀照工具：先列出案件库确认 {a.case_id} 存在，再获取案件 {a.case_id} 的概况"
                  f"（证据/文书/期限数量等）。最后用不超过 5 条要点简洁汇报，并注明须人工复核。")
            out, dt = await run_query(agent, q1)
            report.append(("overview", q1, out, dt))
        if a.mode in ("all", "sixdim"):
            q2 = (f"请调用 xizhao_six_dim_review 工具，对案件 {a.case_id} 执行卷宗六维审查，"
                  f"然后用不超过 6 条要点总结最高风险的发现（每条注明角色维度），并注明仅作辅助、须人工复核。")
            out, dt = await run_query(agent, q2)
            report.append(("sixdim", q2, out, dt))

    asyncio.run(go())
    lines = []
    for kind, q, out, dt in report:
        lines.append("=" * 78)
        lines.append(f"# [{kind}] openJiuwen ReActAgent 任务（耗时 {dt:.1f}s）")
        lines.append("QUERY: " + q)
        lines.append("RESULT:")
        lines.append(str(out))
    text = "\n".join(lines)
    print(text)
    if a.out:
        open(a.out, "w", encoding="utf-8").write(text)
        print("saved ->", a.out)
    return 0


if __name__ == "__main__":
    sys.exit(main())

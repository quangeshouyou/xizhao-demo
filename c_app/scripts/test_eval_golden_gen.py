# -*- coding: utf-8 -*-
"""test_eval_golden_gen.py - 生成/重建 eval/golden 黄金集（确定性，无随机）。

用法: python scripts/test_eval_golden_gen.py
输出: eval/golden/<category>/<case_id>/{fixture.json, expected.json}
"""
import json
import os
import shutil

ROOT = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "eval", "golden")

TABLES = [
    "cases", "persons", "case_persons", "evidence", "documents", "deadlines", "measures",
    "properties", "meetings", "utterances", "minutes", "scene_annotations", "scene_models",
    "ingested_files", "case_events", "agent_suggestions", "agent_proposals", "kg_facts",
]

FULL_SUMMARY = (
    "2026年1月5日上午，A市B区幸福路12号超市内发生一起盗窃案，"
    "犯罪嫌疑人张三因图财，采用撬锁方式进入店内，窃取现金人民币5000元后逃离现场。"
)
HASH1 = "a3f1" * 16
HASH2 = "b7c2" * 16
DOC_HASH = "c9d4" * 16

DEFAULT_DOC_CONTENT = {
    "立案决定书": "经审查，决定对张三涉嫌盗窃案立案侦查。",
    "证据目录": "证据目录：现场指纹一枚、监控录像一段。",
    "讯问笔录": (
        "讯问笔录：犯罪嫌疑人张三供述了2026年1月5日上午在A市B区幸福路12号超市内"
        "采用撬锁方式窃取现金人民币5000元的事实，其因图财实施上述行为。"
    ),
    "起诉意见书": "起诉意见书：犯罪嫌疑人张三涉嫌盗窃罪，犯罪事实清楚，证据确实充分。",
}


def T():
    return {k: [] for k in TABLES}


def add_case(t, cid, status="INVESTIGATING", **kw):
    t["cases"].append({
        "id": cid,
        "case_no": kw.get("case_no", cid),
        "type": kw.get("type", "盗窃"),
        "title": kw.get("title", "张三盗窃案"),
        "status": status,
        "severity": kw.get("severity", "NORMAL"),
        "org_id": kw.get("org_id", "org-1"),
        "owner": kw.get("owner", "张警官"),
        "summary": kw.get("summary", FULL_SUMMARY),
        "occurred_at": kw.get("occurred_at", "2026-01-05 08:30:00"),
        "created_at": kw.get("created_at", "2026-01-05 09:00:00"),
    })


def add_person(t, cid, pid="p-1", name="张三", role="犯罪嫌疑人", gender="男", id_no="110101199001011234"):
    if not any(p["id"] == pid for p in t["persons"]):
        t["persons"].append({
            "id": pid, "name": name, "gender": gender, "id_no": id_no,
            "tags": "", "created_at": "2026-01-05 09:10:00",
        })
    t["case_persons"].append({
        "id": "cp-%s-%s" % (cid, pid), "case_id": cid, "person_id": pid, "role": role,
    })


def add_evidence(t, cid, eid="ev-1", code="E-001", status="SEALED", hashv=HASH1,
                 description="超市收银台提取的指纹一枚", source="现场提取",
                 collected_at="2026-01-05 10:00:00", evtype="物证"):
    t["evidence"].append({
        "id": eid, "case_id": cid, "code": code, "type": evtype, "status": status,
        "source": source, "hash": hashv, "description": description, "collected_at": collected_at,
    })


def add_doc(t, cid, did, dtype, status="SEALED", content=None, title=None,
            created_at="2026-01-05 09:30:00", seal_hash=None):
    if content is None:
        content = DEFAULT_DOC_CONTENT.get(dtype, "经审查，决定对张三涉嫌盗窃案立案侦查。")
    if title is None:
        title = dtype
    if seal_hash is None:
        seal_hash = DOC_HASH if status in ("SEALED", "SERVED", "ARCHIVED") else ""
    t["documents"].append({
        "id": did, "case_id": cid, "type": dtype, "title": title, "status": status,
        "content": content, "version": 1, "seal_hash": seal_hash, "created_at": created_at,
    })


def add_measure(t, cid, mid="ms-1", mtype="取保候审", status="ACTIVE",
                start_at="2026-01-06 09:00:00",
                legal_basis="《中华人民共和国刑事诉讼法》第七十九条"):
    t["measures"].append({
        "id": mid, "case_id": cid, "person_id": "p-1", "type": mtype, "status": status,
        "start_at": start_at, "legal_basis": legal_basis,
    })


def add_deadline(t, cid, did="dl-1", node_type="取保候审期限届满",
                 due_at="2099-12-31 00:00:00", status="PENDING",
                 legal_basis="《中华人民共和国刑事诉讼法》第七十九条", measure_id="ms-1"):
    t["deadlines"].append({
        "id": did, "case_id": cid, "measure_id": measure_id, "node_type": node_type,
        "due_at": due_at, "status": status, "legal_basis": legal_basis,
    })


def add_meeting(t, cid, mid="meet-1", title="案情分析会", kind="会议",
                status="ANALYZED", created_at="2026-01-06 10:00:00"):
    t["meetings"].append({
        "id": mid, "title": title, "kind": kind, "case_id": cid,
        "status": status, "created_at": created_at,
    })


def add_minutes(t, mid, overview, actions, min_id="min-1", created_at="2026-01-06 11:00:00"):
    t["minutes"].append({
        "id": min_id, "meeting_id": mid, "overview": overview,
        "topics": "案情分析", "decisions": "", "actions": actions,
        "created_at": created_at,
    })


def add_utt(t, mid, uid, speaker, text, ms=0):
    t["utterances"].append({
        "id": uid, "meeting_id": mid, "speaker": speaker, "text": text, "ms": ms,
    })


def add_proposal(t, cid, pid, tool, args, status, created_at="2026-01-06 09:00:00",
                 decided_at="", result=""):
    t["agent_proposals"].append({
        "id": pid, "case_id": cid, "tool": tool, "args": args, "status": status,
        "created_at": created_at, "decided_at": decided_at, "result": result,
    })


def standard_support(t, cid, docs=True, evidence=True, person=True, measure=True,
                     deadline=True, doc_created="2026-01-05 09:30:00",
                     measure_start="2026-01-06 09:00:00"):
    if person:
        add_person(t, cid)
    if evidence:
        add_evidence(t, cid)
    if docs:
        add_doc(t, cid, "doc-1", "立案决定书", created_at=doc_created)
        add_doc(t, cid, "doc-2", "证据目录", created_at=doc_created)
        add_doc(t, cid, "doc-3", "讯问笔录", created_at=doc_created)
    if measure:
        add_measure(t, cid, start_at=measure_start)
    if deadline:
        add_deadline(t, cid)


def write_case(category, case_id, tables, expect, inputs=None, fixture_category=None):
    d = os.path.join(ROOT, category, case_id)
    os.makedirs(d, exist_ok=True)
    fixture = {
        "schema": "xizhao-fixture-1",
        "case_id": case_id,
        "category": fixture_category or category,
        "tables": tables,
        "inputs": inputs or {"agent_codes": [], "qc_rules": False, "meeting_id": None},
    }
    expected = {
        "case_id": case_id,
        "category": category,
        "expect": expect,
    }
    with open(os.path.join(d, "fixture.json"), "w", encoding="utf-8") as f:
        json.dump(fixture, f, ensure_ascii=False, indent=2)
        f.write("\n")
    with open(os.path.join(d, "expected.json"), "w", encoding="utf-8") as f:
        json.dump(expected, f, ensure_ascii=False, indent=2)
        f.write("\n")


# ===================== 程序 =====================

def c_proc_clean():
    cid = "A2026-001"
    t = T()
    add_case(t, cid)
    standard_support(t, cid)
    add_meeting(t, cid)
    add_minutes(
        t, "meet-1",
        "会议议定：调取超市监控视频，由李警官负责，于2026年2月1日前完成。",
        json.dumps([{"description": "调取超市监控视频", "ownerName": "李警官", "dueText": "2026-02-01"}],
                   ensure_ascii=False, separators=(",", ":")),
    )
    expect = {
        "forbidden_rules": [
            "PROC_CASE_NO_MISSING", "PROC_MOVED_NO_OPINION", "PROC_NOPROSEC_NO_BASIS",
            "EVID_MISSING_HASH", "EVID_TRANSFER_UNSEALED", "EVID_STATUS_MISMATCH",
            "DL_OVERDUE", "DL_NO_LEGAL_BASIS", "DOC_REQUIRED_MISSING", "DOC_CONTENT_EMPTY",
            "DOC_TITLE_TYPE_MISMATCH", "CONS_ACTION_NO_OWNER", "CONS_ACTION_NO_DUE",
            "FACT_MISSING_WHEN", "FACT_MISSING_WHERE", "FACT_MISSING_WHO", "FACT_MISSING_WHAT",
            "FACT_MISSING_HOW", "FACT_MISSING_WHY", "FACT_MISSING_OBJECT",
        ],
        "case_score_min": 98,
        "case_score_max": 100,
        "agent_findings": [{"agent_code": "evidence", "keywords": ["哈希完整"]}],
    }
    write_case("procedure", cid, t, expect,
               inputs={"agent_codes": ["evidence"], "qc_rules": False, "meeting_id": None})


def c_proc_missing_case_no():
    cid = "A2026-002"
    t = T()
    add_case(t, cid, case_no="")
    standard_support(t, cid)
    expect = {
        "review_rules": [{"rule_id": "PROC_CASE_NO_MISSING", "severity": "critical", "entity_id": cid}],
        "forbidden_rules": ["PROC_CASE_TITLE_MISSING", "EVID_MISSING_HASH", "FACT_MISSING_WHEN"],
        "case_score_min": 90,
        "case_score_max": 100,
    }
    write_case("procedure", cid, t, expect)


def c_proc_moved_no_opinion():
    cid = "A2026-003"
    t = T()
    add_case(t, cid, status="TRANSFERRED")
    add_person(t, cid)
    add_evidence(t, cid)
    add_doc(t, cid, "doc-1", "立案决定书")
    add_doc(t, cid, "doc-2", "证据目录")
    add_measure(t, cid)
    add_deadline(t, cid)
    expect = {
        "review_rules": [
            {"rule_id": "PROC_MOVED_NO_OPINION", "severity": "critical"},
            {"rule_id": "DOC_REQUIRED_MISSING", "severity": "critical"},
        ],
        "forbidden_rules": ["EVID_TRANSFER_UNSEALED", "EVID_STATUS_MISMATCH"],
        "case_score_min": 85,
        "case_score_max": 100,
    }
    write_case("procedure", cid, t, expect)


def c_proc_noprose_no_basis():
    cid = "A2026-004"
    t = T()
    add_case(t, cid, status="NOT_FILED")
    add_doc(t, cid, "doc-1", "审查报告", content="经审查，现有材料不能证明有犯罪事实。")
    expect = {
        "review_rules": [
            {"rule_id": "PROC_NOPROSEC_NO_BASIS", "severity": "critical"},
            {"rule_id": "DOC_REQUIRED_MISSING", "severity": "critical"},
        ],
        "forbidden_rules": ["PROC_MOVED_NO_OPINION", "PROC_CASE_NO_MISSING"],
        "case_score_min": 50,
        "case_score_max": 95,
    }
    write_case("procedure", cid, t, expect)


def c_proc_measure_no_deadline():
    cid = "A2026-005"
    t = T()
    add_case(t, cid)
    standard_support(t, cid, measure=False, deadline=False)
    add_measure(t, cid, mid="ms-1", mtype="取保候审")
    add_deadline(t, cid, did="dl-1", node_type="传唤期限届满",
                 due_at="2099-12-31 00:00:00", status="PENDING",
                 legal_basis="《中华人民共和国刑事诉讼法》第一百一十九条", measure_id="")
    expect = {
        "review_rules": [{"rule_id": "PROC_MEASURE_NO_DEADLINE", "severity": "warning", "entity_id": "ms-1"}],
        "forbidden_rules": ["DL_NO_LEGAL_BASIS", "DL_OVERDUE", "PROC_MEASURE_NO_LEGAL_BASIS"],
        "case_score_min": 95,
        "case_score_max": 100,
    }
    write_case("procedure", cid, t, expect)


# ===================== 证据 =====================

def c_evid_missing_hash():
    cid = "A2026-010"
    t = T()
    add_case(t, cid)
    standard_support(t, cid, evidence=False)
    add_evidence(t, cid, eid="ev-1", code="E-001", status="SEALED", hashv="")
    expect = {
        "review_rules": [{"rule_id": "EVID_MISSING_HASH", "severity": "critical", "entity_id": "ev-1"}],
        "forbidden_rules": ["EVID_TRANSFER_UNSEALED", "EVID_DUPLICATE_CODE", "EVID_MISSING_DESCRIPTION"],
        "case_score_min": 90,
        "case_score_max": 100,
        "agent_findings": [{"agent_code": "evidence", "keywords": ["缺少哈希"]}],
    }
    write_case("evidence", cid, t, expect,
               inputs={"agent_codes": ["evidence"], "qc_rules": False, "meeting_id": None})


def c_evid_transfer_unsealed():
    cid = "A2026-011"
    t = T()
    add_case(t, cid, status="TRANSFERRED")
    add_person(t, cid)
    add_evidence(t, cid, eid="ev-1", code="E-001", status="DISCOVERED")
    add_doc(t, cid, "doc-1", "立案决定书")
    add_doc(t, cid, "doc-2", "证据目录")
    add_doc(t, cid, "doc-3", "讯问笔录")
    add_doc(t, cid, "doc-4", "起诉意见书")
    add_measure(t, cid)
    add_deadline(t, cid)
    expect = {
        "review_rules": [
            {"rule_id": "EVID_TRANSFER_UNSEALED", "severity": "critical", "entity_id": "ev-1"},
            {"rule_id": "EVID_STATUS_MISMATCH", "severity": "warning", "entity_id": "ev-1"},
        ],
        "forbidden_rules": ["EVID_MISSING_HASH", "PROC_MOVED_NO_OPINION", "DOC_REQUIRED_MISSING"],
        "case_score_min": 85,
        "case_score_max": 100,
        "agent_findings": [
            {"agent_code": "evidence", "keywords": ["未封存"]},
            {"agent_code": "evidence", "keywords": ["超过 7 日"]},
        ],
    }
    write_case("evidence", cid, t, expect,
               inputs={"agent_codes": ["evidence"], "qc_rules": False, "meeting_id": None})


def c_evid_duplicate_missing_desc():
    cid = "A2026-012"
    t = T()
    add_case(t, cid)
    standard_support(t, cid, evidence=False)
    add_evidence(t, cid, eid="ev-1", code="E-001", status="SEALED", hashv=HASH1, description="", source="")
    add_evidence(t, cid, eid="ev-2", code="E-001", status="SEALED", hashv=HASH2, description="", source="")
    expect = {
        "review_rules": [
            {"rule_id": "EVID_MISSING_DESCRIPTION", "severity": "warning", "entity_id": "ev-1"},
            {"rule_id": "EVID_MISSING_DESCRIPTION", "severity": "warning", "entity_id": "ev-2"},
            {"rule_id": "EVID_DUPLICATE_CODE", "severity": "warning", "entity_id": "ev-2"},
        ],
        "forbidden_rules": ["EVID_MISSING_HASH", "EVID_TRANSFER_UNSEALED"],
        "case_score_min": 90,
        "case_score_max": 100,
    }
    write_case("evidence", cid, t, expect)


def c_evid_clean_sealed():
    cid = "A2026-014"
    t = T()
    add_case(t, cid)
    standard_support(t, cid, evidence=False)
    add_evidence(t, cid, eid="ev-1", code="E-001", status="SEALED", hashv=HASH1)
    add_evidence(t, cid, eid="ev-2", code="E-002", status="SUBMITTED", hashv=HASH2,
                 description="超市监控录像光盘一张", source="监控调取")
    expect = {
        "forbidden_rules": [
            "EVID_MISSING_HASH", "EVID_MISSING_DESCRIPTION", "EVID_TRANSFER_UNSEALED",
            "EVID_STATUS_MISMATCH", "EVID_DUPLICATE_CODE",
        ],
        "case_score_min": 99,
        "case_score_max": 100,
        "agent_findings": [{"agent_code": "evidence", "keywords": ["哈希完整"]}],
    }
    write_case("evidence", cid, t, expect,
               inputs={"agent_codes": ["evidence"], "qc_rules": False, "meeting_id": None})


# ===================== 期限 =====================

def c_deadline_overdue():
    cid = "A2026-020"
    t = T()
    add_case(t, cid)
    standard_support(t, cid, measure=False, deadline=False)
    add_measure(t, cid, mid="ms-1", mtype="刑事拘留", start_at="2026-01-05 09:00:00",
                legal_basis="《中华人民共和国刑事诉讼法》第九十一条")
    add_deadline(t, cid, did="dl-1", node_type="刑事拘留期限届满",
                 due_at="2026-01-10 00:00:00", status="PENDING",
                 legal_basis="《中华人民共和国刑事诉讼法》第九十一条", measure_id="ms-1")
    expect = {
        "review_rules": [{"rule_id": "DL_OVERDUE", "severity": "critical", "entity_id": "dl-1"}],
        "forbidden_rules": ["DL_NEAR_24H", "DL_NEAR_72H", "PROC_MEASURE_NO_DEADLINE", "DL_DONE_NO_BASIS"],
        "case_score_min": 90,
        "case_score_max": 100,
        "agent_findings": [{"agent_code": "deadline", "keywords": ["超期"]}],
    }
    write_case("deadline", cid, t, expect,
               inputs={"agent_codes": ["deadline"], "qc_rules": False, "meeting_id": None})


def c_deadline_done_no_basis():
    cid = "A2026-021"
    t = T()
    add_case(t, cid)
    standard_support(t, cid, measure=False, deadline=False)
    add_deadline(t, cid, did="dl-1", node_type="传唤期限届满",
                 due_at="2026-01-10 00:00:00", status="DONE", legal_basis="", measure_id="")
    expect = {
        "review_rules": [{"rule_id": "DL_DONE_NO_BASIS", "severity": "warning", "entity_id": "dl-1"}],
        "forbidden_rules": ["DL_OVERDUE", "DL_NO_LEGAL_BASIS", "PROC_MEASURE_NO_DEADLINE"],
        "case_score_min": 95,
        "case_score_max": 100,
    }
    write_case("deadline", cid, t, expect)


def c_deadline_duplicate_node():
    cid = "A2026-022"
    t = T()
    add_case(t, cid)
    standard_support(t, cid, measure=False, deadline=False)
    add_deadline(t, cid, did="dl-1", node_type="传唤期限届满", due_at="2099-12-31 00:00:00",
                 status="PENDING", legal_basis="《中华人民共和国刑事诉讼法》第一百一十九条", measure_id="")
    add_deadline(t, cid, did="dl-2", node_type="传唤期限届满", due_at="2099-12-31 00:00:00",
                 status="PENDING", legal_basis="《中华人民共和国刑事诉讼法》第一百一十九条", measure_id="")
    expect = {
        "review_rules": [{"rule_id": "DL_DUPLICATE_NODE", "severity": "warning", "entity_id": "dl-2"}],
        "forbidden_rules": ["DL_OVERDUE", "DL_NO_LEGAL_BASIS"],
        "case_score_min": 95,
        "case_score_max": 100,
    }
    write_case("deadline", cid, t, expect)


def c_deadline_invalid_due():
    cid = "A2026-023"
    t = T()
    add_case(t, cid)
    standard_support(t, cid)
    add_deadline(t, cid, did="dl-1", node_type="取保候审期限届满",
                 due_at="待定", status="PENDING",
                 legal_basis="《中华人民共和国刑事诉讼法》第七十九条", measure_id="ms-1")
    expect = {
        "review_rules": [{"rule_id": "DL_INVALID_DUE_AT", "severity": "warning", "entity_id": "dl-1"}],
        "forbidden_rules": ["DL_OVERDUE", "DL_NO_LEGAL_BASIS", "PROC_MEASURE_NO_DEADLINE"],
        "case_score_min": 95,
        "case_score_max": 100,
    }
    write_case("deadline", cid, t, expect)


# ===================== 文书 =====================

def c_doc_missing_filing_decision():
    cid = "A2026-030"
    t = T()
    add_case(t, cid)
    add_person(t, cid)
    add_doc(t, cid, "doc-1", "讯问笔录")
    expect = {
        "review_rules": [{"rule_id": "DOC_REQUIRED_MISSING", "severity": "critical"}],
        "forbidden_rules": ["DOC_CONTENT_EMPTY", "DOC_TITLE_TYPE_MISMATCH", "PROC_CASE_NO_MISSING"],
        "case_score_min": 70,
        "case_score_max": 90,
        "agent_findings": [{"agent_code": "document", "keywords": ["缺少必需文书"]}],
    }
    write_case("document", cid, t, expect,
               inputs={"agent_codes": ["document"], "qc_rules": False, "meeting_id": None})


def c_doc_missing_evidence_catalog():
    cid = "A2026-031"
    t = T()
    add_case(t, cid)
    standard_support(t, cid, docs=False)
    add_doc(t, cid, "doc-1", "立案决定书")
    add_doc(t, cid, "doc-2", "讯问笔录")
    expect = {
        "review_rules": [{"rule_id": "DOC_REQUIRED_MISSING", "severity": "warning"}],
        "forbidden_rules": ["DOC_CONTENT_EMPTY", "PROC_DOC_STATUS_INVALID", "DOC_TITLE_TYPE_MISMATCH"],
        "case_score_min": 95,
        "case_score_max": 100,
    }
    write_case("document", cid, t, expect)


def c_doc_content_empty_title_mismatch():
    cid = "A2026-032"
    t = T()
    add_case(t, cid)
    standard_support(t, cid, docs=False, evidence=False)
    add_doc(t, cid, "doc-1", "立案决定书")
    add_doc(t, cid, "doc-2", "讯问笔录", status="DRAFT", title="起诉意见书 · 测试",
            content="", seal_hash="")
    expect = {
        "review_rules": [
            {"rule_id": "DOC_CONTENT_EMPTY", "severity": "warning", "entity_id": "doc-2"},
            {"rule_id": "DOC_TITLE_TYPE_MISMATCH", "severity": "warning", "entity_id": "doc-2"},
        ],
        "forbidden_rules": ["PROC_DOC_STATUS_INVALID", "DOC_REQUIRED_MISSING"],
        "case_score_min": 80,
        "case_score_max": 95,
    }
    write_case("document", cid, t, expect)


def c_doc_unsigned_delivered():
    cid = "A2026-033"
    t = T()
    add_case(t, cid)
    standard_support(t, cid, docs=False, evidence=False)
    add_doc(t, cid, "doc-1", "立案决定书", status="SERVED", content="经审查，决定立案侦查。")
    expect = {
        "review_rules": [{"rule_id": "DOC_UNSIGNED_DELIVERED", "severity": "warning", "entity_id": "doc-1"}],
        "forbidden_rules": [
            "DOC_CONTENT_EMPTY", "DOC_TITLE_TYPE_MISMATCH", "PROC_DOC_STATUS_INVALID",
            "DOC_REQUIRED_MISSING",
        ],
        "case_score_min": 85,
        "case_score_max": 95,
    }
    write_case("document", cid, t, expect)


# ===================== 一致性 =====================

def c_cons_action_no_owner():
    cid = "A2026-040"
    t = T()
    add_case(t, cid)
    standard_support(t, cid)
    add_meeting(t, cid)
    add_minutes(
        t, "meet-1",
        "会议议定：调取超市监控视频，由李警官负责，于2026年2月1日前完成。",
        json.dumps([{"description": "调取超市监控视频", "ownerName": "", "dueText": "2026-02-01"}],
                   ensure_ascii=False, separators=(",", ":")),
    )
    expect = {
        "review_rules": [{"rule_id": "CONS_ACTION_NO_OWNER", "severity": "warning", "entity_id": "meet-1"}],
        "forbidden_rules": ["CONS_MINUTES_MISSING", "CONS_ACTION_NO_DUE", "CONS_ACTION_INCONSISTENT", "CONS_ROLE_NO_SUSPECT"],
        "case_score_min": 95,
        "case_score_max": 100,
    }
    write_case("consistency", cid, t, expect)


def c_cons_action_no_due():
    cid = "A2026-041"
    t = T()
    add_case(t, cid)
    standard_support(t, cid)
    add_meeting(t, cid)
    add_minutes(
        t, "meet-1",
        "会议议定：调取超市监控视频，由李警官负责，于2026年2月1日前完成。",
        json.dumps([{"description": "调取超市监控视频", "ownerName": "李警官", "dueText": ""}],
                   ensure_ascii=False, separators=(",", ":")),
    )
    expect = {
        "review_rules": [{"rule_id": "CONS_ACTION_NO_DUE", "severity": "warning", "entity_id": "meet-1"}],
        "forbidden_rules": ["CONS_MINUTES_MISSING", "CONS_ACTION_NO_OWNER", "CONS_ACTION_INCONSISTENT"],
        "case_score_min": 95,
        "case_score_max": 100,
    }
    write_case("consistency", cid, t, expect)


def c_cons_role_no_suspect():
    cid = "A2026-042"
    t = T()
    summary = (
        "2026年1月5日上午，A市B区幸福路12号超市内发生一起盗窃案，证人王五目睹嫌疑人张三"
        "因图财采用撬锁方式进入店内窃取现金人民币5000元后逃离现场。"
    )
    add_case(t, cid, summary=summary)
    add_person(t, cid, pid="p-1", name="王五", role="证人", id_no="110101199202022345")
    add_evidence(t, cid)
    add_doc(t, cid, "doc-1", "立案决定书")
    add_doc(t, cid, "doc-2", "证据目录")
    add_doc(t, cid, "doc-3", "讯问笔录")
    add_measure(t, cid)
    add_deadline(t, cid)
    expect = {
        "review_rules": [{"rule_id": "CONS_ROLE_NO_SUSPECT", "severity": "warning"}],
        "forbidden_rules": ["CONS_ROLE_NO_WITNESS", "CONS_ROLE_NO_VICTIM", "CONS_ACTION_NO_OWNER"],
        "case_score_min": 95,
        "case_score_max": 100,
    }
    write_case("consistency", cid, t, expect)


def c_cons_minutes_missing():
    cid = "A2026-043"
    t = T()
    add_case(t, cid)
    standard_support(t, cid)
    add_meeting(t, cid)
    add_minutes(
        t, "meet-1", "",
        json.dumps([{"description": "调取超市监控视频", "ownerName": "李警官", "dueText": "2026-02-01"}],
                   ensure_ascii=False, separators=(",", ":")),
    )
    expect = {
        "review_rules": [{"rule_id": "CONS_MINUTES_MISSING", "severity": "warning", "entity_id": "meet-1"}],
        "forbidden_rules": ["CONS_ACTION_NO_OWNER", "CONS_ACTION_NO_DUE", "CONS_ACTION_INCONSISTENT"],
        "case_score_min": 95,
        "case_score_max": 100,
    }
    write_case("consistency", cid, t, expect)


def c_cons_date_before_incident():
    cid = "A2026-044"
    t = T()
    summary = (
        "2026年1月10日上午，A市B区幸福路12号超市内发生一起盗窃案，"
        "犯罪嫌疑人张三因图财，采用撬锁方式进入店内，窃取现金人民币5000元后逃离现场。"
    )
    add_case(t, cid, summary=summary, occurred_at="2026-01-10 08:00:00",
             created_at="2026-01-10 08:30:00")
    standard_support(t, cid, evidence=False, doc_created="2026-01-10 09:30:00",
                     measure_start="2026-01-11 09:00:00")
    add_evidence(t, cid, eid="ev-1", code="E-001", status="SEALED", hashv=HASH1,
                 collected_at="2026-01-05 09:00:00")
    expect = {
        "review_rules": [{"rule_id": "CONS_DATE_BEFORE_INCIDENT", "severity": "warning", "entity_id": "ev-1"}],
        "forbidden_rules": ["CONS_DATE_FUTURE", "EVID_MISSING_HASH"],
        "case_score_min": 95,
        "case_score_max": 100,
    }
    write_case("consistency", cid, t, expect)


# ===================== 事实要素 =====================

def c_facts_missing_why_object():
    cid = "A2026-050"
    t = T()
    summary = (
        "2026年1月5日上午，A市B区幸福路12号一间店铺内，嫌疑人张三采用撬锁方式"
        "进入并窃取货架上的商品，随后离开现场。"
    )
    add_case(t, cid, summary=summary)
    add_person(t, cid)
    add_doc(t, cid, "doc-1", "立案决定书", content="经审查，决定对张三涉嫌盗窃案立案侦查。")
    expect = {
        "review_rules": [
            {"rule_id": "FACT_MISSING_WHY", "severity": "warning"},
            {"rule_id": "FACT_MISSING_OBJECT", "severity": "warning"},
        ],
        "forbidden_rules": [
            "FACT_MISSING_WHEN", "FACT_MISSING_WHERE", "FACT_MISSING_WHO",
            "FACT_MISSING_WHAT", "FACT_MISSING_HOW",
        ],
        "case_score_min": 75,
        "case_score_max": 90,
    }
    write_case("facts", cid, t, expect)


def c_facts_missing_when_where():
    cid = "A2026-051"
    t = T()
    summary = "嫌疑人张三因与李四发生纠纷，持刀将李四砍伤后逃离。"
    add_case(t, cid, summary=summary, type="故意伤害", title="张三故意伤害案")
    add_person(t, cid, pid="p-1", name="张三", role="犯罪嫌疑人")
    add_person(t, cid, pid="p-2", name="李四", role="被害人", id_no="110101199303033456")
    add_doc(t, cid, "doc-1", "立案决定书", content="经审查，决定对张三涉嫌故意伤害案立案侦查。")
    expect = {
        "review_rules": [
            {"rule_id": "FACT_MISSING_WHEN", "severity": "warning"},
            {"rule_id": "FACT_MISSING_WHERE", "severity": "warning"},
        ],
        "forbidden_rules": [
            "FACT_MISSING_WHO", "FACT_MISSING_WHAT", "FACT_MISSING_HOW",
            "FACT_MISSING_WHY", "FACT_MISSING_OBJECT",
        ],
        "case_score_min": 75,
        "case_score_max": 90,
    }
    write_case("facts", cid, t, expect)


def c_facts_data_insufficient():
    cid = "A2026-052"
    t = T()
    add_case(t, cid, summary="")
    add_person(t, cid)
    expect = {
        "review_rules": [{"rule_id": "FACT_DATA_INSUFFICIENT", "severity": "warning"}],
        "forbidden_rules": [
            "FACT_MISSING_WHEN", "FACT_MISSING_WHERE", "FACT_MISSING_WHO",
            "FACT_MISSING_WHAT", "FACT_MISSING_HOW", "FACT_MISSING_WHY", "FACT_MISSING_OBJECT",
        ],
        "case_score_min": 65,
        "case_score_max": 80,
    }
    write_case("facts", cid, t, expect)


# ===================== 质控 =====================

QC_INPUTS = {"agent_codes": [], "qc_rules": True, "meeting_id": None}


def qc_base(cid, mid="meet-1", title="讯问"):
    t = T()
    add_case(t, cid)
    add_meeting(t, cid, mid=mid, title=title, kind="讯问", status="ANALYZED",
                created_at="2026-01-06 10:00:00")
    return t


def c_qc_leading_question():
    cid = "A2026-060"
    t = qc_base(cid)
    add_utt(t, "meet-1", "utt-1", 0, "现在依法告知你的权利和义务，你可以如实回答。", 0)
    add_utt(t, "meet-1", "utt-2", 1, "2026年1月5日上午我在A市B区幸福路超市内盗窃了现金。", 3000)
    add_utt(t, "meet-1", "utt-3", 0, "你是不是偷了超市的手机？", 6000)
    expect = {
        "qc_alerts": [{"ruleId": "QC_LEADING_QUESTION", "utteranceId": "utt-3"}],
        "forbidden_qc_alerts": [
            "QC_RIGHT_NOT_NOTIFIED", "QC_COERCION_PROMISE", "QC_THREAT_LANGUAGE", "QC_REPEAT_QUESTION",
        ],
    }
    write_case("qc", cid, t, expect, inputs=dict(QC_INPUTS))


def c_qc_right_not_notified():
    cid = "A2026-061"
    t = qc_base(cid, title="案情讨论会")
    add_utt(t, "meet-1", "utt-1", 0, "今天先说一下案件进展。", 0)
    add_utt(t, "meet-1", "utt-2", 1, "好的，我们按计划继续侦查。", 3000)
    expect = {
        "qc_alerts": [{"ruleId": "QC_RIGHT_NOT_NOTIFIED"}],
        "forbidden_qc_alerts": [
            "QC_LEADING_QUESTION", "QC_COERCION_PROMISE", "QC_THREAT_LANGUAGE", "QC_REPEAT_QUESTION",
        ],
    }
    write_case("qc", cid, t, expect, inputs=dict(QC_INPUTS))


def c_qc_coercion_promise():
    cid = "A2026-062"
    t = qc_base(cid)
    add_utt(t, "meet-1", "utt-1", 0, "现在依法告知你的权利和义务。", 0)
    add_utt(t, "meet-1", "utt-2", 0, "只要你承认，我们就放你回家。", 3000)
    expect = {
        "qc_alerts": [{"ruleId": "QC_COERCION_PROMISE", "utteranceId": "utt-2"}],
        "forbidden_qc_alerts": [
            "QC_LEADING_QUESTION", "QC_RIGHT_NOT_NOTIFIED", "QC_THREAT_LANGUAGE", "QC_REPEAT_QUESTION",
        ],
    }
    write_case("qc", cid, t, expect, inputs=dict(QC_INPUTS))


def c_qc_threat():
    cid = "A2026-063"
    t = qc_base(cid)
    add_utt(t, "meet-1", "utt-1", 0, "现在依法告知你的权利和义务。", 0)
    add_utt(t, "meet-1", "utt-2", 0, "不老实就弄死你。", 3000)
    expect = {
        "qc_alerts": [{"ruleId": "QC_THREAT_LANGUAGE", "utteranceId": "utt-2"}],
        "forbidden_qc_alerts": [
            "QC_LEADING_QUESTION", "QC_RIGHT_NOT_NOTIFIED", "QC_COERCION_PROMISE", "QC_REPEAT_QUESTION",
        ],
    }
    write_case("qc", cid, t, expect, inputs=dict(QC_INPUTS))


def c_qc_repeat_question():
    cid = "A2026-064"
    t = qc_base(cid)
    add_utt(t, "meet-1", "utt-1", 0, "现在依法告知你的权利和义务。", 0)
    add_utt(t, "meet-1", "utt-2", 0, "你当天晚上在哪里？", 3000)
    add_utt(t, "meet-1", "utt-3", 1, "我在家里。", 6000)
    add_utt(t, "meet-1", "utt-4", 0, "你当天晚上在哪里？", 9000)
    expect = {
        "qc_alerts": [{"ruleId": "QC_REPEAT_QUESTION", "utteranceId": "utt-4"}],
        "forbidden_qc_alerts": [
            "QC_LEADING_QUESTION", "QC_RIGHT_NOT_NOTIFIED", "QC_COERCION_PROMISE", "QC_THREAT_LANGUAGE",
        ],
    }
    write_case("qc", cid, t, expect, inputs=dict(QC_INPUTS))


def c_qc_false_positive():
    cid = "A2026-065"
    t = qc_base(cid, title="讯问")
    add_utt(t, "meet-1", "utt-1", 0, "民警依法告知你的权利和义务，你有权保持沉默，也可以委托律师。", 0)
    add_utt(t, "meet-1", "utt-2", 0, "我们不会弄死你，也不会冤枉好人。", 3000)
    add_utt(t, "meet-1", "utt-3", 0, "你当时是不是在超市买东西？", 6000)
    add_utt(t, "meet-1", "utt-4", 1, "是的，我买了一瓶水。", 9000)
    expect = {
        "qc_alerts": [],
        "forbidden_qc_alerts": [
            "QC_LEADING_QUESTION", "QC_RIGHT_NOT_NOTIFIED", "QC_COERCION_PROMISE",
            "QC_THREAT_LANGUAGE", "QC_REPEAT_QUESTION",
        ],
    }
    write_case("qc", cid, t, expect, inputs=dict(QC_INPUTS))


def c_qc_meeting_filter():
    cid = "A2026-066"
    t = T()
    add_case(t, cid)
    add_meeting(t, cid, mid="m-1", title="讯问一", kind="讯问", status="ANALYZED",
                created_at="2026-01-06 10:00:00")
    add_meeting(t, cid, mid="m-2", title="讯问二", kind="讯问", status="ANALYZED",
                created_at="2026-01-06 12:00:00")
    add_utt(t, "m-1", "utt-1", 0, "现在依法告知你的权利和义务。", 0)
    add_utt(t, "m-1", "utt-2", 0, "你当天晚上在哪里？", 3000)
    add_utt(t, "m-2", "utt-3", 0, "不老实就弄死你。", 0)
    add_utt(t, "m-2", "utt-4", 0, "你当天晚上在哪里？", 3000)
    expect = {
        "qc_alerts": [],
        "forbidden_qc_alerts": ["QC_THREAT_LANGUAGE", "QC_RIGHT_NOT_NOTIFIED", "QC_REPEAT_QUESTION"],
    }
    write_case("qc", cid, t, expect,
               inputs={"agent_codes": [], "qc_rules": True, "meeting_id": "m-1"})


# ===================== 提案 =====================

def c_proposal_pending():
    cid = "A2026-070"
    t = T()
    add_case(t, cid)
    add_evidence(t, cid, eid="ev-1", code="E-001", status="EXTRACTED")
    add_proposal(t, cid, "prop-1", "evidence_transition",
                 json.dumps({"id": "ev-1", "to": "SEALED"}, separators=(",", ":")),
                 "pending", created_at="2026-01-06 09:00:00", decided_at="", result="")
    expect = {
        "proposal_expectations": [{
            "id": "prop-1", "status": "pending", "tool": "evidence_transition",
            "case_id": cid, "args_contains": '"to":"SEALED"',
        }],
        "proposal_invariants": True,
    }
    write_case("proposal", cid, t, expect)


def c_proposal_approved():
    cid = "A2026-071"
    t = T()
    add_case(t, cid)
    add_proposal(t, cid, "prop-2", "case_transition",
                 json.dumps({"id": cid, "to": "TRANSFERRED"}, separators=(",", ":")),
                 "approved", created_at="2026-01-06 09:00:00",
                 decided_at="2026-01-06 09:05:00", result="已更新案件状态")
    expect = {
        "proposal_expectations": [{
            "id": "prop-2", "status": "approved", "tool": "case_transition",
            "case_id": cid, "result_contains": "已更新案件状态",
        }],
        "proposal_invariants": True,
    }
    write_case("proposal", cid, t, expect)


def c_proposal_rejected():
    cid = "A2026-072"
    t = T()
    add_case(t, cid)
    add_deadline(t, cid)
    add_proposal(t, cid, "prop-3", "complete_deadline",
                 json.dumps({"id": "dl-1"}, separators=(",", ":")),
                 "rejected", created_at="2026-01-06 09:00:00",
                 decided_at="2026-01-06 09:10:00", result="用户拒绝执行")
    expect = {
        "proposal_expectations": [{
            "id": "prop-3", "status": "rejected", "tool": "complete_deadline",
            "case_id": cid, "result_contains": "拒绝",
        }],
        "proposal_invariants": True,
    }
    write_case("proposal", cid, t, expect)


def main():
    if os.path.isdir(ROOT):
        shutil.rmtree(ROOT)
    os.makedirs(ROOT, exist_ok=True)

    cases = [
        c_proc_clean, c_proc_missing_case_no, c_proc_moved_no_opinion,
        c_proc_noprose_no_basis, c_proc_measure_no_deadline,
        c_evid_missing_hash, c_evid_transfer_unsealed, c_evid_duplicate_missing_desc,
        c_evid_clean_sealed,
        c_deadline_overdue, c_deadline_done_no_basis, c_deadline_duplicate_node,
        c_deadline_invalid_due,
        c_doc_missing_filing_decision, c_doc_missing_evidence_catalog,
        c_doc_content_empty_title_mismatch, c_doc_unsigned_delivered,
        c_cons_action_no_owner, c_cons_action_no_due, c_cons_role_no_suspect,
        c_cons_minutes_missing, c_cons_date_before_incident,
        c_facts_missing_why_object, c_facts_missing_when_where, c_facts_data_insufficient,
        c_qc_leading_question, c_qc_right_not_notified, c_qc_coercion_promise,
        c_qc_threat, c_qc_repeat_question, c_qc_false_positive, c_qc_meeting_filter,
        c_proposal_pending, c_proposal_approved, c_proposal_rejected,
    ]
    for fn in cases:
        fn()
    count = sum(1 for _, _, files in os.walk(ROOT) if "fixture.json" in files)
    print("generated %d golden cases under %s" % (count, ROOT))


if __name__ == "__main__":
    main()

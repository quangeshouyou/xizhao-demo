#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""equip_catalog.py - 警用装备类别/协议/动作能力白名单目录（纯标准库）。
输入 JSON（--json 或 stdin，可省略）：
  {}                         列出全部类别
  {"category":"drone"}       查看单类别
  {"find_action":"takeoff"}  查找支持某动作的类别
  {"check":{"category":"drone","action":"takeoff"}}  校验类别是否允许动作
输出：{ok, count, categories:[{id,label,group,description,protocols,actions:[{id,label}]}], drivers, ...}
"""
import json
import sys

# 与犀照后端 xz_equip.c 保持一致的 21 类装备目录
CATEGORIES = [
    ("pda", "移动警务终端/警务通/PDA", "移动终端", "移动警务终端、背夹：信号扫描、证件识别、扫码、打印、位置上报、紧急求助",
     "http,android,ble,nfc,usb,sim,queue", "signal_scan,identify_card,scan_qr,print_ticket,report_location,panic,locate"),
    ("bodycam", "5G/4G智能执法记录仪", "单兵视音频", "实时图传、录像、拍照、定位、SOS 确认、车牌/人脸抓拍（GA/T 947/1987、GB/T 28181、GA/T 1400 网关）",
     "http,rtsp,gb28181,gat1400,sim,queue", "record_start,record_stop,snapshot,live_stream,locate,sos_ack"),
    ("ptz_ball", "4G/5G移动布控球", "移动监控", "云台控制、变焦、录像、抓拍、车牌/人脸布控（RTSP/ONVIF/GB28181/SIP）",
     "http,rtsp,gb28181,onvif,sim,queue", "ptz_move,zoom,snapshot,record_start,record_stop,locate,track_plate,track_face"),
    ("drone", "警用无人机", "空中装备", "起飞、降落、返航、悬停、航点、云台、热成像、喊话、图传（SDK/RTMP/GB28181）",
     "http,rtsp,gb28181,sdk,sim,queue", "takeoff,land,rth,hover,goto,gimbal,snapshot,record_start,record_stop,thermal_scan,megaphone,locate"),
    ("robot_dog", "警用机器狗", "地面机器人", "站立、行进、巡逻、拍照、录像、定位",
     "http,sdk,sim,queue", "stand,lie,forward,back,left,right,patrol,snapshot,record_start,record_stop,stop,locate"),
    ("robot_boat", "智能感知艇/无人船", "水域装备", "下水、航点巡航、声呐扫描、拍照、返航",
     "http,sdk,sim,queue", "launch,navigate,return,snapshot,sonar_scan,stop,locate"),
    ("life_detector", "雷达/音视频生命探测仪", "搜救探测", "穿墙/多目标生命探测、二维定位、音视频探头（WiFi/USB/SDK）",
     "http,wifi,usb,sdk,sim,queue", "scan,locate,snapshot,stop"),
    ("thermal", "红外热成像仪", "搜救探测", "热成像、热点追踪、拍照、录像",
     "http,rtsp,sdk,sim,queue", "snapshot,thermal_scan,record_start,record_stop,stop,locate"),
    ("ar_glasses", "警用AR眼镜/智能头盔", "单兵智能", "第一视角、人脸车牌识别、地图/指令投射、协作分发",
     "http,sdk,android,sim,queue", "display_push,snapshot,identify_person,locate,record_start"),
    ("e_anklet", "电子脚环", "管控装备", "实时定位、电子围栏、报警确认、震动提醒（BLE/UWB/北斗）",
     "http,ble,uwb,sim,queue", "locate,fence_set,alarm_ack,buzz"),
    ("beacon", "蓝牙肩灯/信标", "单兵定位", "信标广播、闪烁、求救、定位",
     "http,ble,sim,queue", "beacon_on,beacon_off,locate,flash,sos"),
    ("pdt_radio", "PDT数字集群/公网PoC对讲机", "通信装备", "对讲、短消息、定位、紧急呼叫（PDT 350M/PoC/SDK）",
     "http,ble,sdk,sim,queue", "ptt_on,ptt_off,locate,message_send,sos"),
    ("vehicle", "智能警车/车载终端", "车辆装备", "定位、警灯警报、车载图传、录像、OBD 读取",
     "http,rtsp,gb28181,sim,queue", "locate,siren,record_start,live_stream,obd_read"),
    ("mobile_command", "移动指挥车/单兵图传", "通信装备", "图传、录像、定位、语音广播",
     "http,rtsp,gb28181,sim,queue", "live_stream,record_start,locate,broadcast"),
    ("ims_detector", "毒品/爆炸物检测仪", "检测装备", "痕量采样检测、结果获取（IMS/拉曼）",
     "http,usb,ble,sim,queue", "sample_scan,result_get,locate"),
    ("alcohol_tester", "酒精检测仪", "检测装备", "呼气检测、结果获取",
     "http,ble,usb,sim,queue", "test,result_get,locate"),
    ("id_reader", "身份证阅读器/指纹采集", "信息采集", "身份证读取、指纹采集、人像采集",
     "http,usb,nfc,pcsc,sim,queue", "read_id,fingerprint,portrait"),
    ("phone_forensics", "手机取证/电子数据设备", "取证装备", "手机数据提取、分析与导出",
     "http,usb,sdk,sim,queue", "analyze,export"),
    ("uwb_anchor", "UWB/室内定位基站", "定位基础设施", "UWB 测距、锚点校准、信标",
     "http,uwb,ble,sim,queue", "locate,calibrate,beacon"),
    ("gateway", "视图库/接处警/情指行平台网关", "平台对接", "警情同步、视图推送、报警拉取",
     "http,rest,sim,queue", "sync_case,push_view,pull_alarm"),
    ("custom", "自定义设备", "其他", "自定义能力清单（capabilities 字段）",
     "http,sim,queue", "ping,status,locate,stop"),
]

DRIVERS = {
    "sim": "内置虚拟仿真（响应带 simulated:true，仅演示/测试）",
    "http": "HTTP 直连转发：POST {endpoint}/command，同步返回结果与遥测",
    "https": "HTTPS 直连转发（同 http）",
    "tcp": "TCP 行协议直连：连接 host:port，发送一行 JSON 指令并读取响应",
    "rtsp": "RTSP 流：支持 stream_probe 真实探测（OPTIONS/DESCRIBE 解析 SDP 轨道）",
    "queue": "离线指令队列：设备拉取 /equip/commands 并 /equip/ack 回执（GB28181/ONVIF/PDT/BLE/USB/SDK 等网关）",
}

ACTION_LABELS = {
    "takeoff": "起飞", "land": "降落", "rth": "返航", "hover": "悬停", "goto": "飞往/前往", "gimbal": "云台调节",
    "snapshot": "抓拍", "record_start": "开始录像", "record_stop": "停止录像", "thermal_scan": "热成像扫描",
    "megaphone": "喊话", "locate": "定位", "stand": "站立", "lie": "趴下", "forward": "前进", "back": "后退",
    "left": "左转", "right": "右转", "patrol": "巡逻", "stop": "停止", "launch": "下水", "navigate": "航行",
    "return": "返航", "sonar_scan": "声呐扫描", "scan": "生命探测扫描", "display_push": "推送显示",
    "identify_person": "人员识别", "fence_set": "设置电子围栏", "alarm_ack": "确认报警", "buzz": "震动提醒",
    "beacon_on": "开启信标", "beacon_off": "关闭信标", "flash": "闪烁", "sos": "紧急求助", "ptt_on": "发起对讲",
    "ptt_off": "结束对讲", "message_send": "发送短消息", "siren": "警灯警报", "obd_read": "读取OBD",
    "live_stream": "实时图传", "broadcast": "语音广播", "sample_scan": "采样检测", "result_get": "读取结果",
    "test": "检测", "read_id": "读取身份证", "fingerprint": "采集指纹", "portrait": "采集人像", "analyze": "数据提取分析",
    "export": "导出", "calibrate": "锚点校准", "beacon": "信标", "sync_case": "同步案件", "push_view": "推送视图",
    "pull_alarm": "拉取警情", "ptz_move": "云台转动", "zoom": "变焦", "track_plate": "车牌布控", "track_face": "人脸布控",
    "signal_scan": "无线信号扫描", "identify_card": "读取证件", "scan_qr": "扫码", "print_ticket": "打印凭条",
    "report_location": "上报位置", "panic": "一键告警", "sos_ack": "SOS确认", "ping": "连通性", "status": "状态查询",
    "stream_probe": "RTSP流探测",
}

CAT_BY_ID = {c[0]: c for c in CATEGORIES}


def build_category(c):
    return {
        "id": c[0], "label": c[1], "group": c[2], "description": c[3],
        "protocols": c[4].split(","),
        "actions": [{"id": a, "label": ACTION_LABELS.get(a, a)} for a in c[5].split(",")],
    }


def category_actions(cat_id):
    c = CAT_BY_ID.get(cat_id)
    if not c:
        return []
    return c[5].split(",")


def check_action(cat_id, action, extra_capabilities=None):
    """通用动作 ping/status/stream_probe 任意类别允许；其他需在类别或设备额外能力中。"""
    if not cat_id or not action:
        return False, "缺少 category/action"
    if action in ("ping", "status", "stream_probe"):
        return True, "通用动作"
    c = CAT_BY_ID.get(cat_id)
    if not c:
        return False, "未知装备类别：%s" % cat_id
    if action in category_actions(cat_id):
        return True, "类别能力"
    if extra_capabilities and action in [x.strip() for x in str(extra_capabilities).split(",") if x.strip()]:
        return True, "设备额外能力"
    return False, "动作 %s 不在类别 %s 能力白名单（允许：%s）" % (action, cat_id, c[5])


def main():
    argv = sys.argv[1:]
    raw = None
    if "--json" in argv:
        i = argv.index("--json")
        raw = argv[i + 1] if i + 1 < len(argv) else "{}"
    elif argv:
        raw = argv[0]
    if raw is None:
        raw = sys.stdin.read() or "{}"
    try:
        req = json.loads(raw) if raw.strip() else {}
    except Exception as e:
        print(json.dumps({"ok": False, "code": "BAD_JSON", "message": "输入不是合法 JSON: %s" % e}, ensure_ascii=False))
        return 1
    if not isinstance(req, dict):
        print(json.dumps({"ok": False, "code": "BAD_REQUEST", "message": "输入需为 JSON 对象"}, ensure_ascii=False))
        return 1
    if "check" in req:
        chk = req["check"] if isinstance(req["check"], dict) else {}
        cat = str(chk.get("category", ""))
        act = str(chk.get("action", ""))
        ok, reason = check_action(cat, act, chk.get("capabilities"))
        print(json.dumps({"ok": True, "tool": "equip_catalog", "allowed": ok, "reason": reason, "category": cat, "action": act}, ensure_ascii=False))
        return 0
    cats = [build_category(c) for c in CATEGORIES]
    out = {"ok": True, "tool": "equip_catalog", "count": len(cats), "drivers": DRIVERS,
           "note": "装备类别来自公开警用采购/装备资料整理；真实设备接入请按其 SDK/标准（GB/T 28181、GA/T 1400、GA/T 947、GA/T 1987 等）或 HTTP/TCP/队列网关对接。"}
    if "category" in req:
        cid = str(req["category"])
        out["categories"] = [x for x in cats if x["id"] == cid]
        if not out["categories"]:
            print(json.dumps({"ok": False, "code": "NOT_FOUND", "message": "未知装备类别：%s" % cid}, ensure_ascii=False))
            return 1
        out["count"] = 1
    elif "find_action" in req:
        act = str(req["find_action"])
        hit = [x for x in cats if act in [a["id"] for a in x["actions"]]]
        out["categories"] = hit
        out["count"] = len(hit)
    else:
        out["categories"] = cats
    print(json.dumps(out, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    sys.exit(main())

# -*- coding: utf-8 -*-
"""通过 WebView2 CDP（9223）驱动真实界面，验证自动制图并截图。
用法: python scripts/cdp_plan_smoke.py
"""
import json, time, base64, sys, urllib.request
import websocket

CDP = "http://127.0.0.1:9223"

def targets():
    with urllib.request.urlopen(CDP + "/json", timeout=5) as r:
        return json.load(r)

class CDPClient:
    def __init__(self, ws_url):
        self.ws = websocket.create_connection(ws_url, timeout=20)
        self.mid = 0
        self.events = []

    def call(self, method, params=None, timeout=30):
        self.mid += 1
        mid = self.mid
        self.ws.send(json.dumps({"id": mid, "method": method, "params": params or {}}))
        self.ws.settimeout(timeout)
        while True:
            msg = json.loads(self.ws.recv())
            if msg.get("id") == mid:
                if "error" in msg:
                    raise RuntimeError(f"{method} error: {msg['error']}")
                return msg.get("result", {})
            self.events.append(msg)

    def eval(self, expr, await_promise=False):
        r = self.call("Runtime.evaluate", {
            "expression": expr, "returnByValue": True,
            "awaitPromise": await_promise, "userGesture": True
        })
        if "exceptionDetails" in r:
            raise RuntimeError("JS异常: " + json.dumps(r["exceptionDetails"], ensure_ascii=False)[:500])
        return r.get("result", {}).get("value")

    def shot(self, path):
        r = self.call("Page.captureScreenshot", {"format": "png"})
        with open(path, "wb") as f:
            f.write(base64.b64decode(r["data"]))
        print("截图已保存:", path)

def wait_until(js, timeout=20, desc=""):
    t0 = time.time()
    while time.time() - t0 < timeout:
        try:
            if js():
                return True
        except Exception as e:
            pass
        time.sleep(0.4)
    print("等待超时:", desc)
    return False

def main():
    ts = targets()
    if not ts:
        print("未发现页面目标"); return 1
    page = ts[0]
    print("目标:", page["title"], page["url"])
    c = CDPClient(page["webSocketDebuggerUrl"])
    c.call("Runtime.enable")
    c.call("Log.enable")
    c.call("Page.enable")
    # 忽略缓存重载，确保运行最新 scene3d.js
    c.call("Page.reload", {"ignoreCache": True})
    time.sleep(3)

    # 基础状态
    print("页面版本:", c.eval("document.querySelector('script[src*=scene3d]').src"))
    print("plan 接口:", c.eval("!!(window.__XZScene3D && window.__XZScene3D.plan && window.__XZScene3D.plan.compute)"))
    print("plan 覆盖层存在:", c.eval("!!document.getElementById('planLayer')"))

    # 打开现场3D
    c.eval("document.getElementById('btnScene3DTop').click(); true")
    time.sleep(1.5)
    cases = c.eval("Array.from(document.querySelectorAll('#s3Case option')).map(o=>[o.value,o.textContent])")
    print("案件选项:", cases)
    assert cases and len(cases) > 0, "无案件选项"

    # 选第一个有值的案件
    cid = None
    for v, t in cases:
        if v:
            cid = v; break
    assert cid, "没有可用案件"
    c.eval("(function(){var s=document.getElementById('s3Case');s.value=%s;s.dispatchEvent(new Event('change'));return true;})()" % json.dumps(cid))
    wait_until(lambda: len(c.eval("Array.from(document.querySelectorAll('#s3Model option')).map(o=>o.value).filter(Boolean)")) > 0,
               15, "模型选项加载")
    models = c.eval("Array.from(document.querySelectorAll('#s3Model option')).map(o=>[o.value,o.textContent])")
    print("模型选项:", models)
    pref = sys.argv[1] if len(sys.argv) > 1 else ""
    mid = None
    if pref:
        mid = next((v for v, t in models if v and pref in t), None)
    mid = mid or next((v for v, t in models if v), None)
    assert mid, "没有可用模型"
    c.eval("(function(){var s=document.getElementById('s3Model');s.value=%s;s.dispatchEvent(new Event('change'));return true;})()" % json.dumps(mid))
    # 等模型加载完成（hint 中出现“渲染”）
    ok = wait_until(lambda: ("渲染" in (c.eval("(document.querySelector('#scene3dLayer .s3-hint')||{}).textContent||''") or "")), 40, "模型加载")
    print("模型加载:", ok, "|", c.eval("(document.querySelector('#scene3dLayer .s3-hint')||{}).textContent"))
    if not ok:
        return 2

    # 打开自动制图
    c.eval("document.getElementById('s3PlanBtn').click(); true")
    time.sleep(2)
    vis = c.eval("document.getElementById('planLayer').classList.contains('show')")
    stat = c.eval("(document.getElementById('planStat')||{}).textContent")
    err = c.eval("(document.getElementById('planStatus')||{}).textContent")
    print("制图覆盖层:", vis, "| 状态:", repr(err), "| 统计:", stat)
    c.shot(r"E:\yixiang\c_app\plan_floor.png")

    # 环境热力图
    c.eval("(function(){var b=document.querySelector('#planTabs button[data-mode=heat]');b.click();return true;})()")
    time.sleep(1.2)
    print("热力图统计:", c.eval("(document.getElementById('planStat')||{}).textContent"))
    c.shot(r"E:\yixiang\c_app\plan_heat.png")

    # 区域示意图 + 旋转
    c.eval("(function(){var b=document.querySelector('#planTabs button[data-mode=schematic]');b.click();document.getElementById('planRotate').click();return true;})()")
    time.sleep(1.2)
    print("示意图统计:", c.eval("(document.getElementById('planStat')||{}).textContent"))
    c.shot(r"E:\yixiang\c_app\plan_schematic.png")

    # 画布像素检查：非空白
    px = c.eval("""(function(){
      var cv=document.getElementById('planCanvas');
      var g=cv.getContext('2d');
      var d=g.getImageData(0,0,cv.width,cv.height).data;
      var nonwhite=0, total=(cv.width*cv.height)|0;
      for(var i=0;i<d.length;i+=4*97){ if(d[i+3]>0 && (d[i]<250||d[i+1]<250||d[i+2]<250)) nonwhite++; }
      return {w:cv.width,h:cv.height,nonwhite:nonwhite,sampled:Math.ceil(d.length/(4*97))};
    })()""")
    print("画布采样:", px)

    # 错误收集
    errs = [e for e in c.events if e.get("method") in ("Runtime.exceptionThrown", "Log.entryAdded")]
    if errs:
        print("浏览器错误事件:", json.dumps(errs[:5], ensure_ascii=False)[:1200])
    else:
        print("无浏览器错误事件")

    c.eval("document.getElementById('planClose').click(); true")
    time.sleep(0.5)
    print("关闭后覆盖层:", c.eval("document.getElementById('planLayer').classList.contains('show')"))
    return 0

if __name__ == "__main__":
    sys.exit(main())

# -*- coding: utf-8 -*-
"""验证现场3D全屏与摄像头手势控制（WebView2 CDP 9223）。"""
import json, time, base64, sys, urllib.request
import websocket

CDP = "http://127.0.0.1:9223"

def targets():
    with urllib.request.urlopen(CDP + "/json", timeout=5) as r:
        return json.load(r)

class C:
    def __init__(self, url):
        self.ws = websocket.create_connection(url, timeout=30)
        self.mid = 0
        self.events = []
    def call(self, method, params=None, timeout=60):
        self.mid += 1
        mid = self.mid
        self.ws.send(json.dumps({"id": mid, "method": method, "params": params or {}}))
        self.ws.settimeout(timeout)
        while True:
            msg = json.loads(self.ws.recv())
            if msg.get("id") == mid:
                if "error" in msg:
                    raise RuntimeError(f"{method}: {msg['error']}")
                return msg.get("result", {})
            self.events.append(msg)
    def eval(self, expr, await_promise=False, timeout=60):
        r = self.call("Runtime.evaluate", {"expression": expr, "returnByValue": True,
                                           "awaitPromise": await_promise, "userGesture": True}, timeout)
        if "exceptionDetails" in r:
            raise RuntimeError("JS: " + json.dumps(r["exceptionDetails"], ensure_ascii=False)[:400])
        return r.get("result", {}).get("value")
    def shot(self, path):
        r = self.call("Page.captureScreenshot", {"format": "png"})
        open(path, "wb").write(base64.b64decode(r["data"]))
        print("截图:", path)

def wait(js, timeout=25, desc=""):
    t0 = time.time()
    while time.time() - t0 < timeout:
        try:
            if js(): return True
        except Exception:
            pass
        time.sleep(0.4)
    print("超时:", desc)
    return False

def main():
    ts = targets()
    c = C(ts[0]["webSocketDebuggerUrl"])
    c.call("Runtime.enable"); c.call("Log.enable"); c.call("Page.enable")
    c.call("Page.reload", {"ignoreCache": True}); time.sleep(3)
    print("版本:", c.eval("document.querySelector('script[src*=scene3d]').src"))
    print("接口:", c.eval("Object.keys(window.__XZScene3D||{})"))

    # 打开 3D 页并加载模型
    c.eval("document.getElementById('btnScene3DTop').click(); true"); time.sleep(1.2)
    cases = c.eval("Array.from(document.querySelectorAll('#s3Case option')).map(o=>o.value).filter(Boolean)")
    c.eval("(function(){var s=document.getElementById('s3Case');s.value=%s;s.dispatchEvent(new Event('change'));return true;})()" % json.dumps(cases[0]))
    wait(lambda: len(c.eval("Array.from(document.querySelectorAll('#s3Model option')).map(o=>o.value).filter(Boolean)")) > 0, 15)
    models = c.eval("Array.from(document.querySelectorAll('#s3Model option')).map(o=>[o.value,o.textContent])")
    mid = next((v for v, t in models if v and '模型2' in t), None) or next(v for v, t in models if v)
    c.eval("(function(){var s=document.getElementById('s3Model');s.value=%s;s.dispatchEvent(new Event('change'));return true;})()" % json.dumps(mid))
    ok = wait(lambda: "渲染" in (c.eval("(document.querySelector('#scene3dLayer .s3-hint')||{}).textContent||'") or ""), 45, "模型加载")
    print("模型加载:", ok)

    # 1) 全屏
    before = c.eval("(function(){var c=document.querySelector('#scene3dLayer .scene3d-card').getBoundingClientRect();return [c.width,c.height,innerWidth,innerHeight];})()")
    c.eval("document.getElementById('s3Full').click(); true"); time.sleep(0.8)
    state = c.eval("(function(){var l=document.getElementById('scene3dLayer');var c=l.querySelector('.scene3d-card').getBoundingClientRect();return {cls:l.classList.contains('fullscreen'),w:c.width,h:c.height,vw:innerWidth,vh:innerHeight,btn:document.getElementById('s3Full').textContent};})()")
    print("全屏前:", before, "→ 全屏后:", state)
    print("全屏判定:", state["cls"] and abs(state["w"] - state["vw"]) < 4 and abs(state["h"] - state["vh"]) < 4)
    c.shot(r"E:\yixiang\c_app\s3_fullscreen.png")
    c.eval("document.getElementById('s3Full').click(); true"); time.sleep(0.6)
    print("退出全屏:", c.eval("document.getElementById('scene3dLayer').classList.contains('fullscreen')"))

    # 2) 手势模型自检（无需摄像头）
    st = c.eval("window.__XZScene3D.gesture.selfTest()", await_promise=True, timeout=90)
    print("手势离线模型自检:", st)
    c.shot(r"E:\yixiang\c_app\s3_before_gesture.png")

    # 3) 启动摄像头手势
    c.eval("document.getElementById('s3Gesture').click(); true")
    wait(lambda: c.eval("(document.getElementById('s3GestureState')||{}).textContent") not in ("", "初始化中…", "加载手势模型…"), 40, "手势启动")
    st2 = {
        "state": c.eval("(document.getElementById('s3GestureState')||{}).textContent"),
        "status": c.eval("(document.getElementById('s3GestureStatus')||{}).textContent"),
        "hint": c.eval("(document.getElementById('s3GestureHint')||{}).textContent"),
        "videoReady": c.eval("(function(){var v=document.getElementById('s3GestureVideo');return !!(v&&v.videoWidth>0);})()"),
        "panel": c.eval("document.getElementById('s3GesturePanel').classList.contains('show')")
    }
    print("手势面板:", json.dumps(st2, ensure_ascii=False))
    time.sleep(2)
    print("2秒后状态:", c.eval("(document.getElementById('s3GestureState')||{}).textContent"),
          "| 提示:", c.eval("(document.getElementById('s3GestureHint')||{}).textContent"))
    c.shot(r"E:\yixiang\c_app\s3_gesture.png")

    # 4) 停止并确认摄像头释放
    c.eval("document.getElementById('s3GestureToggle').click(); true"); time.sleep(0.8)
    print("停止后视频:", c.eval("(function(){var v=document.getElementById('s3GestureVideo');return !!(v&&v.videoWidth>0);})()"),
          "| 面板:", c.eval("document.getElementById('s3GesturePanel').classList.contains('show')"))

    errs = [e for e in c.events if e.get("method") == "Runtime.exceptionThrown"]
    print("JS异常数:", len(errs))
    if errs:
        print(json.dumps(errs[:3], ensure_ascii=False)[:800])
    return 0

if __name__ == "__main__":
    sys.exit(main())

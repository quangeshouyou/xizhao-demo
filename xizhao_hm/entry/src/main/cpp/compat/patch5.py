# -*- coding: utf-8 -*-
"""patch5：Web 桥接入 http_bridge、xizhao_actions 增加 LoginTry / Web* 声明、Index.ets 处理 kind 5-7。"""
import os
D = os.path.dirname(os.path.abspath(__file__))

# 1) http_bridge.c 增加 XizhaoWebCall
p = os.path.join(D, 'http_bridge.c')
s = open(p, encoding='utf-8').read()
if 'XizhaoWebCall' not in s:
    s += r'''

/* 网页自动化：kind 5 = 导航(url=a) 6 = 执行JS(body=b) 7 = CDP(method=a, params=b) */
int XizhaoWebCall(int kind, const char* a, const char* b, char** out) {
    BridgeJob* j = (BridgeJob*)calloc(1, sizeof(BridgeJob));
    if (!j) return -1;
    j->kind = kind;
    if (kind == 5) j->url = strdup(a ? a : "");
    else if (kind == 7) { j->method = strdup(a ? a : ""); j->body = strdup(b ? b : "{}"); }
    else { j->body = strdup(b ? b : ""); }
    submit_and_wait(j);
    int ok = (j->status == 1);
    if (out) { *out = j->resp_body; j->resp_body = NULL; }
    free_job(j);
    return ok ? 1 : 0;
}
'''
    open(p, 'w', encoding='utf-8').write(s)

# 2) xizhao_actions.c 增加 LoginTry 与 Web* 声明
p = r'E:/yixiang/c_app/xizhao_actions.c'
s = open(p, encoding='utf-8').read()
if 'static int LoginTry' not in s:
    add = r'''
extern int WebNavUtf8(const char* url);
extern int WebEvalJs(const char* js);
extern int WebCdp(const char* method, const char* paramsJson);

static int LoginTry(const char* account, const char* password) {
    static struct { char k[64]; int fails; } tab[16];
    static volatile LONG lock = 0;
    const char* key = (account && account[0]) ? account : "local";
    int slot = -1;
    while (InterlockedCompareExchange(&lock, 1, 0) != 0) Sleep(1);
    for (int i = 0; i < 16; i++) {
        if (tab[i].k[0] && strcmp(tab[i].k, key) == 0) { slot = i; break; }
    }
    if (slot < 0) {
        for (int i = 0; i < 16; i++) {
            if (!tab[i].k[0]) { slot = i; break; }
        }
        if (slot < 0) slot = 0;
    }
    int fails = tab[slot].fails;
    if (fails >= 5) {
        int exp = fails - 5;
        if (exp > 3) exp = 3;
        InterlockedExchange(&lock, 0);
        Sleep((DWORD)(1000 << exp));
        while (InterlockedCompareExchange(&lock, 1, 0) != 0) Sleep(1);
    }
    int ok = VerifyLogin(account ? account : "", password ? password : "");
    if (ok) {
        tab[slot].fails = 0;
        tab[slot].k[0] = 0;
    } else {
        if (!tab[slot].k[0]) _snprintf(tab[slot].k, sizeof(tab[slot].k), "%s", key);
        tab[slot].fails = fails + 1;
    }
    InterlockedExchange(&lock, 0);
    return ok;
}
'''
    anchor = 'static char g_user[64] = "admin";'
    s = s.replace(anchor, add + '\n' + anchor, 1)
    open(p, 'w', encoding='utf-8').write(s)

# 3) CMakeLists 增加 web_bridge.c
p = r'E:/yixiang/xizhao_hm/entry/src/main/cpp/CMakeLists.txt'
s = open(p, encoding='utf-8').read()
if 'web_bridge.c' not in s:
    s = s.replace('${COMPAT}/hm_main.c', '${COMPAT}/hm_main.c ${COMPAT}/web_bridge.c')
    open(p, 'w', encoding='utf-8').write(s)

# 4) Index.ets 处理 kind 5/6/7
p = r'E:/yixiang/xizhao_hm/entry/src/main/ets/pages/Index.ets'
s = open(p, encoding='utf-8').read()
if 'handleCdp' not in s:
    s = s.replace('''interface BridgeJob {''', '''interface CdpParams {
  x?: number;
  y?: number;
  type?: string;
  text?: string;
  key?: string;
  code?: string;
}

interface BridgeJob {''')
    s = s.replace('''      } else if (job.kind === 4) {
        this.handleWsClose(job);
      }''', '''      } else if (job.kind === 4) {
        this.handleWsClose(job);
      } else if (job.kind === 5) {
        this.controller.loadUrl(job.url ?? '');
        xizhao.completeJob(job.id, 1, '', '', 0, '');
      } else if (job.kind === 6) {
        this.controller.runJavaScript(job.body ?? '').then((res: string) => {
          const r: string = typeof res === 'string' ? res as string : '';
          xizhao.completeJob(job.id, 1, '', r, r.length, '');
        }).catch((err: Object) => {
          xizhao.completeJob(job.id, 0, '', '', 0, JSON.stringify(err));
        });
      } else if (job.kind === 7) {
        this.handleCdp(job);
      }''')
    s = s.replace('''  private handleWsClose(job: BridgeJob): void {''', '''  private runJsForJob(job: BridgeJob, js: string): void {
    this.controller.runJavaScript(js).then((res: string) => {
      const r: string = typeof res === 'string' ? res as string : '';
      xizhao.completeJob(job.id, 1, '', r, r.length, '');
    }).catch((err: Object) => {
      xizhao.completeJob(job.id, 0, '', '', 0, JSON.stringify(err));
    });
  }

  private handleCdp(job: BridgeJob): void {
    const method: string = job.method ?? '';
    let p: CdpParams = {};
    try {
      p = JSON.parse(job.body ?? '{}') as CdpParams;
    } catch (e) {
    }
    if (method === 'Input.dispatchMouseEvent') {
      const x: number = p.x ?? 0;
      const y: number = p.y ?? 0;
      const ty: string = p.type ?? 'mousePressed';
      let body = '';
      if (ty === 'mouseReleased') {
        body = "el.dispatchEvent(new MouseEvent('mouseup',o));el.click();return 'click';";
      } else if (ty === 'mouseMoved') {
        body = "el.dispatchEvent(new MouseEvent('mousemove',o));return 'move';";
      } else {
        body = "el.dispatchEvent(new MouseEvent('mousedown',o));return 'down';";
      }
      const js = '(function(){var el=document.elementFromPoint(' + x + ',' + y + ');if(!el)return "noel";' +
        'var o={bubbles:true,cancelable:true,clientX:' + x + ',clientY:' + y + ',button:0,view:window};' +
        body + '})()';
      this.runJsForJob(job, js);
    } else if (method === 'Input.insertText') {
      const text: string = p.text ?? '';
      const js = '(function(){var el=document.activeElement;if(!el)return "noel";' +
        'if("value" in el){el.value=(el.value||"")+' + JSON.stringify(text) + ';}else{el.textContent=(el.textContent||"")+' +
        JSON.stringify(text) + ';}' +
        'el.dispatchEvent(new Event("input",{bubbles:true}));return "ok";})()';
      this.runJsForJob(job, js);
    } else if (method === 'Input.dispatchKeyEvent') {
      const ty: string = p.type ?? 'keyDown';
      const key: string = p.key ?? '';
      const code: string = p.code ?? '';
      const text: string = p.text ?? '';
      const js = '(function(){var el=document.activeElement||document.body;' +
        'var o={bubbles:true,cancelable:true,key:' + JSON.stringify(key) + ',code:' + JSON.stringify(code) + ',text:' + JSON.stringify(text) + '};' +
        'el.dispatchEvent(new KeyboardEvent(' + JSON.stringify(ty === 'keyUp' ? 'keyup' : 'keydown') + ',o));return "ok";})()';
      this.runJsForJob(job, js);
    } else {
      xizhao.completeJob(job.id, 0, '', '', 0, 'unsupported cdp: ' + method);
    }
  }

  private handleWsClose(job: BridgeJob): void {''')
    open(p, 'w', encoding='utf-8').write(s)
print('patch5 ok')

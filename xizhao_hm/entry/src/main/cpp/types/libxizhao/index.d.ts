/** 异步启动本地后端（工作线程执行），返回 Promise 携带返回码（0=成功） */
export const startBackend: (dataDir: string) => Promise<number>;
export const stopBackend: () => number;
export const backendVersion: () => string;
export const pollJob: () => string | undefined;
export const completeJob: (id: number, status: number, headers: string, body: string, bodyLen: number, err: string) => void;
export const wsEvent: (id: number, type: number, data: string, len: number) => void;

/** 入队一条宿主命令（制表符分隔 id / cmd / a1 / a2），立即返回；结果由工作线程异步产出 */
export const postHostMessage: (msg: string) => void;
/** 取出下一条已完成的宿主命令 id；无结果时返回 undefined（随后用 takeHostResultBody 取回正文） */
export const pollHostResultId: () => string | undefined;
/** 取回最近一次 pollHostResultId 对应结果的正文（最多 4MB） */
export const takeHostResultBody: () => string;
/** 取出 C 层宿主桥（Omni/助手/HTTP）待执行的 host.* 请求：JSON {"id":number,"action":string,"args":string}；无请求返回 undefined */
export const pollHostCall: () => string | undefined;
/** 回填 C 层宿主桥请求的执行结果（HostBridge.handleAction 产出的 JSON 信封） */
export const completeHostCall: (id: number, payload: string) => void;
/** 读取本机同步令牌（等价于桌面端 XzGetSyncToken） */
export const getSyncToken: () => string;
/** 当前登录会话（auth.me JSON；未登录返回 "ERR: ..."） */
export const hostSession: () => string;
/** 写入统一 SHA-256 审计链：actor, action, resource, id, detail；返回是否成功 */
export const hostAudit: (actor: string, action: string, resource: string, id: string, detail: string) => number;
/** 读取 app_settings（host_config 等与桌面端同键） */
export const hostSettingGet: (key: string) => string;
/** 写入 app_settings；返回是否成功 */
export const hostSettingSet: (key: string, value: string) => number;
/** 是否已配置大模型（DeepSeek） */
export const hostAiAvailable: () => number;
/** 异步调用低温度 JSON 大模型；成功返回 JSON 文本，失败返回 "ERR: ..." */
export const hostAiJson: (system: string, user: string) => Promise<string>;

/** 查询全局输入注入授权状态：JSON {"ok":bool,"code":number,"status":0未授权|1授权中|2已授权,"requesting":0|1,"last_cb":number} */
export const inputAuthState: () => string;
/** 发起全局输入注入授权（系统弹窗）；返回 JSON {"ok":bool,"code":number,"requesting":0|1} */
export const inputRequestAuth: () => string;
/** 撤销全局输入注入授权 */
export const inputCancelAuth: () => void;
/** 全局鼠标事件注入：x,y 为全局物理坐标；action 1移动/2按下/3抬起/4轴开始/5轴更新/6轴结束；button 0左1中2右；axisType 0垂直1水平；返回 Input_Result */
export const inputMouse: (x: number, y: number, action: number, button: number, axisType: number, axisValue: number, mode?: number) => number;
/** 全局按键注入：keyCode 为 KeyCode 数值；action 1按下/2抬起；返回 Input_Result */
export const inputKey: (keyCode: number, action: number) => number;

/** 全局触屏注入：x,y 全局物理坐标；action 0取消/1按下/2移动/3抬起；fingerId 0-9；返回 Input_Result */
export const inputTouch: (x: number, y: number, action: number, fingerId: number) => number;
/** 查询鼠标指针位置：JSON {"code":number,"displayId":number,"x":number,"y":number} */
export const inputPointer: () => string;

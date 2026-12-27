# GitHub 仓库提交完整流程（犀照 openJiuwen 复赛 DEMO）

本文档对应「复赛 DEMO 必交项①：DEMO 作品源码放个人 AtomGit/GitHub 仓库并写进 README」。
本地干净源码仓库已准备好：`E:\yixiang\github_submit\xizhao-demo`（已脱敏：`c_app/ai_defaults.h` 预置 Key/令牌已清空、
闻简 `ApiConfig.ets` 默认审核 Key 已清空、`build-profile.json5` 签名配置已移除、无 data/ 数据库与真实案件数据）。
目标仓库：`https://github.com/quangeshouyou/xizhao-demo`（已创建，公开）。

## 0. 认证说明（重要）

GitHub 已停用「账号密码」直接认证：`git push` / REST API 用密码都会 401。
本机**已登录的 Chrome 会话**可完成网页端操作；用于命令行的推送需要下列任一凭据：

- **方式 A（推荐）Personal Access Token (PAT)**：
  1. 浏览器打开 https://github.com/settings/tokens/new （Classic token）；
  2. Note 填 `xizhao-demo-push`，Expiration 30 天，勾选 **repo** 权限 → Generate token → 复制 `ghp_...`（只显示一次）；
  3. 推送时用 `https://<用户名>:<PAT>@github.com/<用户名>/xizhao-demo.git` 作为临时 remote（推送后改回不带 token 的地址），
     或执行 `git config --global credential.helper manager` 后在首次 push 弹窗里粘贴 PAT（Windows 凭据管理器保存）。
- **方式 B（GitHub CLI）**：安装 `gh` 后 `gh auth login`（浏览器授权）→ `gh repo create xizhao-demo --public --source=. --push`。
- **方式 C（SSH）**：`ssh-keygen -t ed25519`，把 `~/.ssh/id_ed25519.pub` 加到 GitHub → Settings → SSH keys；
  remote 用 `git@github.com:<用户名>/xizhao-demo.git`。
- 登录若提示设备验证/2FA：按邮箱/验证器完成一次即可。

## 1. 在 GitHub 创建公开仓库（网页）

1. 用已登录的 Chrome 打开 https://github.com/new ；
2. Repository name：`xizhao-demo`；Description：`犀照 · 刑侦全流程 AI 办案中枢（openJiuwen 复赛 DEMO 源码）`；
3. 选择 **Public**；**不要**勾选 Add README / .gitignore / license（本地仓库已有）；
4. Create repository，记下仓库地址。

## 2. 本地初始化并推送（仓库已预先 git init + commit，可直接配置 remote 推送）

```bash
cd E:\yixiang\github_submit\xizhao-demo
git status                                  # 确认无密钥（见第 5 节自检）
git remote add origin https://github.com/<用户名>/xizhao-demo.git
# 若用 PAT：临时写进 remote，推完立刻改回
git remote set-url origin https://<用户名>:<PAT>@github.com/<用户名>/xizhao-demo.git
git branch -M main
git push -u origin main
git remote set-url origin https://github.com/<用户名>/xizhao-demo.git   # 移除 URL 中的 PAT
```

没有预先 commit 时：`git add -A && git commit -m "init: 犀照 7.0.2 源码（openJiuwen 复赛 DEMO）"`。
仓库约 311MB（含前端资源与 PDF 文档），首次 push 视网速数分钟；如超时重试即可。
若网络不稳：`git config --global http.postBuffer 524288000`、`git config http.version HTTP/1.1`。

## 3. 推送后验证

- 匿名访问 `https://github.com/<用户名>/xizhao-demo`（或退出登录后刷新）：
  - README 正常显示，含架构/构建运行/测试/合规/许可证；
  - `LICENSE` 显示 Apache-2.0；`c_app/ai_defaults.h` 中 Key 为空串；无 `data/`、无 `*.db`、无 `.hap/.exe`；
  - `git ls-remote https://github.com/<用户名>/xizhao-demo.git` 返回 main 分支。

## 4. 把仓库地址回填到竞赛提交包（逐项，不漏）

回填到以下位置（在 `E:\yixiang\犀照_完整交付\openJiuwen复赛提交_7.0.2\` 下）：
1. `DEMO-犀照_刑侦全流程AI办案中枢-犀照刑侦全流程智能体/README.md` 第一节「仓库地址」占位 `https://atomgit.com/<你的账号>/xizhao-demo` → 新 GitHub 地址；
   （本仓库根 README.md 的 `__GITHUB_USER__` 占位也一并替换并 commit/push）
2. `docs/deployment.md` 4.1 节仓库地址占位；
3. `提交说明与清单.md`：「① DEMO 作品 · 源代码个人仓库地址」状态改为 ✅ 并填入链接；
4. （可选）答辩 PPT 中若增加仓库页：在 `presentation/tools/build_defense.py` 添加后重跑
   `python build_defense.py && python export_defense.py`；
5. 重新打提交 zip：
   ```bash
   cd E:\yixiang\犀照_完整交付\openJiuwen复赛提交_7.0.2
   # 用现有脚本或 python zipfile 将 DEMO-犀照_刑侦全流程AI办案中枢-犀照刑侦全流程智能体/ 打成同名 _7.0.2.zip
   ```
6. 若平台允许同时提供 AtomGit（国内访问更快）：可 `git remote add atomgit https://atomgit.com/<用户名>/xizhao-demo.git` 再 `git push atomgit main`，两处链接都可写进 README/清单。

## 5. 推送前自检（必须全过）

```bash
cd E:\yixiang\github_submit\xizhao-demo
# ① 无任何真实密钥/令牌（应只命中测试占位 sk-abcdefgh12345678）
grep -rn "sk-[A-Za-z0-9]\{16,\}" . | grep -v ".git/"   # 真实密钥前缀；应只命中测试占位 sk-abcdefgh12345678
# 若曾用过预置审核 Key，另按 c_app/ai_defaults.h 原始值逐一 grep 确认已清空
# ② 无数据库/案件数据/签名材料/构建产物
find . -name "*.db" -o -name "*.hap" -o -name "*.exe" -o -name "*.p12" -o -name "*.p7b" -o -name "local.properties" | grep -v ".git/"
```
以上①应仅剩测试文件里的占位字符串 `sk-abcdefgh12345678`；②应为空；③确认 `c_app/ai_defaults.h` 与 `wenjian/.../ApiConfig.ets` 中预置 Key 均为空串。

## 6. 敏感文件说明

- 仓库**不包含**：真实案件数据库 `data/xizhao.db`、API Key/令牌、签名材料（p12/cer/p7b）、安装包/视频等二进制产物（这些在竞赛提交包 `installers/` 与 `demo/`）。
- 如不慎把密钥推上去：立即在对应平台后台轮换（DeepSeek/豆包重新生成 Key、犀照设置里轮换同步令牌），再用 `git filter-repo` 清历史并强推。

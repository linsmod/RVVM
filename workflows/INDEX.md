# workflows 索引

> 兼容入口：统一索引已迁到根目录 `TOC.md`。新增或移动工作流请更新 `TOC.md`；本文件保留旧引用。

工作流文档的写法要求见 `../AGENTS.md`「任务管理」「文档规则」章节：适用条件、前置、环境、相关文件、经验、常用命令、工具引用、退出/切换条件。

| 工作流 | 适用场景 | 状态 |
|---|---|---|
| `wf-build-and-test-win32.md` | Windows 上构建 VirtPass 宿主 + userland 改动，并用 `tools/*_e2e.ps1` 验证 | 已建立（2026-11-17）；2026-11-18 部分实测：构建、`--serve`、ssh 连测可用，`session_e2e.ps1` 在本环境不可用；2026-12-08 补 supervisor 管理面产品化验证段；2026-12-09 补「用 supervisor 验证构建产物」段（release 重建/旧 exe 参数不匹配/selftest 与 prune 警告/测试噪音） |
| `wf-debug-userland-fd.md` | guest fd 与宿主句柄不同步：EBADF、会话无输出、fork/exec 后单侧 fd 失效 | 已建立（2026-11-18，来自一次真实定位） |
| `wf-security-hardening-batch.md` | guest/宿主边界的安全批量修复：hostfs 授权、supervisor token、per-instance run、元数据合成、构建路径 | 已建立（2026-11-19，来自 C1–C8 实战） |
| `wf-guest-persist-run-hook.md` | 给 vpshhd 加 `/persist/run.sh` 启动钩子：ready 后 fork、不改 SSH 生命周期、脚本日志与对照手测 | 已建立（2026-12-08，来自实战） |
| `wf-winposix-extract.md` | 维护/继续抽取 winposix，并把 RVVM 切到单一 POSIX-on-Win32 语义层 | 已建立（2026-12-09，来自 W4 实战） |
| `wf-publish-test.md` | 用 `tools/publish-TEST.py` 把 Win32 产物发布到本机 `dist/TEST/` 版本化快照，含 qcmd 沙箱外执行与异步完成判定 | 已建立（2026-12-09，首次实测通过） |

## 尚未落地的工作流

`../AGENTS.md` 列出的常见场景（`wf-bugfix-*`、`wf-full-dev-pipe`、`wf-user-*`、`wf-add-new-tests`、
`wf-update-test-cases-or-suites`、`wf-update-workflows-itself`、`wf-design-and-impl-test-suite` 等）
本仓库**尚无对应文件**。按 AGENTS 规则「工作流不存在时按通常流程执行，完成后按实际过程初始化」：
哪个场景第一次真正发生，就在那次收尾时把真实过程抽成 `workflows/wf-<场景>.md` 并登记到本表，
不要凭空预先编造。

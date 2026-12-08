# task: supervisor 产品化第一刀（doctor / 错误提示 / 启动阶段）

本文件是自包含的执行记录，供会话中断后恢复。状态：实现完成，fast/full 均 PASS，待提交归属确认。
用户已确认范围：做商业化产品的品质与体验，不做账号、计费、许可证、遥测、多租户等商业化配套。
默认用户仍是本机单用户开发者；若后续出现“同机多人共用”目标，需重新评估 token/数据根设计。

## 目标

给 `tools/supervisor` 补“最后一公里”的产品感，只做一条纵向切片：

- `us doctor`：一条命令回答 daemon 是否可达、release 树能否跑实例、数据根是否可写、
  实例有没有失败/无名/孤儿、token 从哪里来（不打印 token 值）。
- 统一错误结构：API 错误在原有 `error` 字段之外增加 `code` 与 `hint`；
  启动失败（HTTP 200 + `actual=failed`）也带可读的失败说明和下一步。
- Web 启动阶段：显示 daemon 记录的真实 `stage`，不用前端猜进度。

明确不做：登录页、用户名头像、套餐、计费、许可证校验、遥测、自动更新服务器、
云端调度，以及任何会改变“本地、离线、单用户”安全模型的功能。

## 已确认的决策

| 决策点 | 选择 | 理由 |
|---|---|---|
| 进度来源 | DB `instances.stage` 列，`start()` 在关键节点更新，`/api/instances` 与 `inspect` 暴露 | 比前端定时器真实；`ThreadingHTTPServer` 下 3 秒轮询能在同步 POST 未返回时看到中间态 |
| schema 演进 | `DB._migrate()` 里 `ALTER TABLE ... ADD COLUMN stage TEXT` | 与 data/uuid 列同样的迁移方式；老库保留数据 |
| 错误格式 | 追加 `code` / `hint`，保留 `error` 字符串 | 老客户端继续工作；CLI/Web 可以显示下一步 |
| 失败启动 | `start_result()` 追加 `failure: {code,message,hint,log}` | 现在是 200 + `failed`，没有错误字段，页面只能说“失败” |
| doctor 边界 | 只做只读检查，不启动/停止实例、不打印绝对路径与 token | API 既有规则：不回绝对宿主路径、不回 registry endpoint |
| 依赖 | 继续仅 Python 标准库 + 原生三文件前端 | 与 `design-userland-supervisor.md` §2 一致 |

## 受影响的文件

| 文件 | 改动 |
|---|---|
| `tools/supervisor/supervisor.py` | `stage` 列迁移与更新；`ApiError` 增加 code/hint；统一错误响应；`start_result` 失败说明；`GET /api/doctor` |
| `tools/supervisor/us.py` | 拆分 `try_call()`/`call()`；新增 `us doctor`；命令行帮助同步 |
| `tools/supervisor/web/index.html` | footer 增加阶段显示位 |
| `tools/supervisor/web/app.js` | `api()` 保留 code/hint；渲染 stage；create/start 显示失败 hint |
| `tools/supervisor/web/style.css` | 阶段显示样式 |
| `tools/supervisor/selftest.py` | fast 档新增 doctor、错误结构、stage 字段检查 |
| `docs/design-userland-supervisor.md` | API 表补 `/api/doctor`、错误字段与 stage |
| `docs/INDEX.md`、`tools/INDEX.md`、`docs/test-timing.md` | 索引与实测耗时 |
| `skills/userland-vm/SKILL.md` | 前置检查加入 `us doctor` |

## 实施步骤

1. 写本任务文档并更新 `docs/INDEX.md`。
2. daemon：`DB._migrate()` 加 `stage`；`start()` 写 `preparing/core_started/waiting_ready/done/failed`；
   `start_result()` 带 `failure`；`ApiError` 与 handler 错误响应带 `code`/`hint`。
3. daemon：实现 `Supervisor.doctor()` 与 `GET /api/doctor`。
4. CLI：`try_call()`/`call()` 分离；新增 `us doctor`。
5. 前端：消费错误 hint；在列表/状态栏显示 `stage`；失败时给出可操作提示。
6. 测试：扩展 fast selftest；跑 `py_compile`、`node --check`、fast/full selftest。
7. 更新文档/索引/耗时，检查 `git status`，按 AGENTS 规则处理提交。

## 验证命令

```powershell
cd h:/github_repos/RVVM
python -m py_compile tools/supervisor/supervisor.py tools/supervisor/us.py tools/supervisor/selftest.py
node --check tools/supervisor/web/app.js
python tools/supervisor/selftest.py --release release.test.windows.x86_64 --daemon-port 7912
python tools/supervisor/selftest.py --release release.test.windows.x86_64 --daemon-port 7912 --full
python tools/supervisor/us.py doctor
```

预期 fast <10s、full ~13s；本机实测 fast 13.6s、full 22.2s（本次实例启动本身比历史记录慢），详见 `test-timing.md`。测试使用独立 daemon/DB/数据根，不碰用户实例。

## 恢复点

- 若只完成到某一步，直接从未勾选项继续，不要重做已完成部分。
- 临时 daemon 测试使用独立端口/DB/数据根；测试结束必须停 daemon、清临时目录。
- 工作区在本任务开始前已有多处未提交的 supervisor/web 改动（来自 `task-web-redesign` 等）。
  提交前用 `git status` 与 `git diff` 确认归属；无法干净分离时先问用户，不要擅自合并提交。

## 风险与注意

- API 响应不得携带绝对宿主路径或 registry endpoint；doctor 的 detail/hint 也按此约束。
- `stage` 是 transient 状态：daemon 重启后 reconcile 只修正 `actual`，旧 `stage` 需视为无效。
- 失败提示必须给出 basename 日志文件名，不能拼 release 全路径。
- 不把 `us doctor` 做成“修一切”的命令：它只报告，修法由用户决定。

## 验证结果（2026-12-08）

- `py_compile` 三个 Python 文件与 `node --check app.js` 通过。
- fast selftest 首次 3 项 FAIL：selftest 的 `api()` 丢掉了 4xx 响应体，`inspect` 字段白名单缺 `stage`；
  修好后复跑 PASS（13.6s）。full selftest PASS（22.2s，含 guest 侧全部检查）。
- 定点验证：POST 启动仍在进行时轮询 `/api/instances`，观测到 `waiting_ready`，
  说明 Web 显示的是 daemon 事实；临时 daemon/DB/数据根已清理。
- `us doctor` 在不可达端点返回退出码 1 并给出修法；在测试 daemon 上返回 OK。
- 工作区在本任务开始前已有未提交改动且共享文件，未擅自提交。

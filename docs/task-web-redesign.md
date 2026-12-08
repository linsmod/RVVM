# task: supervisor web 极简改版

本文件是自包含的执行记录，供会话中断后恢复。状态：实现完成，fast/full 两档 selftest 均 PASS，待最终清理与报告。

## 目标

把 `tools/supervisor/web/index.html` 的单页改成极简布局与清晰代码结构：

- 顶部 action bar；左实例列表 / 中 Tabs / 右属性；底部状态栏。
- 中间 Tabs：`终端 | DATA | 日志`。
- 「名字」是实例的必填身份：页面、daemon API、CLI 三层都强制。
- 老的无名实例在属性面板显示「未命名」，可以改名。
- DATA 是只读文件浏览器，范围限定为该实例的持久卷（宿主侧目录，guest 停机也可看）。
- 原生 HTML/CSS/JS，无框架、无构建；token 仍为必填，存在 localStorage。

## 已确认的决策

- CLI 也必须填名字：`us start NAME`；`vm --start NAME`。
- 日志放在 Tab 页里（第三个 Tab），不放属性面板。
- DATA 默认按持久卷只读浏览器做（用户未指定范围时采用此方案）。
- 名字格式：`^[A-Za-z0-9][A-Za-z0-9._-]{0,62}$`，首尾不能是 `.` 或 `-`；活实例之间唯一。
- 改名只更新 DB 的 label 和下次启动的 guest hostname；卷目录基名不变（`<旧名>-<uuid>`），避免数据身份漂移。
- 后续追加：**uuid 是一等身份**，所有实例操作用名字或 uuid，端口只作为属性；`POST /api/instances` 拒绝 `port` 字段。
- 后续追加：`us inspect <name|uuid> [字段...]`；`us start` 成功后打印含 uuid 的 JSON；网页属性栏显示 uuid。
- 后续追加：selftest 拆成 fast（默认 <10s）与 `--full`（约 13s，保留 guest 侧全部检查）。
- 名字禁止纯数字，避免与旧端口写法混淆；uuid 精确匹配优先，历史重名返回 409。
- 后续追加：状态库默认迁到 `<data-root>/supervisor.db`（旧 per-release DB 首启迁移一次），重启/换树不再需要导入导出。
- 后续追加：`us restart <name|uuid>` 复用 API 的 `/start` 与原数据卷，避免误用 `us start <同名>` 新建卷。

## 受影响的文件

| 文件 | 改动 |
|---|---|
| `tools/supervisor/web/index.html` | 只保留结构骨架 |
| `tools/supervisor/web/style.css` | 新文件：极简暗色主题 + Grid 布局 |
| `tools/supervisor/web/app.js` | 新文件：state / render / actions / terminal / files |
| `tools/supervisor/supervisor.py` | uuid 列与迁移；名字校验；ref 解析（名字/uuid，拒绝端口）；inspect API；PATCH 改名；只读 fs API；静态资源白名单；端口分配加锁；stop 立即回收 dead pid 的注册文件 |
| `tools/supervisor/us.py` | 名字必填、去掉 `--port`；`inspect`；start 打印含 uuid 的 JSON；所有操作用 ref |
| `tools/supervisor/vm.py` | `--name <name|uuid>`、`--start NAME`，去掉 `--port` |
| `tools/supervisor/selftest.py` | 重写：fast/full 两档；身份、inspect、改名、fs、静态资源、生命周期；并行起实例、单次 ssh |
| `tools/supervisor/ws_smoke.py` | WS 冒烟改用 `<name|uuid>` |
| `docs/design-userland-supervisor.md` | API 与 CLI 面更新 |
| `skills/userland-vm/SKILL.md` | 名字必填与 `vm --start NAME` |
| `tools/INDEX.md`、`docs/INDEX.md`、`docs/test-timing.md` | 索引与耗时 |

## 实施步骤

1. 写本任务文档并更新 `docs/INDEX.md`。
2. daemon：加 `valid_name()`；`start()` 与 `/start` 接受并强制名字；新增 `PATCH /api/instances/<port>`；新增 `GET /api/instances/<port>/fs` 与 `/fs/file`（含 `raw=1` 下载）；静态资源白名单。
3. CLI：`us.py` 与 `vm.py` 按名字必填改；保持 token 解析不变。
4. 前端：按骨架 / 样式 / 逻辑三个文件重写；单 state 源 + 事件委托；xterm 实例在切换实例时重建、切 Tab 时保留。
5. 测试：扩展 `selftest.py`；用临时 daemon 跑一次；记录耗时。
6. 更新文档与索引；检查 `git status`；报告改动与验证结果。

## 验证命令

```powershell
cd h:/github_repos/RVVM
python tools/supervisor/selftest.py --release release.test.windows.x86_64 --daemon-port 7912
python tools/supervisor/selftest.py --release release.test.windows.x86_64 --daemon-port 7912 --full
python tools/supervisor/us.py start            # 预期 argparse 报错，非 0
python tools/supervisor/vm.py --start          # 预期 argparse 报错，非 0
node --check tools/supervisor/web/app.js
```

## 恢复点

- 若只完成到某一步，直接从未勾选项继续；不要重做已完成部分。
- 临时 daemon 测试使用独立端口 / DB / data-root；测试结束必须停 daemon、删实例、清临时目录。
- 工作区在本任务开始前已有一个未提交的 `index.html` 改动（数据卷输入 + 重启按钮），本任务会整体覆盖它。

## 风险与注意

- `supervisor.py` 的 API 响应规则：不返回绝对宿主路径、不返回 registry endpoint。fs API 必须沿用。
- guest 停机时 `/start` 需要 row 已有合法名字，否则返回 400，让页面先引导改名。
- `prune` 仍负责清掉崩溃重启遗留的旧 rootfs 目录。

## 验证结果（2026-11-21）

- `node --check app.js` 与全部 Python 文件 `py_compile` 通过。
- fast selftest：PASS，7.8 s（含 CLI `us inspect` 字段筛选检查），满足 <10 s。
- `--full` selftest：PASS，12.7 s；guest 侧 hostfs/statfs/inode/uptime/uname 全过。
- 并行起实例时发现端口分配竞态（第二次 create 得 500），已给 `alloc_port()` 加锁修复；full 档复跑 PASS。
- 测试产生的 core、daemon、临时目录均已清理；用户现有实例未触碰。

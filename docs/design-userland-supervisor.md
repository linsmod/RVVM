# 设计：userland supervisor（实例管理服务）

> **不是现状，尚未实现。** 冻结于 2026-11-18。
> 这是 userland-as-service 的第一层：先把「一台机器上的 N 个 userland 实例」管起来，
> web 后台与云编排是它之后的客户端，不在本文范围。

## 1. 要解决的问题

`rvvm_ash --serve --port N` 已经是一个可实例化的 core（端口即实例 ID），
但围绕它的编排散落在人手与 e2e 脚本里：谁起过、占哪个端口、日志在哪、
崩了要不要收、rootfs 是不是干净的——没有一处集中视图。

## 2. 决策

| 决策点 | 选择 | 理由 |
|---|---|---|
| 架构 | 常驻 supervisor daemon + SQLite + CLI | daemon 单例持有端口表与状态机；DB 记期望与元数据；CLI 是 API 的第一个消费者，web 后台之后只是第三个客户端 |
| 语言 | Python 3.9+，**仅标准库**（http.server / sqlite3 / subprocess / ctypes） | 预览零第三方依赖（装依赖需逐次确认）；API 稳定后 web 阶段再考虑 FastAPI/websocket |
| 放置 | `tools/supervisor/`（受 Git 管理，不进 librvvm 构建） | 管理面是外部编排，不污染宿主源码 |
| 隔离 | **每实例一个 rootfs 目录**：`runtime/roots/<port>-<uuid>`，经 rvvm_ash 新增的 `--rootfs <dir>` 传入 | rootfs 锁原为一树一 core；锁与 mode-store 随目录收放后，同树多实例互不争用（2026-11-18 实测两实例并发 ssh 全通）。`--memfs` 方案搁置：guest 启动即退（退出码 1），登记 `issues/INDEX.md` |
| 命令执行 | core 自己的 ssh 端点（`vpshhd → tinysshnoneauthd`）：daemon 内 `ssh -p <port> 127.0.0.1 "<cmd>"` | vpssh 链已验证（fd-ownership 全程用它回归）；vp 客户端从管理面退役 |
| 鉴权 | 静态 token（`SUPERVISOR_TOKEN` 环境变量），默认只绑 127.0.0.1 | 预览底线；guest 的 ssh 面是 tinysshnoneauthd（设计即无鉴权），绝不可因 supervisor 暴露到公网 |

## 3. 事实源：DB 不做 liveness

磁盘上已有注册表：core 启动后写 `runtime/cores/<port>.core`（pid + 程序），
退出自删，崩溃残留靠 pid 活性区分回收（`ash_client.c` 的既定语义）。

- **DB 记**：期望状态（desired）、实例元数据（owner/label/rootfs/日志路径）、
  端口分配、事件审计
- **真相在磁盘 + pid**：`.core` 存在且 pid 活 ⇔ running

### 3.1 reconcile（daemon 启动时 + 每次 list 时）

| DB | 磁盘 | 结论 |
|---|---|---|
| desired=running | 有 `.core` 且 pid 活 | running |
| desired=running | 无 `.core` 或 pid 死 | **crashed**：回收端口，保留日志与审计 |
| desired=stopped | 有 `.core` 且 pid 活 | **orphan**：登记上报，预览版不自动杀 |
| 无记录 | 有 `.core` | **orphan**：同上（daemon 重启不丢实例） |
| desired=stopped | 无 | stopped（纯历史记录） |

### 3.2 状态机

```
desired:  running | stopped
actual:   starting ──(10s 内出现 .core 且 pid 活)──> running
          starting ──(超时)──────────────────────> failed
          running  ──(core 正常退出)─────────────> stopped
          running  ──(core 异常消失)─────────────> crashed（reconcile 时发现）
          stopped  ──(start)─────────────────────> starting
```

启动宽限 10s：对齐 `ASH_STARTING_GRACE_MS`——`.core` 写在 guest 启动之后、
bind 之前，把「还在启动」误报成「僵死」会让运维去杀健康 core。

## 4. 部署面（对 RVVM 既有原语的映射）

| 需求 | 原语 | 出处 |
|---|---|---|
| 实例化 | `rvvm_ash --serve --port N --rootfs <dir> --run-dir <run>` | `ash_main.c`（端口即 ID）；`--rootfs`/`--run-dir` 为本次新增（rootfs 锁/mode-store 是 `<rootfs>.lock`/`<rootfs>.modes` sidecar，`/run/vpsessiond` 随实例目录） |
| 实例清单 | `runtime/cores/*.core` | `ash_client.c`（自注册/自删/残回收） |
| 日志 | `RVVM_LOG_FILE=<supervisor>/<port>.log`、`RVVM_LOG_RING_DUMP` 同目录 | utils.h log ring；每次启动重建（上一轮留存为 `<port>.log.prev`），`us logs` 只反映当前这一轮 |
| 终端/命令 | `ssh -p N 127.0.0.1 "<cmd>"`（vpssh 链：vpshhd → tinysshnoneauthd） | 客户端任意 ssh |
| 探活 | pid 活性 + tcp connect 端口 | |

宿主改动（最小面）：`ash_main.c` 解析 `--rootfs`/`--run-dir`、`ash_client.c` 锁与
mode-store 按目录收放、`win32_cmdpost_bridge.c` 按 run 目录 mount `/run/vpsessiond`。
默认路径（无 `--rootfs`/`--run-dir`）行为不变，`runtime/ash-core.lock` 历史名保留。
2026-11-19 起 supervisor 每实例传独立 `--run-dir`，ready/auth.pub/日志不再共享。

daemon 启动子进程时 cwd 设为 release 目录（guest 相对路径按进程 cwd 解析，
`tools/INDEX.md` 既定约束），stderr 重定向到实例日志文件。

### 4.1 release 树的选取（2026-11-19 收紧）

一个 release 树要被 daemon 接受，必须**同时**具备 `rvvm_ash`（或 `.exe`）和
`bundle/{rootfs,system,apps}.tar.gz`——后者是 core 启动时解包的东西。只有 `bin`
的构建树（`make BUILDDIR=... bin` 出来的试验目录）不再能被自动发现：

- `--release` 显式指定时不满足就立刻退出，并列出缺什么；
- 自动发现时逐个检查，不合格的跳过并在日志里报出原因；
- 多个合格候选（例如 `release.windows.*` 与 `release.test.*`）取 **`rvvm_ash` 最新的**
  那个，并打印全部候选与最终选择。

此前是「按名字排序取第一个有 `rvvm_ash` 的目录」，于是 `release.cc2.windows.x86_64`
这种只编了 `bin` 的试验目录会被选中，实例起来 25 秒后变 `failed`，而原因（缺 bundle）
在界面上完全不可见。**实例状态库和凭据都已挪到 data root**：
`<data-root>/supervisor.db`、`token`、`id_ed25519{,.pub}`（默认
`%LOCALAPPDATA%\rvvm-supervisor`），跟数据卷同处用户数据根、不在任何 release 树里；
首次启动会把旧的 per-release DB 和凭据一次性复制过去，保留原 token/key 值。
所以重启、发布新树、换树都不再丢状态或换 token，这一条也写进了启动日志。

daemon 单例：绑定前先 `GET /api/health` 探测目标端口，已有 daemon 应答就退出并报出
对方的 version/release。`SO_REUSEADDR` 在 Windows 上允许第二个进程绑正在 LISTEN 的
端口，两个 daemon 各持一份 DB 会表现为 `stop` 时好时坏、两次 `list` 结果不同。

### 4.2 就绪汇报（2026-11-19）

`running` 曾经等于「core 注册表里有这一行且 pid 活着」——那是 host 侧 core 起来，
guest 还没 boot，第一次 ssh 仍可能被拒。现在由**真正监听的那个进程**汇报：

| 环节 | 行号/文件 | 行为 |
|---|---|---|
| guest | `src/virtpass/guest-samples/vpshhd.c` | `listen()` 成功后写 `/run/vpsessiond/<port>.ready`（tmp + rename 原子落盘，内容 `pid=` / `port=`），监听器退出时删除 |
| 宿主可见性 | 每实例一个目录 | `/run/vpsessiond` 是 host 的 `<release>/runtime/run/<port>`（该实例的 auth.pub、ready、vpshhd.log 都走它），daemon 直接看到文件出现；实例之间互不可见、不可写 |
| daemon 启动 | `Supervisor.wait_ready()` | spawn 前先删掉同端口的旧标记；`start()` 等到标记出现才置 `running`（上限仍是 `STARTING_GRACE_S`） |
| 兼容旧 guest | `READY_FALLBACK_S = 8` | live core 8 秒内没有标记、但 TCP 能连上 → 按就绪处理并**打日志**说明用了 TCP 兜底 |
| 失败区分 | `start()` | core 先死 → `core exited before sshd was ready (exit code N)`；一直没就绪 → `sshd not ready within 25s`；两者都带实例日志路径，前者另带 `failure.exit_code` 和 `core_exit_hint()` 对该码的解释 |
| 观测 | `GET /api/instances` | 新增 `ssh_ready`（`actual == running` 且标记存在） |

实测（2026-11-19，本机）：`us start` 1.35 s 返回，返回后**立即** `us exec` 成功；
旧行为是 1.8 s 返回但 2.3 s 才连得上。杀掉 core 后 1 秒内即判 `failed` 并给出正确 note。

### 4.3 持久目录（`/persist`，2026-11-20 落地）

core 会被定期销毁，而 guest 的 `/` 每次启动都由 bundle 重建、`/tmp` 是内存——一个需要活过重启的
数据库没有落脚处。解法是**每实例一个宿主目录，挂在 `/persist`**：

| 项 | 决定 |
|---|---|
| 位置 | `<data-root>/volumes/<label>-<uuid8>`；`--data-root` 默认 `%LOCALAPPDATA%\rvvm-supervisor`（POSIX `$XDG_DATA_HOME` / `~/.local/share`） |
| 为什么不在 release 树里 | §4.1：release 树会被替换，换树等于换一套实例状态；持久数据必须活在树外 |
| 为什么带 uuid | label 在实例停止后即可复用；只按 label 命名会让同名重建拿到上一个实例的库。label 给人读，uuid 保证是**新**目录 |
| core 侧 | `rvvm_ash --serve --data-dir <dir>` → `win32_host_set_data_dir()` → `rvvm_user_mount_hostfs(machine, "/persist", dir)`；挂不上就拒绝启动，不留"以为有"的空目录 |
| 生命周期 | 新实例新建；**同端口的 restart 复用 row 里的目录**；`us stop` 保留；`us rm` 默认保留、`--purge` 删除；`us volumes` 列出占用与锁状态；`us prune` 清掉**没有 DB 行**的 rootfs/run/卷目录（默认 dry run，`--yes` 才删；锁被活着的 daemon 持有时跳过，因为数据根按用户共享、可能属于另一棵 release 树的 daemon） |
| 单写者 | `<dir>.lock` sidecar（写 daemon pid，pid 已死可接管）。两个 core 同写一个库会静默损坏：SQLite 记录锁是 emulator-owned，不跨 core（`fix-fcntl-record-locks.md`） |
| 边界 | `/persist` 上的 `chmod` 不持久（hostfs 语义）；**没有硬配额**，`df` 仍是合成的 64 MiB 预算，真实占用看 `us volumes`；跨 core 共享同一个库不支持 |

API：`POST /api/instances {label, port, data}`（`data` 是名字，不是路径）、`GET /api/volumes`、
`DELETE /api/instances/{port}?purge=1`。`data` 字段在响应里只出现 basename，与 rootfs/log_path 同一规则。

WAL 仍不可用（`mmap(MAP_SHARED)` 返回 `ENODEV`），库请用 `journal_mode=DELETE`；
共享页的修复见 `task-mmap-shared-wal.md`。

## 5. API 面（v1 + v2 终端，CLI 与 web 共用）

所有实例级路径里的 `{ref}` 是**名字或 uuid**，不是端口。端口只作为响应属性，
不能用来寻址；uuid 精确匹配优先，历史重名返回 409 要求改用 uuid。

| 方法 | 路径 | 语义 |
|---|---|---|
| GET | `/api/instances` | 列表（含 name/uuid/actual/desired/端口/data/rootfs basename/启动时间），内嵌 reconcile 结果；不返回绝对宿主路径 |
| POST | `/api/instances` | `{name, data?}` → **daemon 分配端口**、建 `roots/<port>-<uuid>` 并启动；传 `port` 返回 400；响应含 name/uuid/port/data |
| GET | `/api/instances/{ref}/inspect?fields=a,b` | 返回实例属性；不给 `fields` 返回全部，给了只返回指定字段；未知字段 400 |
| POST | `/api/instances/{ref}/start` | stopped/crashed/failed → starting；复用原卷，无名行须先改名 |
| PATCH | `/api/instances/{ref}` | `{name}` 改名；活实例间唯一，卷目录基名不变 |
| POST | `/api/instances/{ref}/stop` | 终止 core（按 `.core` 的 pid）；dead pid 的陈旧注册文件立即回收 |
| DELETE | `/api/instances/{ref}?purge=1` | 停止后删记录并清 rootfs；数据卷默认保留，purge 才删 |
| GET | `/api/instances/{ref}/log` | 实例日志（支持 `?tail=N`） |
| POST | `/api/instances/{ref}/exec` | `{cmd}` → `ssh -p N`，同步返回 stdout/stderr/退出码 |
| GET | `/api/health` | daemon 版本、release basename、core 摘要（pid/shell/alive，无 endpoint 路径） |
| GET | `/api/doctor` | 只读体检：release 树、数据根可写、failed/crashed/orphan/未命名实例；不返绝对路径或 token |
| GET | `/api/instances/{ref}/fs?path=...` | 只读列目录，范围限该实例的数据卷；拒绝绝对路径与 `..` |
| GET | `/api/instances/{ref}/fs/file?path=...` | 只读文件预览（64 KiB）；`&raw=1` 下载原文件（8 MiB 上限） |
| PUT | `/api/volumes/{name}/fs/file?path=...` | 原始 body 写文件进数据卷（自动建父目录，原子替换）；客户端部署文件不需要知道宿主路径，云上 daemon 同样可用 |
| PUT | `/api/volumes/{name}/fs/archive?path=...` | 原始 body 为 tar/zip 包，整树解到 `path` 下（批量部署一次请求）；成员名先全部校验再写，链接/设备跳过；包 256 MiB、解压总量 4 GiB 上限 |
| DELETE | `/api/volumes/{name}/fs/file?path=...` | 删卷内单个文件、符号链接或空目录；拒绝卷根与非空目录（409） |
| GET | `/ws/{ref}` | **v2 交互终端**：stdlib 最小 RFC6455 握手后，字节泵桥到 `ssh -tt -i <daemon密钥> -p N` |
| GET | `/`、`/app.js`、`/style.css`、`/vendor/*` | web UI（结构 + 样式 + 逻辑三文件 + xterm.js vendor，免构建链） |

鉴权：`Authorization: Bearer <SUPERVISOR_TOKEN>`，**任何来源都要求 token**
（2026-11-19 修订：loopback 不是安全边界，guest 的 socket 就是宿主 socket，
guest 访问 127.0.0.1 与宿主本机无区别）。未显式给 token 时 daemon 自动生成并写入
`<data-root>/supervisor/token`（0600）；旧 release 树里的 token 会在首次启动时迁移过去，
值不变。WebSocket 走 `?token=`，Web UI 的 `localStorage` 缓存因此在发布/重启后仍然有效。

错误响应统一为 `{"error": 现象, "code": 机器码, "hint": 下一步}`；老的 `error` 字段保留。
启动失败走 HTTP 200 + `actual=failed`，结果里的 `failure: {code,message,hint,log}` 给出可操作提示。
实例属性带 `stage`（`core_started` → `waiting_ready` → `done`/`failed`），Web 面板显示它而不是自己猜进度。

## 6. CLI（`us`）

```
us [--url U] [--token T] [--token-file F] [--data-root D] <command>
  us list                     实例表（含 uuid 与端口）
  us start NAME [--data DATA_NAME]   起实例（名字必填，打印含 uuid 的 JSON）
  us inspect <name|uuid> [FIELD ...]  全部或部分属性（JSON）
  us rename <name|uuid> NAME  改名（活实例间唯一）
  us restart <name|uuid>      重启 crashed/stopped 实例并复用原数据卷
  us stop <name|uuid>         停实例
  us rm <name|uuid>           删记录
  us logs <name|uuid> [-n N]  日志尾随
  us exec <name|uuid> <command...>  在实例里跑一条命令
  us health                   daemon 自检
  us doctor                   只读体检，给出修法；不打印 token
```

CLI 是薄客户端：只调 HTTP API，不碰 DB、不 spawn 进程。

### 6.1 `vm`：像 `bash` 一样用实例

`tools/supervisor/vm.py`（+ `vm.cmd` 包装）是给"进 VM 里敲命令"这个动作的客户端，
不经过 HTTP exec，直接 ssh 到实例端点：

```
vm                       交互 shell（pty：^C、^D、窗口大小、vi 都正常）
vm -c "uname -m"         一次性执行，退出码就是 guest 命令的退出码
vm --list                哪些实例可连
vm --name web -c "ls /"  按名字或 uuid 选实例（默认取最早起的 running）
vm --start NAME          没有 running 实例时按这个名字先起一个
```

**身份**：名字必填，uuid 由 daemon 生成并成为一等字段（旧库迁移时补生成）。
所有操作用名字或 uuid 寻址，端口只是属性；纯数字名字被拒绝，以免和端口写法混淆。
`pid` 与每实例运行时的 `rootfs/<port>-<uuid8>` 是诊断值，每次启动都会变：
`us start`/`restart` 的默认 JSON、`us inspect` 默认字段和 `/api/instances` 列表都不再返回它们，
需要时用 `us inspect <ref> pid rootfs` 显式取。稳定身份是 uuid，稳定存储是 `data` 卷。
uuid 精确匹配优先；命中多个同名行时返回 409 要求改用 uuid。
`start()` 拒绝与**运行中/启动中**实例重名；停掉旧实例后可复用同一个名字。
旧库里的无名行可在页面改名，重复行仍可用 uuid 精确操作。
匹配是精确且区分大小写的。改名只改 DB 的 label 与下次启动的 hostname，数据卷目录基名不变。

**名字同时是 guest 的 hostname**：daemon 启动 core 时把它放进 `RVVM_HOSTNAME`，core 用它初始化该 run 的 UTS 名字——提示符
的 `\h`、`uname -n`、`hostname` 都显示它；没有标签则保持历史上的 `rvvm-user`。
`hostname NAME` 在 guest 内也生效：UTS 名字按 run 共享（`rvvm_uts_ns_t`，与 mount
namespace 同样引用计数、fork 继承），所以子进程改完后父 shell 的新提示符也会变。
非 root 的 `sethostname` 返回 EPERM，与内核一致。

token/key 解析与 `us.py` 同一套（`--url/--token/--token-file` → 环境变量 →
最新的 `release.*/runtime/supervisor/token`，私钥在同目录 `id_ed25519`）。
本机把它装到了 `C:\Users\linswin\.local\bin\vm.cmd`，所以命令行里直接敲 `vm`。

## 7. 明确不做（预览范围外）

账号体系 / 多租户 / 计费 / 容器编排 / 多机调度。
（websocket 终端已于 v2 落地，见 §5；带键鉴权已于 vpshhd 的 auth.pub 模式落地——
每个实例的 run 目录由 daemon 写入自己的 `auth.pub`，无 `auth.pub` 时保持 noneauth，
dev 行为不变。）

## 8. 验收线（2026-11-18 实测全绿）

1. `us start` → 宽限内端口 tcp 可达 ✓
2. `us exec <port> ls /` 返回 guest 输出（ssh 通道）✓
3. `us stop`/`us rm` 后端口释放、`.core` 回收、rootfs 目录清理 ✓
4. **daemon 重启后 reconcile：running/crashed/orphan 三态正确保留，新实例端口不撞** ✓
5. 两个实例并发（各自 `roots/<port>-<uuid>`）互不影响，ssh 各自可达 ✓
6. 外部强杀 core → 下次 list 检出 `crashed` ✓；事件审计链完整可溯 ✓

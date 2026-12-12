# TOC

行为规则见 `AGENTS.md`；本机环境与常用命令见 `AGENT-ENV.md`；问题登记见 `issues/INDEX.md`（不入库）。

旧 `docs/INDEX.md`、`tools/INDEX.md`、`workflows/INDEX.md` 保留兼容旧引用；新增或移动文档、工具、工作流时优先更新本文件。

## 规则与入口

| 文件 | 用途 |
|---|---|
| `AGENTS.md` | 常驻硬规则、启动恢复路由、任务/文档/测试/提交规则 |
| `AGENT-ENV.md` | Windows 工具链、构建/测试命令、技能路径、已知环境坑 |
| `TOC.md` | 本文件，受 Git 管理的文档/工具/工作流总索引 |
| `docs/INDEX.md` | 旧 docs 索引，仅兼容 |
| `tools/INDEX.md` | 旧 tools 索引，仅兼容 |
| `workflows/INDEX.md` | 旧 workflows 索引，仅兼容 |
| `issues/INDEX.md` | 问题登记，不入库；不复制问题正文到本文件 |

## 文档

### 现状

| 文件 | 内容 |
|---|---|
| `docs/arch-userland.md` | guest 侧代码地图、命名空间与挂表行、`/proc` 支持面与约束 |
| `docs/arch-userland-fd.md` | guest 号 / 宿主号 / 锚号三层 fd 映射，fork/close/execve 语义与 vpssh 时序 |
| `docs/arch-virtpass.md` | 宿主侧 VirtPass 抽象层、ABI 跟随规则、bundle `--app`、console attach、日志 sink |

### 设计

| 文件 | 内容 |
|---|---|
| `docs/design-fd-ownership.md` | 宿主号按 address space 私有的所有权模型；不是现状 |
| `docs/design-userland-supervisor.md` | userland supervisor 架构、事实源、reconcile、API 面与验收线；不是现状 |
| `docs/design-userland-volume-api.md` | 卷一等资源、只读文件 API、字节游标、SSE 日志流与删除语义；不是现状 |

### 计划

| 文件 | 内容 |
|---|---|
| `docs/todo-fd-ownership.md` | fd 所有权 P1/P2/P3 计划与验收 |
| `docs/todo-userland-supervisor.md` | supervisor S1/S2/S3/S4 计划与全局验收 |
| `docs/todo-us-client-cli.md` | `us` 作为云服务客户 CLI 的目标态、命令面、输出契约与验收标准 |

### 执行

| 文件 | 内容 |
|---|---|
| `docs/task-fd-ownership.md` | fd 所有权改造恢复点：起点、P1 改动点、验证命令、进度 |
| `docs/task-userland-supervisor.md` | supervisor 预览交付物、验收结果、过程坑与遗留 |
| `docs/task-volume-api.md` | 卷级 API 与日志流执行记录：P0 卷访问层、P1 tail/SSE、selftest |
| `docs/task-web-redesign.md` | supervisor web 极简改版：布局、名字必填、日志 Tab、DATA 浏览器 |
| `docs/task-supervisor-doctor.md` | `us doctor`、统一错误提示、真实启动阶段显示 |
| `docs/task-supervisor-stable-credentials.md` | token/SSH key 迁到 data-root，CLI 统一读取凭据 |
| `docs/task-interruptible-waits.md` | guest 线程从宿主阻塞调用中被收掉的统一等待原语 |
| `docs/task-host-info-exposure.md` | 宿主信息暴露审计与 C1–C8 批量修复 |
| `docs/task-mmap-shared-wal.md` | `MAP_SHARED` 跨 guest 进程共享与 SQLite WAL |
| `docs/task-guest-persist.md` | `/persist` 与 supervisor 数据卷落地 |
| `docs/task-guest-syspkgs.md` | Alpine 发行版包铺设与 sqlite/curl/python3 验证 |
| `docs/task-winposix.md` | winposix 抽取与 RVVM 切到单一 POSIX-on-Win32 语义层 |
| `docs/task-publish-test.md` | `tools/publish-TEST.py` 设计决策、qcmd TEST 环境与实测记录 |

## 修复史

| 文件 | 内容 |
|---|---|
| `docs/fix-host-info-exposure.md` | C1–C8 修复的现象/根因/修法/验证/遗留 |
| `docs/fix-userland-purge-silent-failure.md` | `us rm --purge` 吞错与定向删卷修复 |
| `docs/fix-userland-hart-registration.md` | userland hart 未入 `machine->harts` 导致每次 fork 漏 16 MiB |
| `docs/fix-userland-pty-req.md` | guest ioctl 请求号符号扩展与 pty fd stat 身份修复 |
| `docs/fix-userland-tty-cc.md` | 空闲提示符 ^C、行规程与信号 handler 修复 |
| `docs/fix-userland-broken-pipe-and-signal-status.md` | 断管 EPIPE 与信号终止 wait 状态修复 |
| `docs/fix-userland-sendfile-tmpfs.md` | sendfile 不认 memfs fd 导致丢开头 32K |
| `docs/fix-userland-kill-family.md` | `kill` 家族查找与 reparent 根丢失修复 |
| `docs/fix-userland-orphan-lifetime.md` | 孤儿进程 `/proc`、kill 可达性与 wait 状态修复 |
| `docs/fix-userland-sigaltstack-args.md` | `sigaltstack` 参数读错导致 faulthandler 破坏 `.rodata` |
| `docs/fix-fcntl-record-locks.md` | SQLite unix VFS 记录锁模拟与 SSH 回归修复 |

## 教训与测试

| 文件 | 内容 |
|---|---|
| `docs/hist-lessons.md` | 大 C 单文件改动、Windows 构建/运行、合成 VFS、外部工具数据质量、调试与测试纪律 |
| `docs/test-timing.md` | 关键测试实测耗时与本量级参考 |

## 工具

### 客户 CLI

| 脚本 | 内容 |
|---|---|
| `tools/us.py` | 云服务客户 CLI：auth/list/inspect/start/restart/stop/exec/logs/tail/cat/volume/health；`--json` 契约、固定退出码与 request_id；默认 `127.0.0.1:8800` / `sk-test` |
| `tools/us_selftest.py` | mock 云 API 契约自测：信封、错误映射、退出码、卷原始字节路径 |
| `tools/us_adapter.py` | 单机最小云 API adapter：静态 token，把 `/v1/*` 映射到 supervisor API，统一信封与 request_id |
| `tools/us_adapter_selftest.py` | CLI → adapter → mock supervisor 端到端自测 |
| `tools/us` / `tools/us.cmd` | 直接命令入口：POSIX shell / Windows cmd 调用 `tools/us.py` |
| `tools/StartService.bat` | Windows 运行入口 shim；只转发到 `tools/start_service.py` |
| `tools/start_service.py` | 运行时入口：从安装目录自动定位 release、校验 dist 布局并启动 supervisor + adapter |

### 构建入口与沙箱辅助

| 脚本 | 内容 |
|---|---|
| `build_virtpass.ps1` | 仓库根构建入口；`-Target win32` 等目标 |
| `tools/build_outside_sandbox.bat` | 经 `qcmd exec` 在沙箱外跑 `mingw32-make %*` |

### 端到端驱动（跑真 guest，按 run 隔离；不能并行）

| 脚本 | 内容 |
|---|---|
| `tools/ash_e2e.ps1` | 一个 `ash --serve` + 多个 `ash` 客户端 |
| `tools/session_e2e.ps1` | `vpsessiond` 作 run root + 多客户端；`-Multi` 共享文件检查仍 FAIL |
| `tools/ash_drive.ps1` | 驱动 ash core 的辅助脚本 |
| `tools/ash_sock.ps1` | 指向某端口上 core 的宿主端辅助 |
| `tools/jobctl_e2e.ps1` | 作业控制时序；`-Scenario` 选择信号/时序场景 |
| `tools/procfs_e2e.ps1` | `ps`/`top`/`/proc` 端到端 |
| `tools/mount_e2e.ps1` | `mount(2)`/`umount2(2)`/`proc/mounts` |
| `tools/memfs_e2e.ps1` | tmpfs 挂载字节路径 |
| `tools/memfs_root_e2e.ps1` | 无 rootfs 的 run：bundle 落进 run 自己的内存 fs |
| `tools/openssh_e2e.ps1` | guest sshd + guest ssh 客户端 |
| `tools/sshd_crash_e2e.ps1` | core 在 sshd privsep 会话中自尽的回归 |
| `tools/android_console.ps1` | 从 PC 驱动 Android 宿主里 guest 的控制台 |

### 宿主侧自测

| 脚本 | 内容 |
|---|---|
| `tools/memfs_selftest.ps1` | `rvvm_memfs` 自身检查 |
| `tools/hostfs_selftest.ps1` | `rvvm_hostfs` 对真实宿主目录检查 |
| `tools/fs_selftest.ps1` | `rvvm_fs` 抽象一致性检查 |
| `tools/pgt_smoke.ps1` | 覆盖经翻译指针写入 guest RAM 的 syscall 路径 |
| `tools/pgt_mem_probe.ps1` | 采样 guest run 持有多个长生命周期子进程时的内存 |
| `tools/pgt_mem_probe_selftest.ps1` | 证明上面探针自己的检查会触发 |

### ABI / 构建门禁

| 脚本 | 内容 |
|---|---|
| `tools/axis_a_by_abi.ps1` | syscall 出参分类与 dispatch 表一致性 |
| `tools/axis_a_by_abi_selftest.ps1` | 上述门禁的变异测试 |
| `tools/axis_android_sources.ps1` | NDK 与 make 构建源码集合一致性 |
| `tools/axis_android_sources_selftest.ps1` | 上述门禁的变异测试 |

### supervisor 管理面

| 脚本 | 内容 |
|---|---|
| `tools/supervisor/supervisor.py` | daemon：SQLite 状态机、reconcile、HTTP API、ws 终端桥、实例密钥与卷管理 |
| `tools/supervisor/web/` | 极简 web 面板：终端 / DATA / 日志 Tabs 与属性视图 |
| `tools/supervisor/us.py` | CLI：list/start/inspect/exec/logs/tail/cat/volume/health/doctor |
| `tools/supervisor/trayctl.ps1` | 托盘 supervisor 的 stop/restart 行为 |
| `tools/supervisor/ws_smoke.py` | ws 终端桥冒烟 |
| `tools/supervisor/selftest.py` | supervisor fast/full 自测 |
| `tools/supervisor/vm.py` | 像 `bash` 一样用实例：`vm`、一次性 `-c`、`--list` |

### 打包 / 生成 / 安装

| 脚本 | 内容 |
|---|---|
| `tools/pack_apps.py` | 打 `apps.tar.gz` |
| `tools/pack_system.py` | 打 system 层，可按 APKINDEX 铺发行版包 |
| `tools/pack_sdk.py` | 生成/校验 guest 交叉编译 sysroot |
| `tools/publish-TEST.py` | 发布本机 `dist/TEST/` 不可变快照，含校验与回滚 |
| `tools/install_file.py` | `install -m MODE SRC DST` 的跨平台替代 |
| `tools/gen_gl_abi.py` | 生成 VirtPass GL 头、stub 与 win32 dispatch 表 |
| `tools/gen_stub_notimpl.py` | 生成 SDK 未实现桩源码 |
| `tools/audit_gl_ptr.py` | 审计 GL 指针分类 |

## 工作流

| 工作流 | 适用场景 |
|---|---|
| `workflows/wf-build-and-test-win32.md` | Windows 构建 VirtPass/userland 并用 e2e 验证 |
| `workflows/wf-debug-userland-fd.md` | guest fd 与宿主句柄不同步：EBADF、会话无输出、fork/exec 后失效 |
| `workflows/wf-security-hardening-batch.md` | guest/宿主边界安全批量修复 |
| `workflows/wf-guest-persist-run-hook.md` | 给 vpshhd 加 `/persist/run.sh` 启动钩子 |
| `workflows/wf-winposix-extract.md` | 维护 winposix 抽取并让 RVVM 单一依赖它 |
| `workflows/wf-publish-test.md` | 用 `tools/publish-TEST.py` 发布 TEST 快照 |

## 技能

| 文件 | 用途 |
|---|---|
| `skills/userland-vm/SKILL.md` | 唯一 Skill：客户路径用 `us` 操作实例/日志/卷，维护者路径保留 supervisor/ssh 调试配方 |
| `C:\Users\linswin\.agents\skills\userland-vm\SKILL.md` | harness 加载副本；须与仓库副本一致 |

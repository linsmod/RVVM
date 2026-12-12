# tools 索引

> 兼容入口：统一索引已迁到根目录 `TOC.md`。新增或移动工具请更新 `TOC.md`；本文件保留旧引用。

`tools/` 是受 Git 管理的脚本目录（构建入口 `build_virtpass.ps1` 在仓库根）。
所有脚本假定从仓库根执行、产物在 `release.windows.x86_64/`。

## 客户 CLI

| 脚本 | 内容 | 备注 |
|---|---|---|
| `us.py` | 云服务客户 CLI：`auth/list/inspect/start/restart/stop/exec/logs/tail/cat/volume/health`、`auth --logout` | 默认 `http://127.0.0.1:8800` / `sk-test`；公开帮助只含业务语义；`--json` 固定信封、退出码与 request_id |
| `us` / `us.cmd` | 直接命令入口：POSIX shell / Windows cmd | 把 `tools/` 加入 PATH 后可直接敲 `us ...`；发布包随客户 CLI 一起交付 |
| `us_selftest.py` | mock 云 API 契约自测（23 checks） | `python tools/us_selftest.py --probe`，无真实云/guest 依赖；实测约 3.3 s |
| `us_adapter.py` | 单机最小云 API adapter：静态 token，把 `/v1/*` 映射到现有 supervisor API | 默认监听 `127.0.0.1:8800`；cloud/supervisor 默认同用 `sk-test`，旧 daemon 用 `--supervisor-token`/`US_SUPERVISOR_TOKEN` 覆盖；无租户体系 |
| `us_adapter_selftest.py` | CLI → adapter → mock supervisor 自测（9 checks） | `python tools/us_adapter_selftest.py --probe`，实测约 2.3 s |
| `StartService.bat` | dist 根目录的 Windows 运行入口 shim | 只负责 `python tools\start_service.py %*`；实际逻辑在 Python |
| `start_service.py` | 运行时入口：安装目录定位、dist 校验、启动 supervisor + adapter | 单 token `sk-test`；`--probe` 只校验并打印计划；日志落 dist 根 |

## 端到端驱动（跑真的 guest，按 run 隔离）

| 脚本 | 内容 | 备注 |
|---|---|---|
| `ash_e2e.ps1` | 一个 `ash --serve`（= 一个 run）+ 多个 `ash` 客户端 | 会话/控制台基础链路 |
| `session_e2e.ps1` | `vpsessiond` 作 run root + 多个客户端；含日志落盘断言 | `-Multi` 第二个 session 的共享文件检查仍 FAIL，见 `../issues/INDEX.md` |
| `ash_drive.ps1` | 驱动 ash core 的辅助脚本 | 被 e2e 复用 |
| `ash_sock.ps1` | 指向某个端口上 core 的宿主端 | 辅助 |
| `jobctl_e2e.ps1` | 作业控制时序：`-Scenario {sigint,sigtstp,fg-resume,fg-again,bg,killpg,killpg-cont,wait-bg,wait-int}` / `all`；`-NoJit` 走解释器路径 | 管道复现不了「命令运行中按键」，必须用它 |
| `procfs_e2e.ps1` | `ps`/`top`/`/proc` 端到端（22 checks） | |
| `mount_e2e.ps1` | `mount(2)`/`umount2(2)`/`/proc/mounts` | |
| `memfs_e2e.ps1` | tmpfs 挂载真的提供字节 | |
| `memfs_root_e2e.ps1` | 无 rootfs 的 run：bundle 落进 run 自己的内存 fs | |
| `openssh_e2e.ps1` | guest sshd + guest ssh 客户端，一个 run | socketpair/fork/close 最重的用户 |
| `sshd_crash_e2e.ps1` | core 在 sshd privsep 会话中自尽的回归 | |
| `android_console.ps1` | 从 PC 驱动 Android 宿主里 guest 的控制台（loopback 字节管道，adbd 分帧） | 需 adb 与已启动的 APK |

## 宿主侧自测（不开 guest）

| 脚本 | 内容 |
|---|---|
| `memfs_selftest.ps1` | `rvvm_memfs` 自身检查（纯数据结构） |
| `hostfs_selftest.ps1` | `rvvm_hostfs` 对真实宿主目录的检查 |
| `fs_selftest.ps1` | 同一组操作分别问两种 fs（`rvvm_fs` 抽象的一致性） |
| `pgt_smoke.ps1` | 覆盖经翻译指针写入 guest RAM 的 syscall 路径 |
| `pgt_mem_probe.ps1` | 采样 guest run 持有 N 个长生命周期子进程时的内存 |
| `pgt_mem_probe_selftest.ps1` | 证明上面那个探针自己的检查会触发 |

## ABI / 构建门禁

| 脚本 | 内容 |
|---|---|
| `axis_a_by_abi.ps1` | 核对 syscall 出参分类与 dispatch 内那张表一致 |
| `axis_a_by_abi_selftest.ps1` | 变异测试：证明该门禁**能**失败（从没失败过的门禁没有信息量） |
| `axis_android_sources.ps1` | NDK 构建与 make 构建编译的是否同一批 RVVM 源码 |
| `axis_android_sources_selftest.ps1` | 上述门禁的自测 |

## 管理面（userland as service 预览）

| 脚本 | 内容 |
|---|---|
| `supervisor/supervisor.py` | userland supervisor daemon：`rvvm_ash --serve` 实例的起停/清单/日志/审计，SQLite 状态机 + reconcile；含 ws 终端桥（stdlib RFC6455 → `ssh -tt`）与实例密钥管理；**持久卷**（`<data-root>/volumes/<label>-<uuid>` → `--data-dir` → guest `/persist`，`<dir>.lock` 单写者，`--data-root` 默认 `%LOCALAPPDATA%\rvvm-supervisor`）。**仅标准库**。API/WS 始终要求 token（无则自动生成到 `runtime/supervisor/token`），API 不回绝对宿主路径；**状态库默认 `<data-root>/supervisor.db`**（旧 per-release DB 首启迁移一次），重启/换树自动恢复。新增只读 `GET /api/doctor`、`stage` 启动阶段与带 `code`/`hint` 的错误响应。设计与用法见 `../docs/design-userland-supervisor.md` §4.3 |
| `supervisor/web/{index.html,style.css,app.js}` | 极简 web 面板：顶部 action bar、左实例列表、中 `终端|DATA|日志` Tabs、右属性、底部状态栏；DATA 是实例数据卷的只读浏览器；错误提示带修法，实例列表/状态栏显示 daemon 的真实启动阶段。原生三文件，无构建链 |
| `supervisor/us.py` | 上面的 CLI：`us list/start NAME --data DATA_NAME/inspect <name|uuid> [字段]/rename <name|uuid> NAME/restart <name|uuid>/stop/rm --purge/logs/exec/volumes/prune --yes/health/doctor`（doctor 只读体检并显示修法，不打印 token）；**名字必填、端口不参与寻址**，start/restart 打印含 uuid 的 JSON，token 从 flag/env/token 文件解析 |
| `supervisor/trayctl.ps1` | 托盘命令 `userland supervisor`（short id `7aec2859`）的 stop/restart 行为：按命令行识别 7911 上的 supervisor 进程，非 supervisor 占用端口直接报错、不误杀；`taskkill /T /F` 杀 daemon 及其 core；restart 停完再 `quickcmd run-job 7aec2859`，并等新进程真正起来才返回成功。已通过 `quickcmd update` 配到 `--stop-command` / `--restart-command`，`--stop-timeout 20` |
| `supervisor/ws_smoke.py` | ws 终端桥冒烟：`python ws_smoke.py <name|uuid> [token]`，握手 → 发命令 → 收 pty 回显 → `WS-BRIDGE-OK`；无 token 时退出 2 |
| `supervisor/selftest.py` | supervisor 自测：fast 档（名字/uuid/inspect/改名/只读卷浏览器/静态资源/生命周期/doctor/错误码/hint/stage），`--full` 再加 guest 侧 hostfs/statfs/inode/uptime 等；独立 release + 临时 daemon/DB/数据根。本机 2026-12-08 实测 13.6s / 22.2s，见 `../docs/test-timing.md` |
| `supervisor/vm.py` | `vm`：像 `bash` 一样用实例——`vm` 进交互 shell，`vm -c "cmd"` 一次性执行（退出码透传），`vm --list` / `--name <name|uuid>` / `--start NAME`；端口不是选择器，ssh 直连实例端点，token/key 与 `us.py` 同一套解析。`vm.cmd` 是挂 PATH 的包装（本机已装到 `C:\Users\linswin\.local\bin\vm.cmd`） |

Agent 侧的完整用法（起实例、`us` 各子命令、ssh 的两种拼法、交互式 pty 测试配方、已知坑）
在仓库里有一份：`skills/userland-vm/SKILL.md`；本机同时安装到
`c:/Users/linswin/.agents/skills/userland-vm/SKILL.md` 供 harness 直接加载，两份保持一致。

## 打包 / 生成 / 安装

| 脚本 | 内容 |
|---|---|
| `build_outside_sandbox.bat` | 经托盘宿主（`qcmd exec`）在**沙箱外**跑 `mingw32-make %*`：沙箱注入 `tsbx.dll` 会让 MSYS2 GCC 的 `cc1.exe` 一启动就崩（`0xC00004BC`，无诊断）。输出 `tmp\build-outside.log`，退出码 `tmp\build-outside.done`。用法见 `../workflows/wf-build-and-test-win32.md` |
| `pack_apps.py` | 打 `apps.tar.gz`（`apps/<id>.vapp`） |
| `pack_system.py` | 打 system 层（源 basename → guest 路径）；`--pkgs curl,sqlite,python3` 按 Alpine 镜像的 APKINDEX 解析依赖并把发行版 riscv64 包铺进同一层（`--cache` 落盘，重打不必联网）。默认集合见 `project.mk` 的 `SYS_PKGS` |
| `pack_sdk.py` | 生成 guest 交叉编译 sysroot（头文件 + pkg-config + 链接名）：`--out <release>/guest-sdk`；链接用的 `.so` 从 `bundle/system.tar.gz` 复制，头文件按 APKINDEX 解析（镜像上已删的版本回退到当前版本并在 `sdk.stamp` 记 `drift`）；`--check --out <dir>` 校验与 bundle 仍匹配。配合 `project.mk` 的 `GUEST_SDK=` 使用 |
| `publish-TEST.py` | 跨平台发布脚本（仅标准库）：把 Win32 产物（host exe + `bundle/` 三个 tar.gz + `guest-sdk`）发布到 `dist/TEST/<version>/` 不可变快照，写 `manifest.json` + `SHA256SUMS`，`current.json` 指向最新，支持 `--verify` / `--rollback` / `--list` / `--probe`；发布后可 PUT 唯一 Skill MD 到直接 URL `http://<host>/SKILL.md`，GET 回读校验并把 URL 记入 `current.json`。用法见 `../workflows/wf-publish-test.md` |
| `install_file.py` | `install -m MODE SRC DST` 的跨平台替代 |
| `gen_gl_abi.py` | 生成 `include/virtpass/vp_gl.h`、`src/virtpass/vp_gl_stub.c` 与 win32 dispatch 表 |
| `gen_stub_notimpl.py` | 生成 SDK 的「未实现」桩源码 |
| `audit_gl_ptr.py` | 审计 GL 指针分类 |

## 约束与坑

- **`*_e2e.ps1` 不能并行**：脚本按进程名 `Stop-Process -Force`，并发会互相误杀（曾把 `test_std` 杀成 `EXIT=-1`）。
- guest sample 的 cwd 必须是 `release.*` 目录（相对路径按进程 cwd 解析）。
- 断言抓脚本自己的 `PASS/FAIL`/`checks` 行；`jobctl_e2e` 按 scenario 输出，没有统一 `PASS` 字样。
- `jobctl_e2e` 偶发 `SEND-FAILED ... 管道正在被关闭`：guest 已退出后脚本仍写 stdin 的时序噪音，判据看 guest 输出。

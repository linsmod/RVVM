# wf-build-and-test-win32

Windows 上构建 VirtPass 宿主 + userland 部分，并用端到端驱动验证。

## 适用条件

- 改动落在 `src/core/rvvm_user*.{c,h}`、`src/core/rvvm_{fs,memfs,hostfs}*`、`src/util/utils.c`、
  `src/virtpass/win32-host/*`、`include/`、`src/virtpass/guest-samples/*`。
- 需要「真的跑起 guest 并观察行为」（不是纯数据结构改动，后者用 `tools/memfs_selftest.ps1` 更快）。

不适用：Android 侧（`-Target apk` + `adb`，见 `../quick_cmds.txt`，注意其 `--assets` 已过期）、
WSL 形态的有状态会话（见 `../ash_wsl_stateful_design.md`）。

## 前置

- PowerShell Core（`pwsh`）。**不要用 heredoc**（`<<`）。
- 工具链由 `build_virtpass.ps1` 自己定位（mingw32-make 等），不需要预先配 PATH。
- 当前工作区必须没有正在运行的 `rvvm_winhost_x86_64.exe` / `rvvm_ash_x86_64.exe`
  —— Windows 上运行中的 exe 被锁，relink 会报 `Permission denied`。自己起的临时
  `rvvm_user_x86_64.exe` 同样锁文件：构建前先确认没有残留（`Get-Process rvvm_user_x86_64`）。

### 沙箱里 cc1.exe 崩溃时怎么构建

宿主沙箱（注入 `tsbx.dll`）会让 MSYS2 GCC 15 的 `cc1.exe` / `cc1plus.exe` / `lto1.exe`
一启动就崩，退出码 `0xC00004BC`、没有任何诊断，`make` 只打印 `[CC] xxx.c` 然后 `Error 1`。
判别：`cc1.exe --version` 返回 127；`cc --version`、`as --version`、`collect2`、`cmake`、`zig`
都正常；`ldd cc1.exe` 里有 `tsbx.dll`。

绕法（经托盘宿主，沙箱外执行）：

```powershell
qcmd exec --workdir H:\github_repos\RVVM -- "tools\build_outside_sandbox.bat bin -j8"
```

`tools\build_outside_sandbox.bat` 自己前置 `C:\msys64\mingw64\bin` 和 zig 目录（可用
`ZIG_DIR` 覆盖）、`cd /d` 到仓库、把 `make %*` 输出写 `tmp\build-outside.log`、退出码写
`tmp\build-outside.done`——`qcmd exec` 是异步的，靠这个文件判完成。
或者关掉沙箱后用普通 `pwsh ./build_virtpass.ps1 -Target win32`。

## 命令

```powershell
# 1. 先清掉残留实例（这是重新构建前的固定动作，不是可选项）
Get-Process rvvm_winhost_x86_64,rvvm_ash_x86_64 -ErrorAction SilentlyContinue | Stop-Process -Force

# 2. 构建（唯一入口；规则都在 Makefile + project.mk 里）
pwsh ./build_virtpass.ps1 -Target win32 -Jobs 8
#    -Target all|win32|apk|android|assets|dist|jni|sdk|clean
#    -Clean 只在需要时加；额外 make 参数直接跟在后面（如 USE_RVJIT=0）
#    默认 GUEST_DEBUG=0：guest ELF 优化并 strip，bundle 不带宿主构建路径；
#    需要 guest 行表调试时追加 GUEST_DEBUG=1。

# 3. 只编单个目标（省时）
mingw32-make release.windows.x86_64/rvvm_winhost_x86_64.exe -j8

# 4. 跑：guest 只作为 bundle 里的 app 包启动
./release.windows.x86_64/rvvm_winhost_x86_64.exe --app test_cli
printf 'ls /\nexit\n' | ./release.windows.x86_64/rvvm_winhost_x86_64.exe --app test_cli

# 4a. 不启动 supervisor/ssh，直接用 rvvm_user 跑一个 guest ELF（trace 最直观）
#     默认 prefix 是 <exe>\runtime\rootfs；-prefix 可指向任意已装好的根
$env:RVVM_TRACE='fd'      # 或 sys/all
$env:RVVM_VERBOSE='1'
.\release.windows.x86_64\rvvm_user_x86_64.exe /bin/busybox echo hi
.\release.windows.x86_64\rvvm_user_x86_64.exe /bin/busybox sh -c "echo via-sh-c"
.\release.windows.x86_64\rvvm_user_x86_64.exe -prefix <rootfs> /data/app/probe_fcntl_lock/bin/probe_fcntl_lock.exe
# 脚本模式也可以从 stdin 喂：
('echo piped-$((2+3))' + "`n" + 'exit' + "`n") | .\release.windows.x86_64\rvvm_user_x86_64.exe /bin/ash

# 4b. 会话模式：起 core 监听 7900，再用 ssh 连（tinyssh 链路）
#     清 rootfs 与 run 下的日志，否则上一轮的会话状态会干扰观察
Remove-Item -Recurse -Force release.windows.x86_64/runtime/rootfs -ErrorAction SilentlyContinue
Remove-Item release.windows.x86_64/runtime/run/*.log -ErrorAction SilentlyContinue
Start-Process .\release.windows.x86_64\rvvm_ash_x86_64.exe -ArgumentList '--serve' `
  -RedirectStandardError "$env:TEMP\core.err" -WindowStyle Hidden
Start-Sleep 25
ssh -p 7900 -o StrictHostKeyChecking=no -o UserKnownHostsFile=NUL 127.0.0.1 "echo HELLO"

# 5. 诊断开关（trace 走 stderr，不是 guest stdout）
$env:RVVM_TRACE='path'          # 或 'fd' | 'sys' | 'all'
$env:RVVM_VERBOSE='1'           # loglevel 提升到 INFO
$env:RVVM_LOG_FILE="$env:TEMP\run.log"
$env:RVVM_LOG_RING_DUMP="$env:TEMP\ring.log"

# 6. 内存看增量（commit=泄漏指标，ws=驻留）
$m = Get-Process rvvm_ash_x86_64
'{0:N1} MiB commit, {1:N1} MiB ws' -f ($m.PrivateMemorySize64/1MB), ($m.WorkingSet64/1MB)
```

guest 是 bundle 里的 app 包（`apps.tar.gz -> apps/<id>.vapp`，入口与参数取自 `meta.json`）；
`--guest` / `--direct` / `RVVM_ASH_SHELL` 这类按路径跑 ELF 的门已不存在。现状见 `../docs/arch-virtpass.md`。

## 非交互驱动

`rvvm_winhost` 是 console 应用，stdin 会泵进 guest 控制台（等 guest 真正启动后才开始读），
guest stdout = 进程 stdout，guest 退出码 = 进程退出码，所以普通场景用管道即可。

**例外**：需要「命令运行中按键」时序的作业控制（`^C`/`^Z`/`jobs`/`fg`）管道复现不了，
用 `tools/jobctl_e2e.ps1 -Scenario {sigint,sigtstp,fg-resume,fg-again,bg,killpg,killpg-cont,wait-bg,wait-int}`。
该驱动是 **output-event driven**：增量读 socket，用 `Expect-Pattern`/`Expect-Newlines`/`Expect-Offset`/`Expect-Quiet`
推进，取代固定 sleep；裸 `sleep`/`wait` 无输出时用 `Expect-Quiet` settle。`-ShowRate` 打印每秒到达字符数直方图，
失败时 dump 换行 offset。旧的固定间隔 `Process.StandardInput` 模式已弃用。

## 验证

按「越靠近改动越小」的顺序串行跑（**这些脚本彼此不能并行**）：

| 改动面 | 驱动 |
|---|---|
| procfs / `ps` / `top` | `pwsh ./tools/procfs_e2e.ps1` |
| 挂表 / `mount(2)` | `pwsh ./tools/mount_e2e.ps1` |
| memfs 字节路径 | `pwsh ./tools/memfs_e2e.ps1`、`tools/memfs_root_e2e.ps1` |
| 会话 / 控制台 | `pwsh ./tools/session_e2e.ps1`、`tools/ash_e2e.ps1`（**2026-11-18 当前离线环境 22 项全 FAIL，`git stash` 后基线同样，见 `../issues/INDEX.md`**） |
| 作业控制（信号/时序） | `pwsh ./tools/jobctl_e2e.ps1 -Scenario all`（`-NoJit` 走解释器） |
| socket/fork 重载 | `pwsh ./tools/openssh_e2e.ps1` |
| fs 抽象层 | `pwsh ./tools/fs_selftest.ps1`；纯结构用 `memfs_selftest.ps1` |
| 翻译指针写 guest RAM | `pwsh ./tools/pgt_smoke.ps1` |

全览与各脚本用途见 `../tools/INDEX.md`。

### supervisor 管理面产品化改动（2026-12-08 实战）

适用：只改 `tools/supervisor/{supervisor.py,us.py,web/*,selftest.py}`，不动宿主 C 源码。
前置：用独立 release 树 `release.test.windows.x86_64`、独立 daemon 端口（7912）与临时 DB/数据根，
不要在用户正在用的 7911 daemon 上试。

```powershell
python -m py_compile tools/supervisor/supervisor.py tools/supervisor/us.py tools/supervisor/selftest.py
node --check tools/supervisor/web/app.js
python tools/supervisor/selftest.py --release release.test.windows.x86_64 --daemon-port 7912
python tools/supervisor/selftest.py --release release.test.windows.x86_64 --daemon-port 7912 --full
python tools/supervisor/us.py doctor
```

经验：

- 给 API 加新字段必须同步三处：实例视图、`inspect` 字段白名单、Web 渲染与 selftest；
  本次 `stage` 漏了 `INSPECT_FIELDS`，fast 档立刻报 400。
- selftest 的 HTTP helper 要保留 4xx 响应体，否则无法断言 `code`/`hint`；本次首跑因此误报 2 项。
- 进度用 daemon 写 DB 的事实；前端 3 秒轮询能在同步 POST 未返回时看到 `waiting_ready`。
- 本次实测 fast 13.6s、full 22.2s，均高于历史值；耗时记入 `../docs/test-timing.md`。

退出条件：fast/full 全绿，`us doctor` 在测试 daemon 上 OK，临时进程与目录已清理。

### 给 guest 程序准备第三方库头文件（guest-sdk，2026-12-09）

`zig cc` 只带 musl 自己的头文件，`#include <curl/curl.h>` 或 `<sqlite3.h>` 会直接失败。
运行时库本来就在 bundle 里（`usr/lib/libcurl.so.4`、`libsqlite3.so.0`），缺的只是编译期的头。

```powershell
# 生成（默认 curl-dev + sqlite-dev；--cache 复用 bundle 的 apk 缓存，不必重下）
python tools/pack_sdk.py --out release.test.windows.x86_64/guest-sdk `
    --cache release.test.windows.x86_64/bundle/.apkcache

# bundle 重打后校验 sysroot 是否仍然匹配
python tools/pack_sdk.py --check --out release.test.windows.x86_64/guest-sdk
```

- 链接用的 `libcurl.so` / `libsqlite3.so` 是从 `bundle/system.tar.gz` **复制**的，不是另下一份：
  链接时记下的 SONAME 必须就是 guest 运行时加载的那个。
- 头文件按 bundle 同期的 APKINDEX 解析；镜像只保留当前版本，已删的包回退到线上版本并在
  `sdk.stamp` 记 `drift`（2026-12-09 实测：openssl-dev 3.5.10、zstd 1.6.0，bundle 是 3.5.9、1.5.7）。
- 产物约 13 MB，只在宿主侧，**不进 bundle**。
- 用法：`mingw32-make ... GUEST_SDK=<dir>` 会给所有 guest ELF 加上
  `-I<dir>/usr/include -L<dir>/usr/lib`；链接这些库的程序必须**动态链接**
  （bundle 里是 `.so`，没有 `.a`）。pkg-config 用
  `PKG_CONFIG_LIBDIR=<dir>/usr/lib/pkgconfig PKG_CONFIG_SYSROOT_DIR=<dir>`，
  不要用 `PKG_CONFIG_PATH`（会把宿主 msys64 的 `.pc` 混进来）。
- 冒烟：`curl_version()` + `sqlite3_libversion()` 编成 riscv64 ELF，在 guest rootfs 里跑，
  实测输出 `libcurl/8.23.0 ...`、`sqlite=3.53.4`。

### 用 supervisor 验证构建产物（2026-12-09 实战）

适用：构建了新的 `rvvm_ash` / bundle 要在实例里验证；或改的是 `src/core/rvvm_user*`、
guest samples，需要端到端跑一次。日常使用（起/用/收实例）见 `skills/userland-vm/SKILL.md`。

- **daemon 和 core 用的是 exe 本体，不会热更新**：改完 C 代码先重建 release 树，再
  `us start`。构建目录必须带 `bundle/` 才算可用；只编了 `bin` 的目录 daemon 会跳过。
- 别用 `release.` 开头命名一次性试验树：daemon 会自动发现 `release.*`，不合格的会被跳过
  并写日志（能跑，但会让人以为选错了树）。
- supervisor 的启动参数会随源码演进（例如新增 `--run-dir`）：core/supervisor 没一起重建时，
  旧 exe 会以 `unexpected argument '--run-dir'` 立刻退出，`us start` 很快报
  `core exited before sshd was ready`，实例日志里就是那条 usage。
- guest 二进制默认 strip（`GUEST_DEBUG=0`）；要 guest 行表按本文开头的构建命令追加
  `GUEST_DEBUG=1`。
- selftest：`python tools/supervisor/selftest.py --probe --release <test tree>`（约 18 s），
  `--full` 加 guest 段（约 26 s）。**它会调用 `prune --yes`**：该树 `runtime/roots/` 下
  所有停止实例的 rootfs 目录（凡 DB 里没有活端口记录的）都会被删掉——用专门的试验树，
  别拿有你要保留的停止实例的树去跑。只改 supervisor 时先跑
  `python -m py_compile tools/supervisor/supervisor.py tools/supervisor/us.py tools/supervisor/selftest.py`
  和 `node --check tools/supervisor/web/app.js`。
- 已知测试噪音（与改动无关）：`--memfs` 形态起不来；`tools/*_e2e.ps1` 在本机大面积 FAIL
  （与 stash 基线一致）；`test_jobctl` 的 ctty 段 8 项基线 FAIL；`test_std` 的
  `a dup(2) of stdout keeps its /proc link name` 是基线 FAIL；Windows 上 `statx` 返回 ENOSYS。
- 实例启动失败先看退出码：`(exit code 5)` 是宿主侧终止（daemon 已不在活着的会话里），
  不是 core 或 bundle；证据与复现见 `../issues/INDEX.md` 的 `[supervisor] [env]` 条。

## 坑（都是实际踩过的）

- `third_party/tinyssh` 显示 193 个 `T`（typechange）不是真改动：upstream 的 symlink（`120000`，如根目录 `int*_optblocker.c -> cryptoint/…`、`tests/* -> ../…`）被当初的克隆工具解引用成了实体文件，diff 形态是「1 行链接目标 → 整文件内容」。2026-11-18 已修复：本机可建 symlink（Dev Mode）且子模块 `core.symlinks=true`，对这批路径 `git checkout --` 恢复成真 symlink 后，子模块状态 0 行；tinysshd 按显式清单直接编译这些路径，重建产物逐字节同尺寸、会话链路验证通过。若在无 symlink 权限的环境遇到同一噪音，用 `git ls-files -s` 过滤 `120000` 后 `update-index --skip-worktree` 遮罩（不重建 checkout，保留解引用内容）。
- relink 报 `Permission denied` ⇒ 有 exe 在跑，先 `--shutdown` / `Stop-Process`。
- `runtime/ash-core.lock` 被残留 core 持有 ⇒ guest sample 退出码 `-1`、无输出。先想环境（锁、端口、残留进程），再想代码。
- guest 相对路径相对**进程 cwd**，不是 exe 目录 ⇒ 用工具的 `workdir` / 绝对路径。
- 脚本按进程名 `Stop-Process` ⇒ 不能并发，也不要和手工跑的 ash 用例混在一起。
- `-c` 客户端会连到**已存在**的 core，环境变量传不进去 ⇒ 要 trace 就显式起一个带 trace 的 core 并把 stderr 重定向到文件。
- trace 在 stderr，不在 guest stdout（guest 自己的输出才是 stdout）。
- host 侧只准用 `rvvm_log()`/`RVVM_LOGx()`，写 stdout 会污染 e2e 正在读的 transcript。
- `--serve` 起 core 前不清理 `runtime/rootfs` ⇒ 读到上一轮残留的会话状态；清理 `runtime/run/*.log` 才能看新一轮日志。
- e2e 大面积 FAIL 且 console / daemon log 全空 ⇒ 先怀疑 core 根本没起来。用 `git stash` 跑一次基线对照，能区分「自己的改动」与「环境问题」，不要直接改代码。

## 退出条件

- 受影响的驱动全绿，且失败不在「已知问题」清单里（`../issues/INDEX.md`）。
- 没有新增的残留进程 / 锁文件 / runtime 目录垃圾。
- 清理一次性脚本与调试输出，登记新工具到 `../tools/INDEX.md`。

## 执行经验与改进意见

- 2026-11-17 bootstrap：本文命令来自 `build_virtpass.ps1` 的 `.SYNOPSIS` 与原根目录 `DEV.md`（已拆入
  `../docs/arch-virtpass.md` 与本文件）、`../docs/hist-lessons.md`；
  **本轮未实际执行构建或 e2e**，首次执行后请把实际耗时与失败点补进来。
- 2026-11-18 实测（fd 所有权相关改动）：`mingw32-make bin`、`mingw32-make system-assets pack-system` 可用；
  `--serve` + `ssh -p 7900` 能复现会话链路；`pwsh ./tools/session_e2e.ps1` 在本环境 22 项全 FAIL，
  与 `git stash` 后的基线完全一致（core 未起来）——**该脚本在本环境不具备回归能力**，已登记 `../issues/INDEX.md`。
  耗时未记录：端到端未能跑通。
- 待补：把这些驱动收进一个 `test-all` 目标（AGENTS「测试」条款要求），并记录到 `../docs/test-timing.md`。
- 会话链路的 fd 层定位方法见 `wf-debug-userland-fd.md`，不要在本文件里重复。

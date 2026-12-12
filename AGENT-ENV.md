# AGENT ENV

本文件放环境、工具链、常用命令和已验证的环境坑；行为规则在 `AGENTS.md`，文档导航在 `TOC.md`。

## 机器与常用工具

- 平台：Windows（win32），工作目录 `H:\github_repos\RVVM`。
- Shell：PowerShell 7+ / Git Bash。PowerShell 不支持 heredoc（`<<`）。
- 常用工具：Python 3（仓库工具多为标准库）、Node（检查 `tools/supervisor/web/app.js`）、`pwsh`、`mingw32-make`、zig。
- 托盘宿主 CLI：`C:\Users\linswin\.local\bin\qcmd.cmd`；`qcmd host status` 应返回 `qchost: online`。
- 发布快照：`dist/TEST/`（被 Git 忽略）；当前指针 `dist/TEST/latest`。

## 构建

唯一入口：

```powershell
pwsh ./build_virtpass.ps1 -Target win32 -Jobs 8
```

- `-Target` 支持 `all|win32|apk|android|assets|dist|jni|sdk|clean`；额外 make 参数直接跟在后面。
- 默认 `GUEST_DEBUG=0`：guest ELF 优化并 strip；需要 guest 行表时追加 `GUEST_DEBUG=1`。
- 构建前确认没有正在运行的 `rvvm_winhost_x86_64.exe` / `rvvm_ash_x86_64.exe` / `rvvm_user_x86_64.exe`，否则 Windows 文件锁会让 relink 报 `Permission denied`。

### 沙箱内 cc1.exe 崩溃的绕法

现象：MSYS2 GCC 15 的 `cc1.exe` / `cc1plus.exe` / `lto1.exe` 一启动就崩，退出码 `0xC00004BC`，`make` 只打印 `[CC] ...` 后 `Error 1`。判别：`cc1.exe --version` 返回 127，`ldd cc1.exe` 能看到 `tsbx.dll`。

走托盘宿主在沙箱外构建：

```powershell
qcmd exec --workdir H:\github_repos\RVVM -- "tools\build_outside_sandbox.bat bin -j8"
```

脚本写 `tmp\build-outside.log`，退出码写 `tmp\build-outside.done`；`qcmd exec` 是异步的，靠这两个文件判完成。也可关掉沙箱后跑普通 `pwsh ./build_virtpass.ps1 -Target win32`。

`qcmd` 异步任务不要固定 sleep 当完成；用唯一 `--title` 过滤 `qcmd history --json`，等 `event=finish` 再读 `exitCode`。

## 测试

### 宿主 / guest

```powershell
pwsh ./tools/fs_selftest.ps1
pwsh ./tools/hostfs_selftest.ps1
pwsh ./tools/memfs_selftest.ps1
pwsh ./tools/jobctl_e2e.ps1 -Scenario all
```

- `tools/*_e2e.ps1` 会按进程名 `Stop-Process`，不能并发，也不要和手工起的 ash 用例混跑。
- `jobctl` 需要按键时序，必须用 e2e；普通管道复现不了。
- guest 相对路径按进程 cwd 解析，不是 exe 目录。
- trace 走 stderr，不是 guest stdout：`$env:RVVM_TRACE='fd'`、`$env:RVVM_VERBOSE='1'`。
- 工具全览见 `TOC.md` 的“工具”段；实测耗时见 `docs/test-timing.md`。

### supervisor

只改 `tools/supervisor/` 时：

```powershell
python -m py_compile tools/supervisor/supervisor.py tools/supervisor/us.py tools/supervisor/selftest.py
node --check tools/supervisor/web/app.js
python tools/supervisor/selftest.py --release release.test.windows.x86_64 --daemon-port 7912
python tools/supervisor/selftest.py --release release.test.windows.x86_64 --daemon-port 7912 --full
python tools/supervisor/us.py doctor
```

- 用独立 release 树、独立 daemon 端口和临时 data-root；不要在用户正在用的 7911 daemon 上试。
- selftest 会调用 `prune --yes`，只拿专门试验树跑。
- `us start` 报 `(exit code 5)` 通常是宿主侧终止了 core，不是 core 或 bundle 故障；让 daemon 来自仍活着的会话。

## 发布

- 脚本：`tools/publish-TEST.py`；工作流：`workflows/wf-publish-test.md`。
- 探测：`python tools/publish-TEST.py --probe`（临时目录、假产物、不构建、不写真实 dist）。
- 真实发布必须走 `qcmd exec` 沙箱外；有用户实例占用时加 `--no-build`。
- 发布后独立跑 `python tools/publish-TEST.py --verify <version>`。
- 若改动了 `tools/supervisor/`，先更新 `skills/userland-vm/SKILL.md`，再同步到本机 `C:\Users\linswin\.agents\skills\userland-vm\SKILL.md`。

## 技能

- 内部工具副本：`skills/userland-vm/SKILL.md`；harness 副本：`C:\Users\linswin\.agents\skills\userland-vm\SKILL.md`，两份保持一致。
- `userland-vm` 同时是唯一客户 Skill：客户路径用 `us`，维护者路径才用 supervisor/ssh；随 TEST 快照发布，并可通过 `http://<host>/SKILL.md` 直接访问。

## 已知环境坑

- 沙箱注入 `tsbx.dll` 会让 MSYS2 编译器子进程崩溃；按上节走沙箱外构建。
- supervisor selftest 清理阶段可能被 safe-delete 批量确认钩子掐断；见 `issues/INDEX.md`。
- 本环境部分 `tools/*_e2e.ps1` 大面积 FAIL，且与 stash 基线一致；用 ssh 会话输出和 `fs_selftest.ps1` 做有区分力的判据。
- Windows 上 guest `statx` 返回 ENOSYS；部分 cty 测试有基线失败，见 `issues/INDEX.md`。
- DSH 上出现文件读写“权限不足”时，请用户重启一次；重启无效则登记问题并改用其他编辑路径。
- CodeBuddy 的 `replace_in_file` 参数必须按 `filePath`、`old_str`、`new_str` 顺序传递。

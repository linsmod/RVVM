# 工作流：给 guest 加 `/persist` 启动钩子

## 适用场景

需要在 userland VM 每次启动后执行实例自己的脚本（例如 `/persist/run.sh`），
但不改变 SSH 管理通道、不让脚本阻塞 supervisor 的 ready 判据。
典型需求：用户自带程序、download & run、固定镜像下的轻量 ENTRYPOINT 替代。

## 前置条件

- 镜像是固定的：程序与依赖在 developer build 阶段固化，不在运行时做完整 Docker build。
- guest 使用 `/sbin/vpshhd` 作为核心程序；supervisor 依赖它写的 `/run/vpsessiond/<port>.ready`。
- 实例有 `--data-dir`，宿主目录被挂在 guest 的 `/persist`。
- `/persist` 是 hostfs：不要依赖可执行位持久；用 `/bin/sh <script>` 调用。

## 相关文件

- `src/virtpass/guest-samples/vpshhd.c`：默认 guest 核心程序；启动钩子在这里 fork。
- `src/virtpass/win32-host/ash_client.c`：设置 `--data-dir` 挂载并启动 guest，顺序在钩子之前。
- `tools/supervisor/supervisor.py`：`start()` 等待 ready marker，不改这里。
- `workflows/wf-build-and-test-win32.md`：通用 Windows 构建/验证命令。

## 实施规则

1. 只在 `vp_report_ready(port)` 之后调用钩子；绝不在 `listen()` 之前执行用户脚本。
2. 父进程继续 `accept()`；子进程 `close(listener)`，避免把监听 fd 带进用户程序。
3. 子进程把 stdin 接 `/dev/null`，stdout/stderr 追加到 `/persist/run.log`。
4. 用 `execl("/bin/sh", "sh", "/persist/run.sh", ...)`，不要求 `chmod +x`。
5. `/persist/run.sh` 不存在时直接返回，日志和 SSH 行为与改动前一致。
6. 复用现有 `SIGCHLD` reaper，不改写 session 回收路径。
7. 这不是 SysV/OpenRC init：不做 runlevel、依赖、PID 1 信号转发；Alpine 包的 `openrc-run` 脚本不能直接拿来跑。

## 环境

- Windows + Git Bash/PowerShell；`zig`、`mingw32-make` 在 PATH 中。
- 构建树：`release.test.windows.x86_64`（测试）或 `release.windows.x86_64`（开发）。

## 常用命令

编译 guest 程序：

```bash
mingw32-make BUILDDIR=release.windows.x86_64 release.windows.x86_64/system-assets/vpshhd.exe -j8
```

把新 vpshhd 铺进测试 bundle：

```bash
mingw32-make BUILDDIR=release.test.windows.x86_64 pack-system -j8
```

带脚本手测：

```bash
mkdir -p tmp/<case>/data tmp/<case>/rootfs tmp/<case>/run
printf '#!/bin/sh\necho hook-ran > /persist/run.marker\necho hook-stdout\nexit 0\n' > tmp/<case>/data/run.sh
./release.test.windows.x86_64/rvvm_ash_x86_64.exe --serve --port 7931 \
  --rootfs tmp/<case>/rootfs --run-dir tmp/<case>/run --data-dir tmp/<case>/data
ssh -p 7931 -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null 127.0.0.1 "echo SSH-OK"
```

检查点：`tmp/<case>/run/7931.ready`、`tmp/<case>/data/run.marker`、
`tmp/<case>/data/run.log`、ssh 输出 `SSH-OK`。

无脚本对照：同样启动，但 data 目录不放 `run.sh`；ready 与 ssh 仍应正常，且不应生成 `run.log`。

管理面回归：

```bash
python tools/supervisor/selftest.py --release release.test.windows.x86_64 --daemon-port 7912
```

查看实例里的启动脚本（CLI 读 `/persist`，默认 `run.sh`）：

```bash
python tools/supervisor/us.py cat <name|uuid>
python tools/supervisor/us.py cat <name|uuid> run.sh
```

Web 的 DATA Tab 也能浏览和预览同一个只读卷；CLI 只做文本输出，
二进制文件提示改用 Web 下载。

## 本次记录（2026-12-08）

- 编译 `vpshhd.exe` 成功；`pack-system` 重打 `system.tar.gz` 成功（13.4 s）。
- 有 `run.sh`：ready=yes，`run.marker=hook-ran`，`run.log` 含 `hook-stdout`，ssh 返回 `SSH-OK`（4.0 s）。
- 无 `run.sh`：ready=yes，无 `run.log`，ssh 返回 `SSH-OK`（0.6 s）。
- supervisor fast selftest：PASS，0 failure，13.3 s。
- `us cat <ref>` 对无 `run.sh` 的实例返回 404；对二进制文件提示改用 Web 下载；
  隔离 daemon 的 `catcase` 卷写入 `run.sh` 后，`us cat catcase` 与显式 `run.sh`
  都正确输出 `#!/bin/sh` / `echo CAT-OK`。
- 测试 core 与隔离 daemon 全部停止；临时目录用 Python 批量删除，未清理构建产物。

## 退出与改进条件

- 退出：脚本执行只写日志，不改变 guest 的 SSH 生命周期；需要实例状态时再考虑新增 `run.exit`/pid 标记。
- 若以后把 hook 做成可配置的 `bootstrap`/`cmd`，应从本工作流分叉，不要在这里堆 Docker 语义。
- 若同类手测重复出现，应把两个对照场景写成独立脚本并索引到 `../tools/INDEX.md`；目前只保留本工作流。

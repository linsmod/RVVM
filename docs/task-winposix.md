# 任务：抽出 winposix —— 可复用的 Win32 POSIX 兼容层

> 执行层文档。起点 2026-12-09，分支 `android-abi-host`，起点 commit `47613d1`。
> 会话中断后按本文件恢复：读 §2 现状、§3 阶段、§7 恢复点。

## 1. 目标与最终边界

**目标**：把 RVVM 里跑通的 Win32 POSIX 兼容层抽成 `winposix/`，作为**唯一**的
POSIX-on-Win32 语义层：net + fs + thread，近似 Linux 语义，可被其他项目直接拷贝使用。
不引入 MSYS2/Cygwin/pthread；只依赖 MinGW-w64 工具链与 `ws2_32`。

**最终决定（2026-12-09）**：内容组织上只保留 `winposix` 一个语义。
`include/mingw_compat/` 已整体删除；RVVM 再没有第二个 POSIX 头树。
RVVM 侧只保留 `src/win/compat_aliases.c`：把 `win_socket_*` 历史名字转发到 `wp_socket_*`。

**未实现**：process 层。`fork()` 在 Windows 上无法忠实模拟；当前 `winposix/README.md`
明确让调用方自己用 `CreateProcess`。若要 Linux 风格的 `spawn/wait/pid/status`，另立 W5。

## 2. 当前架构

| 层 | 位置 | 说明 |
|---|---|---|
| RVVM 源码 | `src/` | 只 `#include <sys/...>` / `<poll.h>` 等通用名字；由 winposix 头解析 |
| RVVM 名字转发 | `src/win/compat_aliases.c` | `win_socket_*` → `wp_socket_*`，无第二实现 |
| winposix 头 | `winposix/include/` | `WP_GUEST_UAPI=1` 给 guest UAPI 数值，`WP_REDIRECT_STAT=1` 给 `stat` 的 guest 字段 |
| winposix 实现 | `winposix/*.c` | socket/fs/thread/misc/shim；`wp_*` 前缀 |
| 平台底座 | MinGW-w64 + Win32 API | `windows.h` / `winsock2.h` / CRT / `ws2_32` |

`project.mk`：`SRC_USE_WIN32_COMPAT` 只控制 `src/win/compat_aliases.c`；
`winposix/*.c` 通过 `lib_src_rvvm` 显式追加。CPPFLAGS 只加
`-Iwinposix/include -Iwinposix -DWP_GUEST_UAPI=1 -DWP_REDIRECT_STAT=1`，
不再有 `-Iinclude/mingw_compat`。

`src/virtpass/win32-host/CMakeLists.txt` 同步切到 winposix 源和相同开关。

## 3. 阶段结果

| 阶段 | commit / 状态 | 内容 |
|---|---|---|
| W1 | `3aa7746` | `winposix/` 骨架、socket 层、独立 Makefile/README/selftest |
| W2 | `d981a3a` | fs 层、24 个 POSIX 头、`winposix_fs.c` / `winposix_misc.c` |
| W3 | `7e60a03` | 线程层 `winposix_thread.{c,h}` |
| W4 | 工作区进行中 | 删除 `include/mingw_compat`、删除旧 `src/win/{posix_shim.c,win_socket.c,win_socket.h}`；RVVM 只连 winposix；补齐缺失符号 |

W4 补的缺失符号（都在 `winposix/winposix_shim.c`）：
- `wp_bind/wp_listen/wp_accept/wp_accept4/wp_connect/wp_getsockname/wp_getpeername/wp_sendto/wp_recvfrom/wp_setsockopt/wp_getsockopt/wp_shutdown/wp_sendmsg/wp_recvmsg` → `wp_socket_*`
- `socketpair/accept4/sendmsg/recvmsg`（Winsock 没有这些名字）
- `shmget/shmctl/shmat/shmdt/ioctl/syscall` ENOSYS 桩
- 不再定义与 Winsock 同名的全局 `bind/socket/listen/...`，否则内部 Winsock 调用会被劫持
- `sendmsg` 遇到 `msg_control` 返回 `EINVAL`，`recvmsg` 清空 `msg_controllen`，保持旧 shim 行为

## 4. 已知限制

沿用 `winposix/README.md`：无 `fork`/信号投递、`SCM_RIGHTS` 报 `EINVAL`、
可写 `MAP_SHARED` 文件映射报 `ENODEV`、非阻塞写满管道仍可能阻塞、
`wp_thread_create` 用 `CreateThread`（CRT 每线程状态未初始化）。

## 5. 验证

```sh
cd winposix && mingw32-make test        # 独立库 selftest（W1–W3 时 PASS）
qcmd exec --workdir H:\github_repos\RVVM -- "tools\build_outside_sandbox.bat bin -j8 BUILDDIR=release.w4.windows.x86_64"
cd release.w4.windows.x86_64
.\rvvm_user_x86_64.exe -prefix <rootfs> /data/app/test_std/bin/test_std.exe
python tools/supervisor/selftest.py --release release.w4.windows.x86_64 --daemon-port <port>
```

沙箱里 `cc1.exe` 会崩，必须用 `tools/build_outside_sandbox.bat` 经托盘宿主构建；
`qcmd exec` 异步，靠 `tmp/build-outside.done` 判完成。

2026-12-09 实测：

- RVVM 全量 `bin` + `dist`：`rc=0`。
- `test_std`（新构建）：158 checks / 1 failed / 8 skipped。唯一失败是
  `uname sysname is "Linux" ("RVVM/Userland-NT")`，来自本任务之前就存在的
  `src/core/rvvm_user.c` 未提交改动，不是 W4 引入；W4 相关的 socketpair/SCM_RIGHTS
  已恢复旧行为（旧构建 159/0，修复前新构建 144/2）。
- supervisor selftest（fast）：两次都跑到清理阶段后因宿主 safe-delete 钩子
  `SAFE_DELETE_BULK_CONFIRM_REQUIRED` 断开连接，属于环境问题，不是 W4 断言失败。

## 6. 恢复点

- W1–W3 已提交；W4 未提交。
- 若需回退 W4：`git restore --staged --worktree include/mingw_compat src/win/posix_shim.c src/win/win_socket.c src/win/win_socket.h` 会被删除的文件需从 `3aa7746` 之前的提交恢复。
- 下一步：确认是否把 `uname.sysname` 改回 `Linux` 以让 `test_std` 全绿；确认后提交 W4。

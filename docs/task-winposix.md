# 任务：抽出 winposix —— 可复用的 Win32 POSIX 兼容层

> 执行层文档。起点 2026-12-09，分支 `android-abi-host`，起点 commit `47613d1`。
> 会话中断后按本文件恢复：读 §2 现状、§3 阶段、§7 恢复点。

## 1. 目标与非目标

**目标**：把 RVVM 里已经跑通的 Win32 POSIX 兼容层抽成 `winposix/`，
自带独立 Makefile，可被其他项目直接使用（拷贝目录或作为子模块），
不引入 MinGW 之外的第三方依赖。

三块来源：

| 来源 | 抽成 |
|---|---|
| `include/mingw_compat/`（24 个头） | `winposix/include/`，去掉 guest UAPI 常量 |
| `src/win/posix_shim.c`（3156 行） | `winposix/winposix_fs.{c,h}` 通用部分 |
| `src/win/win_socket.c` + `.h`（1509 + 114） | `winposix/winposix_socket.{c,h}`，去掉 `utils.h` 依赖 |
| `src/util/threading.c` 的 win32 分支 | `winposix/winposix_thread.{c,h}`，自带 atomic/spinlock |

**非目标**：

- 不保证纯 MSVC 可编译（只用 GCC/Clang 的 `__atomic` 与 C11 `<stdatomic.h>`，
  以 MinGW-w64 为准）。
- 不复制 RVVM 的 `atomics.h`/`locking.h`/`utils.h`（3400+ 行、与 `rvvmlib.h` 深度绑定）。
- 不搬运 `rvvm_interrupt_syscall`/`rvvm_task_*` 的 RVVM 专属语义；
  winposix 版本只保留"打断阻塞调用"和"线程任务队列"的通用能力。
- guest 侧的任何 emulator 概念（`userland_fd_*`、锚点编号、guest UAPI 数值）不进入 winposix。

**明确的语义边界**（写进 README，不让使用者误会）：

- `fork()` 不存在（Windows 没有进程复制）。winposix 提供 `wp_process_spawn()`
  的**可选**薄层（CreateProcess 封装），是否使用由调用方决定；不假装支持 fork 语义。
- `session`/`setsid`/`kill` 是桩：给 guest 或单进程程序用，语义为"总是成功/无操作"。
- `mmap` 的文件映射是独立视图（`MapViewOfFileEx`），不是页缓存共享；
  可写 `MAP_SHARED` 的跨进程共享不支持，返回 `ENODEV`。
- 非阻塞写满管道仍会阻塞（Windows 无原语）。
- `SCM_RIGHTS` 返回 `EINVAL`。

## 2. 现状（改动前的事实）

| 事实 | 位置 |
|---|---|
| 构建入口：windows 默认开 `USE_WIN32_COMPAT`，加 `-Iinclude/mingw_compat` | `project.mk:30-31, 180-189` |
| 源文件集合 | `project.mk:152` `SRC_USE_WIN32_COMPAT` |
| `posix_shim.c` 对 RVVM 的唯一依赖是它自己定义的 `rvvm_stat/lstat/fstat` | `posix_shim.c:1660,1855,1871,1909` |
| `win_socket.c` 对 RVVM 的依赖：`utils.h`（`RVVM_TRC` 34 处、`rvvm_warn` 2、`rvvm_snprintf` 2） | `win_socket.c:61` |
| `threading.c` win32 分支不依赖 pthread：`CreateThread` + event futex | `threading.c:33-36, 211-216` |
| `threading.c` 的 RVVM 依赖：`rvvm_lock_t`(2)、`dlib_get_symbol`(6)、`safe_*`、`likely`、`DO_ONCE` | `threading.c:315,446-467,633,1155` |
| guest UAPI 常量集中在 `sys/socket.h`（AF_INET6=10、SO_REUSEADDR=2、POLLIN=1…） | `include/mingw_compat/sys/socket.h:50-105` |
| `stat` 被 `#define` 成 `rvvm_stat` | `include/mingw_compat/sys/stat.h:57-59` |
| `poll.h` 的 `POLL*` 是 guest 数值 | `include/mingw_compat/poll.h:12-17` |
| 沙箱曾导致 `cc1.exe` 崩溃，构建需绕行 | `issues/INDEX.md` 2026-12-09 `[env] [build]` |

## 3. 阶段计划（每阶段一次提交，各自可构建）

### W1 骨架 + socket 层

- 新建 `winposix/`：`winposix.h`（`WP_TRACE`/`WP_WARN`/开关）、
  `winposix_util.h`（atomic/spinlock/align/字符串）、`include/` 头骨架。
- `winposix_socket.{c,h}`：由 `win_socket.c` 改名生成，`RVVM_TRC`→`WP_TRACE`、
  `rvvm_warn`→`WP_WARN`、`rvvm_snprintf`→`snprintf`，删掉 `utils.h`；
  `win_socket_*` → `wp_socket_*`（保留 `typedef` 别名减少改动量）。
- 独立 `Makefile`（mingw-w64 直编）：`make lib` / `make demo`。
- demo：socketpair 回环 + TCP 连接。

验收：`winposix/` 下 `make` 出 `libwinposix.a`，demo 跑通。

### W2 fs 层 + POSIX 头去 guest 常量

- `winposix_fs.{c,h}`：fd 分发、目录/getdents64、`*at()` 族、mmap、
  poll/select/epoll、时钟、getrandom、memfd。
- `rvvm_stat` → `wp_stat`，`stat`/`fstat`/`lstat` 宏重定向改为 `WP_REDIRECT_STAT` 开关（默认关）。
- `POLL*` 改为 MinGW 原生值；`socket()` 系列宏重定向移到 `winposix_socket.h`。
- demo：文件读写、目录枚举、mmap、poll。

验收：上同 + 文件 demo。

### W3 线程层

- `winposix_thread.{c,h}`：`wp_thread_create/join/detach`、`wp_futex_wait/wake`、
  `wp_event_*`、`wp_sleep_ns`（高精度 timer）、`wp_thread_local_event`、
  `wp_interrupt_syscall`。自带 `wp_spinlock_t`（SRWLOCK 或 `__atomic` 自旋）。
- demo：4 线程 + futex 计数器 + 定时等待。

验收：上同 + 线程 demo。

### W4 RVVM 切换

- `project.mk`：`SRC_USE_WIN32_COMPAT` 指向 `winposix/*.c`；
  `CPPFLAGS` 加 `-Iwinposix/include -Iwinposix`。
- `rvvm_user.c` / `rvvm_hostfs.c` 需要的 guest UAPI 常量：
  保留 `include/mingw_compat/sys/socket.h` 作为 RVVM 私有适配头，
  只把实现转发到 `winposix`，数值不变（避免大改 `rvvm_user.c`）。
- `src/util/threading.c` 的 win32 分支改为调用 winposix（或先并存，逐步替换）。

验收：`mingw32-make` 全量构建 + `test_std` + 一次 supervisor selftest。

## 4. 关键设计决定（已定）

1. 目录在 RVVM 内（`winposix/`），自带独立 Makefile，不挂进 `project.mk` 的
   通用源集合（W4 前 RVVM 仍用旧路径）。
2. 只用 MinGW-w64 的 GCC/Clang；不引 pthread、不引 POSIX 库、不引 SDL。
3. 日志通过宏注入：默认 `fprintf(stderr, ...)`，调用方可定义 `WP_LOG_IMPL`。
4. `stat` 宏重定向默认关闭；RVVM 侧显式打开 `WP_REDIRECT_STAT`。
5. `POLL*`/`SO_*`/`AF_*` 默认取 MinGW 原生值；guest 数值只在 RVVM 私有适配头里出现。

## 5. 待办登记

长期项登记到 `docs/todo-winposix.md`��本文件只记执行过程。

## 6. 常用命令

```sh
# winposix 自测（不碰 RVVM 构建产物）
cd winposix && make -j8 && ./build/wp_selftest.exe

# RVVM 全量构建（W4 之后）
mingw32-make -j8
```

沙箱下 `cc1.exe` 崩溃时按 `issues/INDEX.md` 2026-12-09 条绕行
（`tmp/build-fix.bat` 托盘外构建）。

## 7. 恢复点

| 步骤 | 状态 | 验证 |
|---|---|---|
| W1 骨架 + socket | 进行中 | `winposix` 自测 socketpair/TCP |
| W2 fs + 头去 guest 常量 | 未开始 | 文件/dir/mmap/poll 自测 |
| W3 线程层 | 未开始 | 4 线程 + futex 自测 |
| W4 RVVM 切换 | 未开始 | `mingw32-make` + `test_std` |

## 8. 风险

- W4 动 `project.mk` 与 `rvvm_user.c` 的头的包含链，回归面最大；
  用"私有适配头保留 guest 数值"这条来锁住风险。
- `posix_shim.c` 里 `shim_tmpfile_*`、`SHIM_O_TMPFILE_MARK` 等伪造 `O_TMPFILE`
  的逻辑语义上是"尽力而为"，搬到通用库后必须在 README 里写明。
- 沙箱构建可能不稳定，若 W1 就编不过，先按 `tmp/build-fix.bat` 绕行再继续。

# fix: 断管写返回 EINVAL、被信号杀死的进程被 wait(2) 报成正常退出

最后核对：2026-12-11。涉及 `winposix/winposix_fs.c`、`src/core/rvvm_user.c`、
`src/virtpass/guest-samples/test_std.c`、`src/virtpass/guest-samples/test_jobctl.c`。

## 现象

guest 里跑：

```sh
for i in $(seq 1 30); do
  echo $(yes "$(LC_ALL=C tr -dc 'a-zA-Z0-9' < /dev/urandom | head -c 16)") | head -n 1
  sleep 3
done
```

出现两类症状：

- `tr: write error: Invalid argument`，随后 `sh: out of memory`；
- 命令运行中按 `^C` 后 shell 不回到提示符，core CPU 持续占用，循环继续跑下一轮。

其中 `out of memory` 是命令本身的语义：`yes` 放在 `$(...)` 里没有终止条件，shell 会把它的
全部输出收进内存，`head -n 1` 只在 `echo` 真正执行之后才生效。这不是模拟器泄漏。另两个症状才是缺陷。

## 根因 1：CRT 断管错误没有翻成 EPIPE

宿主 CRT `_write()` 在管道读端已关闭时返回 `-1`、`errno=EINVAL(22)`，但 Win32 错误码是
`ERROR_NO_DATA(232)`（`ERROR_BROKEN_PIPE(109)` 是另一条断管路径）。`winposix_fs.c` 的 `write()`
原来直接返回 CRT 结果，`rvvm_user.c` 的 errno 表又把 `EINVAL` 原样交给 guest，于是 busybox `tr`
打印 `Invalid argument` 而不是 `Broken pipe`。

修法：`write()` 只在 `_write()` 失败且 `errno == EINVAL` 时取一次 `GetLastError()`，并要求该 fd
确实是 `FILE_TYPE_PIPE`，才把 errno 改写成 `EPIPE`。fd 类型检查避免一次无关的 `EINVAL` 被早先的
Win32 错误码误判成断管。`writev()` 走同一个 `write()`，一并受益。

## 根因 2：wait(2) 把“被信号杀死”写成“正常退出 130”

`userland_kill_process()` 原来调用 `userland_exit_status(128 + sig)`，生成的是
`WIFEXITED`/`WEXITSTATUS == 130` 的状态字；Linux 对被信号结束的进程应返回低字节为信号号的
`WIFSIGNALED`/`WTERMSIG` 状态字。shell 的 `$?` 两者都是 130，所以肉眼难辨；但交互式 ash
靠这个区别判断“前台命令被 `^C` 打断”，从而放弃正在执行的命令列表。收到错误的状态字后，它把
子进程当作正常结束，继续执行 `for` 的下一轮；于是按一次 `^C` 只杀掉当前那一轮，循环继续吃 CPU。

修法：新增 `userland_signal_status(sig)`（`sig & 0x7F`），`userland_kill_process()` 改用它。
进程自身的 host 退出码仍保持 `128 + sig`，不改与 run root 的行为。

`test_jobctl` 原来的两处断言写的是 `WIFEXITED && WEXITSTATUS == 128+SIGINT`，把 shell 的 `$?`
和内核 wait 状态混为一谈；同步改为 `WIFSIGNALED && WTERMSIG == SIGINT`。`test_std` 新增一条
“写已关闭的管道得到 EPIPE”检查（用独立管道，并临时忽略 SIGPIPE，避免测试自己被默认处置杀死）。

## 验证

- `rvvm_user -prefix <rootfs> /bin/sh -c 'LC_ALL=C /usr/bin/tr ... | /usr/bin/head -c 16'`：
  修复前 `tr: write error: Invalid argument`，修复后 `tr: write error: Broken pipe`。
- `test_std`（直接 userland，2026-12-11）：`159 checks / 1 failed / 8 skipped`，新增 EPIPE 检查
  PASS；唯一失败是既有的 `uname sysname` 基线差异（`RVVM/Userland-NT` vs `Linux`）。耗时 294 ms。

  ```
  write() to a pipe with no reader is EPIPE (got -1, Broken pipe) PASS
  ```

- `test_jobctl`（直接 userland，2026-12-11）：新增的两条 SIGINT 断言 PASS；其余仍只有既有的 8 项
  ctty 基线 FAIL。耗时 2.009 s。

  ```
  ok   the job was signalled by SIGINT, the wait(2) shape a ^C'd command has
  ok   and ^X is what signals the job (SIGINT)
  ```

- 真实 SSH PTY 会话里跑上述循环的 2 轮缩短版，运行中发一个 `0x03`：
  修复前 `^C` 后 shell 不响应，随后 2 秒 core CPU 增加 1.078 s；修复后立刻回到提示符，
  后续命令正常执行，随后 2 秒 core CPU 增加 0.016 s。

## 已知限制

- 构建本轮在 `release.test` 树里遇到 `rvvm_winhost` 链接缺 zlib（`pkg-config zlib` 元数据缺失），
  加 `LDFLAGS=-lz` 可绕过；`rvvm_ash` 不能直接覆盖是因为一个任务外的实例正在运行该 exe（PID 50332，
  2026-12-11 16:07 启动），未终止它。
- `yes` 在命令替换里无限增长的内存行为未改，这是脚本本身的问题。

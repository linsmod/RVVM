# wf-winposix-extract

## 适用场景

从 RVVM 抽取或继续维护 `winposix/`（net+fs+thread 的 Win32 POSIX 语义层），
包括把 RVVM 宿主构建从旧 `include/mingw_compat/` + `src/win/posix_shim.c` 切到
winposix。最终组织原则是**只有一个语义层**：不再保留 `mingw_compat` 头树。

## 前置与环境

- Windows + MinGW-w64（PATH 前置 `C:\msys64\mingw64\bin`）；
- 沙箱会崩 `cc1.exe`（`0xC00004BC`），必须经托盘宿主执行构建：
  `qcmd exec --workdir H:\github_repos\RVVM -- "tools\build_outside_sandbox.bat <make args>"`；
  `qcmd exec` 异步，靠 `tmp/build-outside.done` / `tmp/build-outside.log` 判结果。
- 不要在默认 release 树构建验证：用户可能有正在运行的 `rvvm_ash --serve`。
  用 `BUILDDIR=release.w4.windows.x86_64` 之类独立目录。
- 构建前若默认树里有 `rvvm_ash` 占用产物，先确认归属；属于用户实例就不要杀，改用独立 BUILDDIR。

## 关键文件

- `winposix/`：`README.md`、`Makefile`、六个 `.c`、`include/` 24 个头。
- `project.mk`：`USE_WIN32_COMPAT`、CPPFLAGS 里的 winposix 开关、
  `SRC_USE_WIN32_COMPAT`、`lib_src_rvvm` 追加 winposix 源。
- `src/win/compat_aliases.c`：RVVM 侧唯一名字转发层。
- `src/virtpass/win32-host/CMakeLists.txt`：win32-host 同样切到 winposix。
- `docs/task-winposix.md`：执行记录与恢复点。

## 命令

```powershell
qcmd exec --workdir H:\github_repos\RVVM --label "W4 build" -- "tools\build_outside_sandbox.bat bin -j8 BUILDDIR=release.w4.windows.x86_64"
Get-Content tmp\build-outside.done
Get-Content tmp\build-outside.log -Tail 60

cd release.w4.windows.x86_64
.\rvvm_user_x86_64.exe -prefix <rootfs> /data/app/test_std/bin/test_std.exe

python tools/supervisor/selftest.py --release release.w4.windows.x86_64 --daemon-port 7914
```

`dist` 只产出 apps/system 包；supervisor selftest 还需要 `bundle/rootfs.tar.gz`，
可从现有可用 release 树复制，或跑 `fetch-rootfs`（本机网络代理下可能失败）。

## 经验

- RVVM 的 Makefile 只扫描 `src/`，`SRC_USE_*` 只用于**排除**禁用源，不会把
  `src/` 外的文件加进链接。winposix 源必须显式追加到 `lib_src_rvvm`。
- 不要定义全局 `bind()` / `socket()` / `listen()` 等与 Winsock dllimport 同名的符号：
  它们会劫持 winposix 内部的 Winsock 调用，表现为 socketpair 在 `bind` 处
  `WSA error 0` 失败。只定义 Winsock 没有的 `socketpair/accept4/sendmsg/recvmsg`。
- `winposix/include/sys/socket.h` 声明 `wp_bind` 等，`winposix_socket.c` 实现的是
  `wp_socket_bind` 等；`winposix_shim.c` 必须补这一层转发。
- `SCM_RIGHTS` 要保持旧 shim 行为：`sendmsg` 见控制数据返回 `EINVAL`，`recvmsg` 清空
  `msg_controllen`，否则 `test_std` 从 skip 变成 fail。
- `test_std` 的 `uname sysname` 检查期望 `Linux`。若工作区有 `sysname` 自定义改动，
  这项会单独失败；与 W4 无关，提交时不要混在一起。
- supervisor selftest 清理阶段可能被宿主 safe-delete 钩子以
  `SAFE_DELETE_BULK_CONFIRM_REQUIRED` 打断；连续两次同位置失败先判环境问题，别误改代码。

## 退出 / 转换条件

- W4 完成：独立 BUILDDIR 全量构建 `rc=0`，`test_std` 除既有 sysname 改动外全过，
  W4 单独提交。
- 若要加 process 层（spawn/wait/pid/status），另开 W5，不在本工作流内。

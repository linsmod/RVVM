---
name: userland-vm
description: Start, drive and tear down an RVVM userland VM (a RISC-V Linux guest run by `rvvm_ash --serve`) through the userland supervisor daemon, and work inside it over its own ssh endpoint. Covers `tools/supervisor/us.py` (list/start/inspect/cat/exec/stop/rm/logs/health), the daemon-owned ssh key and the exact ssh spelling (pty vs one-shot), running guest programs, probing interactive terminal behaviour (Ctrl+C, Ctrl+D, window size), reading guest logs, and the `/persist` durable directory (`us cat`, the read-only DATA tab, the `run.sh` boot hook). Use whenever the task needs a real guest to run something ("跑一下 guest 里的 X", "在 VM 里验证", "起个实例测 terminal/pty/ssh"), or when a guest needs a directory that survives a restart.
---

# userland-vm — 起一个 userland VM，用 ssh 在里面测

一个实例 = 一个端口 = 一个 `rvvm_ash --serve` core = 一个 Alpine 用户态 VM。
core 只暴露一个 ssh 端点（密钥认证），**没有 `vp` 客户端**，一切交互都走 ssh。

- `us start` 是同步的：返回时 ssh 就能用（通常 6–10 秒，机器忙时更久；返回一行 JSON 即成功）。
  `us rm`（停 + 删 rootfs）约 10 秒。
- 端口从 7910 起自动分配；端口不是实例引用，用名字或 uuid。
- 实例记录在数据根 `<data-root>/supervisor.db`（默认 `%LOCALAPPDATA%\rvvm-supervisor`），
  换 release 树不会丢；rootfs 在 `<release>/runtime/roots/<port>-<uuid>/`，`us rm` 一并删。
- guest 的 `/` 每次从 bundle 重建，**`/persist` 是唯一跨重启存活的目录**。
- 设计/接口：`docs/design-userland-supervisor.md`。

## 前置检查（先看，别乱起）

```powershell
python tools/supervisor/us.py doctor   # 连接/token/release/数据根/实例状态
python tools/supervisor/us.py health   # daemon 在不在（托盘或手工起的都算）
python tools/supervisor/us.py list     # 有没有现成实例能用
```

- token 解析顺序：`--token` > `US_TOKEN` > `SUPERVISOR_TOKEN` > `--token-file` >
  最新的 `release.*/runtime/supervisor/token`。树名不是 `release.*` 时用 `--token-file <path>`。
- daemon 不在：`python tools/supervisor/supervisor.py --bind 127.0.0.1:7911`（前台）。
  再起一个不会出错，它会打印 `already running` 并以 0 退出。
- **daemon 要活在你正在用的那个会话里**：前台、后台任务、托盘都行，别让拉起它的进程先退出。
- release 树必须同时有 `rvvm_ash_x86_64.exe` 和 `bundle/{rootfs,system,apps}.tar.gz`，
  否则 daemon 会跳过它。
- ssh 私钥固定在该树下 `<release>/runtime/supervisor/id_ed25519`（`health` 里的 `release` 就是这棵树的名字）。

## 基本操作

```powershell
python tools/supervisor/us.py list                     # 名字/uuid/端口/状态/数据卷
python tools/supervisor/us.py start probe              # 名字必填；端口由 daemon 分配
python tools/supervisor/us.py inspect probe            # 全部属性（JSON，含 uuid）
python tools/supervisor/us.py exec  probe "uname -a"   # 一次性命令（自动用 daemon 的 key）
python tools/supervisor/us.py cat   probe              # 打印 /persist/run.sh（默认）
python tools/supervisor/us.py cat   probe run.log      # 打印 /persist/run.log
python tools/supervisor/us.py tail  probe run.log -n 40      # 最后 40 行
python tools/supervisor/us.py tail  probe run.log -f         # 持续跟随（Ctrl+C）
python tools/supervisor/us.py logs  probe -n 40        # 该实例的 core 日志
python tools/supervisor/us.py restart probe            # 重启 stopped/crashed 实例，复用原卷
python tools/supervisor/us.py stop  probe              # 停止（保留 rootfs 与记录）
python tools/supervisor/us.py rm    probe              # 删除（rootfs/sidecar/run 清，数据卷保留）
python tools/supervisor/us.py volume rm <卷名> --yes   # 定向删除一个无实例记录的残留卷
python tools/supervisor/us.py volume ls <卷名>         # 按卷浏览（记录没了也行）
python tools/supervisor/us.py volume tail <卷名> run.log -f
python tools/supervisor/us.py volume get <卷名> <路径> -o out.bin
python tools/supervisor/us.py volume put <卷名> <本地文件> [远端路径]  # 写入卷（远端路径缺省=本地文件名）
python tools/supervisor/us.py volume put <卷名> <本地目录> [远端路径] -r  # 整目录打成 tar.gz 一次传完
python tools/supervisor/us.py volume delete <卷名> <路径>           # 删卷内单个文件/空目录
```

- 名字格式 `^[A-Za-z0-9][A-Za-z0-9._-]{0,62}$`，首尾不能是 `.` 或 `-`；它同时是 guest 的
  hostname（提示符 `web:~#`、`uname -n`）。改名用 `us rename <name|uuid> new-name`。
- `us start` 失败时退出码 1，并打印原因和下一步；先看它，不要重试着猜。
- `us restart` 只用于 stopped/crashed/failed；对运行中的实例返回 409。
- 同名实例只能有一个：要一台全新的机器，先 `us rm` 或换个名字。
- 数据卷默认保留：`us rm --purge` 连它一起删；`us prune --yes` 批量清理不再被引用的卷
  （不带 `--yes` 只列出来）。
- `--purge` 只看实际结果：卷里有文件被别的进程占着（tail 日志、扫描器）时，
  `us rm --purge` **退出码 1**、列出被占用项、卷保留；按提示停掉占用者后
  `us volume rm <卷名> --yes` 定向删除。`us prune --yes` 删不掉的项同样会列出并退出 1。
  不要相信旧版本的“data purged”——那只说明请求带了 flag。

API 等价入口（要别的语言/脚本时）：`GET /api/health`、`/api/instances`、
`POST /api/instances`、`POST /api/instances/<name|uuid>/exec`。
卷级入口（实例记录不存在也可用）：`GET /api/volumes/<卷名>/fs|stat|tail`、
`GET /api/volumes/<卷名>/fs/file?path=&offset=&limit=&raw=1`、
`PUT /api/volumes/<卷名>/fs/file?path=`（body=原始字节，单文件）、
`PUT /api/volumes/<卷名>/fs/archive?path=`（body=tar/zip 包，整树解到 path 下，
成员名先全部校验再写，链接/设备跳过）、
`DELETE /api/volumes/<卷名>/fs/file?path=`（单文件/空目录；拒绝卷根）、
`DELETE /api/volumes/<卷名>?yes=1`。`tail` 的 `follow=1` 是 SSE，游标是字节
`offset`，断线/超时后带上次 `offset` 重连，不要自己算行号。
**所有 API/WS 都要带 token**：HTTP `Authorization: Bearer <token>`，WS `?token=<token>`。

## 直接 ssh（不走 us.py 时）

```powershell
$rel = "H:\github_repos\RVVM\release.test.windows.x86_64"   # 用 health 里那个
$key = "$rel\runtime\supervisor\id_ed25519"

# 一次性命令（无 pty）
ssh -i $key -o StrictHostKeyChecking=no -o UserKnownHostsFile=NUL -o LogLevel=ERROR `
    -o BatchMode=yes -o ConnectTimeout=10 -p 7920 root@127.0.0.1 "uname -a; echo EXIT=$?"

# 交互式会话（pty：行规程/回显/^C/窗口大小都在这里）
ssh -tt -i $key -o StrictHostKeyChecking=no -o UserKnownHostsFile=NUL -o LogLevel=ERROR `
    -o BatchMode=yes -p 7920 root@127.0.0.1
```

- 需要 pty 才有意义的测试（Ctrl+C、Ctrl+D、`stty`、`vi`、窗口尺寸）**必须 `-tt`**；
  一次性命令不要 `-tt`，否则输出带 CRLF 和提示符。
- Windows 用 `UserKnownHostsFile=NUL`，Linux 用 `/dev/null`。
- 裸 `ssh -p <port>` 会 `Permission denied (publickey)`——实例只认 daemon 的 key，
  这是正常鉴权，不是 VM 没起来。

## vm：像 `bash` 一样用实例（本机已装好）

```powershell
vm                                   # 交互 shell（^C/^D/vi/窗口大小都正常）
vm -c "uname -m; ls /"               # 一次性执行，退出码就是 guest 命令的
vm --list                            # 有哪些 running 实例（含标签）
vm --name web -c "ls /data/app"      # 按名字或 uuid 选实例
vm --start probe                     # 没有 running 实例时按名字先起一个
```

- 默认连**最早启动**的 running 实例；只用 `--name` 选，端口不是选择器。
- token/key 与 `us.py` 同一套解析。
- 连不上（ssh 退出码 255）会提示还有哪些实例可换，不做静默切换。
- 没有 `vm` 的机器上用 `python tools/supervisor/vm.py ...`。

## 常见测试配方

**1. 跑 guest 内的程序**（bundle 里的 app 在 `/data/app/<id>/bin/<id>.exe`）：

```powershell
python tools/supervisor/us.py exec probe "/data/app/test_jobctl/bin/test_jobctl.exe"
# 退出码在 exec 的 exit 字段；输出里 "=== PASS: ... ===" / "=== FAIL: N check(s) ==="
```

**2. 交互式终端行为（Ctrl+C / Ctrl+D）**：必须 pty，用 Python 驱动最稳：

```python
p = subprocess.Popen(["ssh", "-tt", "-i", key, "-o", "StrictHostKeyChecking=no",
                      "-o", "UserKnownHostsFile=NUL", "-o", "LogLevel=ERROR",
                      "-o", "BatchMode=yes", "-p", "7920", "root@127.0.0.1"],
                     stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                     stderr=subprocess.STDOUT)
# 读线程收 stdout；等 1.5s 拿提示符，再 p.stdin.write(b"\x03")
# 判据：空闲提示符上按 ^C 应得到 "^C" + 换行 + 新提示符，且随后还能执行命令。
```

- 发给 pty 的回车用 `\r`（或 `\n`，行规程 ICRNL 会转）。
- 连按两次 `^C` 后会话必须还活着（曾经的卡死回归点，见 `docs/fix-userland-tty-cc.md`）。

**3. 看进程**：`us exec probe "ps -o pid,ppid,stat,args"`，或 ssh 里跑 `/bin/busybox <applet>`。
guest 里只有 busybox + 打包进来的程序。

**4. websocket 终端桥**（页面用的那条路）：
`python tools/supervisor/ws_smoke.py <name|uuid> <token>`，判据 `WS-BRIDGE-OK`。

**5. guest 自己 `mount -t hostfs`** 默认 `EPERM`：宿主路径是宿主能力，不是 guest root 的自带权限。
supervisor 起的实例不带这个授权；宿主预挂载（如 `/run/vpsessiond`）不受影响。

**6. 跑自己编的程序**：默认镜像里没有编译器，也没有第三方库头文件。程序在宿主上用
`zig cc -target riscv64-linux-musl` 编好，写进实例的数据卷（guest 的 `/persist`）再跑。
需要 libcurl / sqlite3 时用 `<release>/guest-sdk/`（`tools/pack_sdk.py` 生成），并且
**必须动态链接**——bundle 里只有 `.so`。宿主写的可执行位在 guest 里不生效，先
`chmod +x /persist/x` 再执行。细节见 `workflows/wf-build-and-test-win32.md`。

## `/persist` 启动钩子与文件查看

- ssh 就绪后，guest 检查 `/persist/run.sh`；存在就执行，stdout/stderr 追加到 `/persist/run.log`。
  钩子不阻塞 `us start` 的就绪判定；`us restart` / core 重建会重放。
- 用 `sh <file>` 调用，宿主 `/persist` 的 executable bit 不持久；脚本用 LF 行尾。
  它不是 SysV/OpenRC init，别直接拿 Alpine 的 `openrc-run` 脚本跑；
  长驻程序在脚本末尾 `exec /persist/myapp`。
- 查看：`us cat <ref>` 默认读 `run.sh`，`us cat <ref> run.log` 读钩子日志；
  `us tail <ref> run.log -f` 持续跟随；Web 的 DATA Tab 是同一个只读数据卷浏览器，
  guest 停机也能看。二进制请用 `us volume get` 或 Web 下载。
- **不要直接打开 `<data-root>/volumes/...` 下的文件**：宿主句柄会让
  `us rm --purge` / `volume rm` 删不掉（Windows），也让日志查看方和卷生命周期
  耦合。外部工具一律走卷 API / `us tail` / `us volume ...`；VM 活着走 guest 程序
  或 API，记录没了仍可走卷 API。
- DATA 的范围只有 `<data-root>/volumes/<name>-<uuid>/`（即 guest 的 `/persist`）；
  要看真实 guest 根，用终端 Tab / `vm` / `us exec`。
- Web 不支持 SFTP；外部 SFTP 需要 guest 内装 `openssh-sftp-server`，当前镜像没做。

## 纪律与已知坑

- **只动自己起的实例**：先 `list` 看归属；用户的实例用 `stop`/`rm` 之前先问。
- 任务结束把实例删掉（`us rm <名字或uuid>`），别留 core、rootfs、sidecar 和端口。
- 一个端口一个 core；同一端口重复启动会被拒绝（不是覆盖）。
- **`us start` 报 `(exit code 5)` / `ERROR_ACCESS_DENIED`**：宿主侧把刚创建的 core 终止了，
  core 一行代码都没跑（日志空、rootfs 没解包），与 guest、bundle 无关。让 daemon 来自一个
  还活着的会话（后台任务常驻，或 daemon 启动和 `us start` 同一次调用），不要重建 release 树。
- **401 unauthorized**：daemon 强制 token。用 `--token-file <release>/runtime/supervisor/token`，
  或设 `SUPERVISOR_TOKEN`；网页 token 框粘贴同一个值。
- 网页 UI 结构：顶部 action bar（token 输入）+ 左实例列表 / 中 `终端|DATA|日志` Tabs /
  右属性 + 底部状态栏。
- **`df`/`stat -f` 是合成预算**（root 1 GiB / hostfs 64 MiB），不是宿主磁盘；
  `stat` 的 inode 是 hash 后的 guest 值。
- guest 里 root 无口令、ssh 只监听 127.0.0.1；不要把实例端口暴露出去。
- guest 与真 Linux 的已知差异：Windows 上 `statx` 返回 ENOSYS；空闲提示符按 `^C`
  比旧版 busybox 多一个空行（Alpine busybox 1.37 自身行为，不是模拟器问题）。
- **移动数据根**（`--data-root` 换目录）后：`supervisor.db` 里 `instances.data`
  存的是卷的绝对路径，要批量改前缀；`supervisor/id_ed25519` 的 ACL 也要收紧到
  仅属主可读（新盘继承的宽权限会让 ssh 拒绝密钥）。客户端部署文件走
  `volume put` / PUT API，不要再拼 `<data-root>/volumes/...` 宿主路径。

构建、重建 release 树、selftest 与测试基线见 `workflows/wf-build-and-test-win32.md`。

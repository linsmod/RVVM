# wf-publish-test

把 Win32 构建产物发布成本机可追溯的 TEST 快照（不可变 + 校验和 + 可回滚）。

阶段分层：`Makefile` 只构建到 `BUILDDIR`，`make dist` / `publish-TEST.py` 只组装可安装快照，`StartService.bat` + `tools/start_service.py` 只负责运行时启动；运行入口不参与构建或发布决策。

## 适用条件

- 需要一个**发布点**而不是再编一次：产物要固定下来、能校验、能回退。
- 发布对象是 Win32 包：host exe + `bundle/{rootfs,system,apps}.tar.gz` + `guest-sdk`
  + `tools/supervisor/`（daemon/CLI/web，必须随修复一起交付给客户）
  + `tools/us.py`、`tools/us_adapter.py`、`tools/us` / `tools/us.cmd`（客户 CLI、最小 adapter 与直接命令入口）
  + `StartService.bat`（运行入口 shim）与 `tools/start_service.py`（实际运行逻辑）
  + `skills/`（唯一客户 Skill `userland-vm`）。
- 目标是本机 `dist/TEST/`，**不做** GitHub Release / 签名 / 外部渠道分发。

不适用：Android APK / VirtPass SDK 发布；只编译请走 `wf-build-and-test-win32.md`。

## 前置

- Python 3，仅标准库（`pathlib` / `tarfile` / `hashlib` / `subprocess`）。
- 构建树已存在且含 `guest-sdk`；缺 `guest-sdk` 时先跑 `tools/pack_sdk.py`（见下方命令）。
- 本机托盘宿主在线：`qcmd host status` → `qchost: online`。**必须用 `qcmd exec` 走沙箱外**：宿主注入的 `tsbx.dll` 会让 MSYS2 的 `cc1.exe` 崩（`0xC00004BC`），构建和 `pack_sdk.py` 的联网步骤在沙箱内不可靠。
- 有用户实例在跑时**不要** `make dist`：relink 会被 Windows 文件锁挡住。先 `qcmd ps` 看实例归属；属于用户就不终止，改用 `--no-build`。本次实测 `rvvm_ash` 是用户 supervisor（job-51）的 core，因此走 `--no-build`。

## 关键路径

| 用途 | 路径 |
|---|---|
| 发布脚本 | `tools/publish-TEST.py` |
| 默认构建树 | `release.windows.x86_64` |
| 发布根 | `dist/TEST/`（已被 `.gitignore` 忽略） |
| 快照目录名 | `dist/TEST/userland_vm-<version>/`（`current.json` 仍存裸 version；`--verify`/`--rollback` 两种写法都接受） |
| latest 指针 | `dist/TEST/latest` → 当前快照（symlink，Windows 无权限时退化为 junction）；publish/rollback 时自动刷新，`--verify latest` 可用。**脏树快照不移动 latest**（`git_dirty` 时告警，`current.json` 照常更新） |
| qcmd CLI | `C:\Users\linswin\.local\bin\qcmd.cmd` |
| 托盘执行日志 | `%APPDATA%\quickcmd\logs\exec-*.log` |
| Skill URL | 直接 `http://<host>/SKILL.md`；默认 `http://127.0.0.1:8800/SKILL.md`，用 `--skill-url` 或 `US_SKILL_URL` 覆盖 |

## 命令

```powershell
# 0. 探测模式：临时目录 + 假产物，不构建、不写真实 dist（<1s，12 项 PASS）
python tools/publish-TEST.py --probe

# 1. 缺 guest-sdk 时先生成（沙箱外，带 bundle 的 apk 缓存，避免重下）
qcmd exec --workdir H:\github_repos\RVVM --title "publish-TEST sdk-gen" --capture-logs -- `
  "python tools\pack_sdk.py --out release.windows.x86_64\guest-sdk --cache release.windows.x86_64\bundle\.apkcache"

# 2. 发布：完整构建 + 快照（无用户实例占用时）
qcmd exec --workdir H:\github_repos\RVVM --title "publish-TEST run" --capture-logs -- `
  "python tools\publish-TEST.py"

# 2'. 有实例占用时只发布现有构建树，并把 Skill MD 直接上传到 URL 端点
qcmd exec --workdir H:\github_repos\RVVM --title "publish-TEST run" --capture-logs -- `
  "python tools\publish-TEST.py --no-build --skill-url http://<host>/SKILL.md"

# 2''. 不上传到 URL 端点时加 --no-skill-upload（本地快照仍含 skills/userland-vm/SKILL.md）
qcmd exec --workdir H:\github_repos\RVVM --title "publish-TEST run" --capture-logs -- `
  "python tools\publish-TEST.py --no-build --no-skill-upload"

# 3. 校验 / 列表 / 回滚
python tools/publish-TEST.py --verify <version>
python tools/publish-TEST.py --list
python tools/publish-TEST.py --rollback <version>

# 4. 同名快照要覆盖时显式加 --replace（默认拒绝，保证不可变）
```

## qcmd 异步完成判定

`qcmd exec` 只返回 `[JOB] Started job-N`，**不要固定 sleep 当完成**。用唯一 `--title` 过滤 `history --json`，等 `event=finish` 再读 `exitCode`：

```powershell
$q = 'C:\Users\linswin\.local\bin\qcmd.cmd'; $t = 'publish-TEST run'
& $q exec --workdir 'H:\github_repos\RVVM' --title $t --capture-logs -- "python tools\publish-TEST.py --no-build"
for ($i=0; $i -lt 180; $i++) {
  Start-Sleep -Seconds 1
  $h = & $q history --json --grep $t 2>$null | ConvertFrom-Json
  $f = $h | Where-Object { $_.event -eq 'finish' } | Select-Object -First 1
  if ($f) { "FINISH exit=$($f.exitCode) status=$($f.status) ms=$($f.durationMs) log=$($f.logPath)"; break }
}
```

退出码 `3` = qchost 不在，提示用户启动托盘后重试；`--local` 降级会失去沙箱外保障，必须如实说明。

## 经验与坑

- **不能整目录复制 `dist/`**：本仓库把 `release.windows.x86_64/dist/` 当运行时用，里面有 `runtime/rootfs/` 和大量 `.err/.out`。脚本按白名单从构建树根挑 `rvvm_*` / `vp_*` / `*.dll`，从 `bundle/` 挑三个 tar.gz，从 `guest-sdk/` 递归挑文件。
- **版本串复用 Makefile**，不要自己解析 `git describe`：`make -s --eval='print-version: ; @echo $(VERSION)' print-version` 输出 `v0.7-git-g17db0db`。脚本取最后一行非空（前面有 build banner）。
- `--no-build` 仍要求 `guest-sdk/` 存在（脚本会 die 并提示）；单独补 `pack_sdk.py` 即可，不必重建宿主。
- 快照默认不可覆盖：同名版本第二次发布会拒绝，除非 `--replace`。
- 回滚只改 `current.json`，不删任何旧快照；`--list` 用 `*` 标出当前版本。
- 发布后要独立跑一次 `--verify`，不要只看发布命令自己的输出。
- Skill MD 通过 HTTP PUT 上传到直接的 `http://<host>/SKILL.md`，发布脚本随后 GET 回读校验；`current.json.skill_url` 记录实际 URL。真实上传到非本地端点属于外发项目内容，执行前确认 URL 归属与权限。
- **同步本地技能副本（必须）**：本次发布若改动了 `tools/supervisor/`（`us.py` / `supervisor.py` / `selftest.py` 的命令、API 或行为），先更新 `skills/userland-vm/SKILL.md`，再同步到本机用户技能目录：
  `cp skills/userland-vm/SKILL.md "$USERPROFILE/.agents/skills/userland-vm/SKILL.md"`（Windows 下 `%USERPROFILE%\.agents\skills\userland-vm\SKILL.md`）。快照里的 skills/ 只服务发布出去的副本；本机 agent 实际加载的是 `~/.agents` 那份，两边必须一致。

## 退出条件

- `--probe` 全 PASS；真实发布 `verify` PASS；`current.json` 指向期望版本。
- 没有残留的临时进程或锁文件；`qcmd history` 里对应 title 的 `finish` 记录 `exitCode=0`。

## 执行经验与改进意见（2026-12-09 首次实测）

- probe 12 项 PASS，<1 s；`guest-sdk` 生成 16.2 s（沙箱外，命中 apk 缓存）；`--no-build` 发布 4.1 s。
- 自动版本 `v0.7-git-g17db0db`：218 个发布文件、45,483,728 字节；快照目录含 220 个文件（多 `manifest.json` 与 `SHA256SUMS`）共 45,544,850 字节。
- 第二个版本 `v0.7-test1` 发布成功，`--list` 显示两版，`--rollback` 后 current 正确回指。
- 改进建议：目前默认路径是 Win32-only；若要加 APK/SDK，建议新增 `--profile` 而不是把本脚本变成第二种全平台构建器。
- 2026-12-11 再发布：`--env LDFLAGS=-lz` 可绕开本机 zlib pkg-config 缺失，完整构建 + 快照 41.2 s；`v0.7-git-g24f6354` 233 files / 46,223,341 bytes，独立 `--verify` PASS。发布脚本已把 `tools/supervisor/` 纳入白名单，否则 supervisor 的修复不会随 TEST 快照交付。

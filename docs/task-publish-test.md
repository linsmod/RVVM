# 增加 TEST 发布流程（publish-TEST.py）

## 目标与已确认决策

仓库此前只有构建/打包流程（`build_virtpass.ps1` + CI artifact），没有发布流程。本次新增一个**跨平台 Python 发布脚本**，把 Win32 构建产物做成可追溯、可校验、可回滚的 TEST 发布。

用户已确认三项设计决策：

| 项 | 决策 |
|---|---|
| 发布内容 | Win32 发布包：host exe + `bundle/{rootfs,system,apps}.tar.gz` + `guest-sdk`，等价 `build_virtpass.ps1` 的 win32 + dist 全套 |
| 发布落点 | `dist/TEST/<version>/` 不可变快照，带 `manifest.json` + `SHA256SUMS`，`current.json` 指向最新，可回滚 |
| 版本号 | 复用 Makefile 的 `VERSION`（`v0.7-git-g17db0db` 形式），`--version` 可覆盖 |

补充约束：

- **不写 ps1**，脚本用 Python，跨平台（Windows / Linux / macOS），仅标准库。
- **本机 qcmd 作为 TEST 环境**：验证时由 agent 用 `qcmd exec` 在沙箱外跑脚本；沙箱注入 `tsbx.dll` 会让 MSYS2 `cc1.exe` 崩（`0xC00004BC`），见 `../workflows/wf-build-and-test-win32.md`。qcmd 是外层执行环境，脚本本身不依赖它。
- `current` 用 `current.json` 文本指针，**不用符号链接**：Windows symlink 需要 Dev Mode / 管理员，会破坏跨平台性。

## 探索得到的事实（实现依据）

- `project.mk:854` 定义 `DIST_DIR ?= $(BUILDDIR)/dist`；`project.mk:856-864` 的 `dist` 目标依赖 `bin pack-apps pack-system fetch-rootfs`，把 host 二进制、DLL 和 `bundle/{rootfs,system,apps}.tar.gz` 装进 `dist/`。
- **不能整目录复制 `dist/`**：现有 `release.windows.x86_64/dist/` 被当作运行时目录使用，含 `runtime/rootfs/` 和大量 `.err/.out` 日志，还有用户放的 `.cmd/.ps1`。脚本必须按白名单从构建树根和 `bundle/` 挑文件。
- `guest-sdk` 是宿主侧开发产物，**不进 bundle**（`tools/pack_sdk.py` 已保证），但应进发布快照。
- 版本号可直接问 Makefile，不必自己解析 `git describe`：
  ```
  mingw32-make -s --eval='print-version: ; @echo $(VERSION)' print-version
  ```
  实测输出 `v0.7-git-g17db0db`（banner 在前，取最后一行非空）。
- `.gitignore` 的 `/*/` 已忽略根目录 `dist/`，发布快照不会误入 Git。
- 当前分支 `android-abi-host...fork/android-abi-host`，开始任务时工作区干净。

## 交付物

| 文件 | 作用 |
|---|---|
| `../tools/publish-TEST.py` | 发布脚本（唯一新增代码） |
| `docs/task-publish-test.md` | 本文件，自包含恢复点 |
| `../workflows/wf-publish-test.md` | 实际执行后沉淀的工作流 |
| `../tools/INDEX.md` | 登记新脚本 |
| `../workflows/INDEX.md` | 登记新工作流 |
| `docs/INDEX.md` | 登记本任务文档 |

## 脚本接口设计

```
python tools/publish-TEST.py                        # 构建 + 发布（默认）
python tools/publish-TEST.py --no-build             # 只发布已构建好的树
python tools/publish-TEST.py --version v0.7-test1   # 覆盖版本号
python tools/publish-TEST.py --build-dir <dir>      # 指定构建树（默认 release.windows.x86_64）
python tools/publish-TEST.py --dest <dir>           # 指定发布根（默认 dist/TEST）
python tools/publish-TEST.py --list                 # 列出快照与 current
python tools/publish-TEST.py --verify <version>     # 校验某快照
python tools/publish-TEST.py --rollback <version>   # current 回指旧版本
python tools/publish-TEST.py --probe                # 自测：临时目录 + 假产物，不构建、不写真实 dist
python tools/publish-TEST.py --replace              # 显式允许覆盖同名快照（默认拒绝，保证不可变）
```

发布快照结构：

```
dist/TEST/
  current.json                        # {"env":"TEST","version":"...","updated_at":"..."}
  <version>/
    manifest.json                     # 版本、commit、时间、文件清单(size+sha256)、来源树
    SHA256SUMS                        # <sha256>  <相对路径>，每行一个
    rvvm_*.exe / vp_*.exe / *.dll     # host 二进制与运行依赖
    bundle/{rootfs,system,apps}.tar.gz
    guest-sdk/...                     # 交叉编译 sysroot
```

## 实现步骤（恢复点）

- [x] 探索构建目标、版本串来源、产物清单、qcmd 环境约束
- [x] 实现 `tools/publish-TEST.py`：版本获取、构建、白名单收集、快照、manifest、SHA256SUMS、verify、current、list、rollback、probe
- [x] 本地跑 `--probe` 自测（含损坏文件的负向校验）
- [x] 用 `qcmd exec` 在沙箱外跑一次真实 TEST 发布并验证 current / verify / rollback
- [x] 写工作流文档并更新三个索引
- [ ] 提交

## 验证命令

```powershell
# 探测模式（不构建、不写真实 dist/，快）
python tools/publish-TEST.py --probe

# 真实 TEST 发布（经托盘宿主走出沙箱）
qcmd exec --workdir H:\github_repos\RVVM -- "python tools\publish-TEST.py --no-build --version v0.7-test1"
# 或完整构建 + 发布：
qcmd exec --workdir H:\github_repos\RVVM -- "python tools\publish-TEST.py"

# 校验与回滚
python tools/publish-TEST.py --verify v0.7-test1
python tools/publish-TEST.py --rollback v0.7-git-g17db0db
python tools/publish-TEST.py --list
```

> 注意：`qcmd exec` 是异步的，完成与退出码看 `qcmd history --json` 的 `finish` 记录，不要用固定 sleep 判断。

## 实测结果（2026-12-09）

- `--probe`：12 项 PASS，0 failure，<1 s。
- qchost 在线；`guest-sdk` 经 `qcmd exec`（title `publish-TEST sdk-gen`）在沙箱外生成，exit=0，16,228 ms，命中 `bundle/.apkcache`。
- 真实发布经 `qcmd exec`（title `publish-TEST run`）在沙箱外跑 `--no-build`，exit=0，4,146 ms；日志落在 `%APPDATA%\quickcmd\logs\exec-ed7b6989-20261209-160656-329.log`。
- 版本串自动取 Makefile：`v0.7-git-g17db0db`。发布 218 个文件 / 45,483,728 字节；快照目录 220 个文件 / 45,544,850 字节（含 `manifest.json` 与 `SHA256SUMS`）。
- 独立 `--verify v0.7-git-g17db0db`：PASS；`--list` 显示 `current: v0.7-git-g17db0db`。
- 第二个版本 `v0.7-test1` 经 qcmd 发布成功（exit=0，2,156 ms），`--list` 显示两版，回滚后 current 正确回指 `v0.7-git-g17db0db`。
- 环境约束：用户 supervisor（job-51）的 `rvvm_ash` core 在跑，为避免 relink 被锁，本次未跑 `make dist`，走 `--no-build`；未终止任何用户进程。

## 已知限制 / 遗留

- 默认构建目标固定 Win32（`make dist`）；Android APK 与 VirtPass SDK 不在 TEST 发布范围内（用户确认只要 Win32 包）。
- `--no-build` 从现有构建树取产物，构建树自身的陈旧不由此脚本负责；完整发布请走默认路径。
- 不做上传到 GitHub Release / 外部渠道；本流程的"发布"终点是本机 `dist/TEST/`。

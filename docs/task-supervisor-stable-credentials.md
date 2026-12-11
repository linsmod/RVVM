# task: supervisor 稳定凭据（发布前）

## 背景与已确认事实

2026-12-11，发布前排查“us/supervisor 重启后客户流程经常挂”。不是随机生成 token，而是凭据跟着 release 树走，且 CLI 与 daemon 选树规则不同：

- daemon PID 29108 以 `--release release.test.windows.x86_64` 启动，使用 `<release>/runtime/supervisor/token`；
- `us.py` 的 `default_token_file()` 按 token 文件 mtime 取最新的 `release.*`，实际选中 `release.w4.windows.x86_64`；
- 直接 `us doctor` 得到 `401 unauthorized`，显式 `--token-file release.test.windows.x86_64/runtime/supervisor/token` 则 `doctor: OK`；
- Web UI 把 token 缓存在 `localStorage`，发布新树或重启后容易继续提交旧 token；
- SSH 私钥 `id_ed25519` 同样按 release 树放，换树后 daemon 也可能连不上旧实例的 `auth.pub`。

用户已确认方案：**稳定凭据**——把 token 与 SSH key 放到 data-root，CLI 统一读取；保留 token 鉴权，不启用免鉴权模式。

## 目标

- token、SSH key 不再随发布/换 release 树变化。
- 同一 data-root 的 daemon 与 CLI 默认拿到同一 token，`us doctor` 不需要显式 `--token-file`。
- 保留旧 release 树凭据的一次性迁移：已有 token/key 值不变，避免正在运行的实例与客户缓存失效。
- 鉴权语义不变；不新增 loopback 免 token 路径。

## 改动点

1. `tools/supervisor/supervisor.py`
   - 新增 data-root 凭据目录 `<data-root>/supervisor/`，文件 `token`、`id_ed25519`、`id_ed25519.pub`。
   - 稳定文件不存在时，从当前 daemon 使用的 release 树旧位置复制一次；旧位置保留。
   - token 缺失才生成；权限 0600。
   - SSH key 初始化从 `Supervisor.__init__` 移到启动后的显式步骤，避免重复启动在单例探测前写文件。
2. `tools/supervisor/us.py`
   - 默认 token 顺序：显式 flags/env → `<data-root>/supervisor/token` → 旧 `release.*` token（兼容旧 daemon）。
   - 新增 `--data-root` / `US_DATA_ROOT`，与 daemon 的 data-root 对齐。
   - 修 `us doctor` 把 token 来源显示成 `runtime/runtime/supervisor/token` 的标签 bug；不显示 token 值。
3. `tools/supervisor/selftest.py`
   - 从临时 data-root 读取 token/key，不再从 release 树读取。
   - 增加“跨 release 树重启仍然能认证”的判据。
4. 文档：`docs/design-userland-supervisor.md`、`docs/INDEX.md`、`issues/INDEX.md`、`workflows/wf-build-and-test-win32.md`（如需要）、`docs/test-timing.md`。

## 验证

- `python -m py_compile tools/supervisor/{supervisor.py,us.py,selftest.py}`。
- `node --check tools/supervisor/web/app.js`（若未改前端也跑一次确认）。
- `python tools/supervisor/selftest.py --release release.test.windows.x86_64 --daemon-port 7912 --probe`。
- 迁移验证：用现有 release.test 的 token/key 执行一次稳定路径迁移，确认 value 不变、doctor OK。
- 跨树验证：同一 data-root、不同 `--release` 启停 daemon，CLI 默认 token 不变、API 200。
- 记录实际耗时到 `docs/test-timing.md`。

## 恢复点

- 初始提交：`144a1ac`（`fix: 修正断管 errno 与信号终止 wait 状态`），工作区干净。
- 不终止任务外的用户实例：当前 daemon PID 29108、core PID 50332 均非本任务启动。
- 旧凭据文件保留，迁移失败时可把 `-data-root/supervisor/` 下对应文件移回 release 旧路径。
- 若 selftest 因环境（safe-delete 钩子、用户实例占用端口）失败，按 `issues/INDEX.md` 既有记录区分，不误判为本次修复。

## 追加防呆（2026-12-11，用户确认后）

临时身份值的暴露面也已收敛：

- `us start` / `us restart` 默认 JSON 不再带 `pid`；
- `/api/instances` 列表与 `us inspect` 默认字段不再返回 `pid`、`rootfs`、`registry`；
- 这三个值仍可由 `us inspect <ref> pid rootfs registry` 显式取到，仅用于诊断；
- `tools/supervisor/selftest.py` 增加两条判据：`start` 无 pid、默认 inspect 无临时字段且显式 fields 可取；
- `tools/publish-TEST.py` 现在把 `tools/supervisor/` 一起放进快照，否则客户拿不到这些修复。

## 进度

- [x] 任务文档
- [x] daemon 稳定凭据与迁移
- [x] CLI 默认读取与 doctor 标签
- [x] selftest 与回归（跨 release 重启验证 PASS；fast selftest 末尾 prune 超时为已登记环境问题）
- [x] 文档、索引、提交
- [x] 临时字段防呆与 selftest 判据
- [x] publish-TEST 纳入 tools/supervisor
- [x] TEST 已发布：`v0.7-git-g24f6354`（`dist/TEST/current.json` 指向它，独立 verify PASS）

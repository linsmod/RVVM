# 测试耗时记录

最后核对：2026-12-11。时间为本机 Windows / release 树的实测，仅作量级参考；
并行环境或冷缓存会不同。

| 测试 | 环境 | 实测 | 备注 |
|---|---|---|---|
| `tools/us_selftest.py --probe` | Windows，mock 云 API + 临时 `US_HOME` | 3.27 s（PASS，23 checks，2026-12-12） | 客户 CLI 契约层自测；含 `auth --logout`；无真实云、supervisor 或 guest 依赖 |
| `tools/us_adapter_selftest.py --probe` | Windows，CLI → adapter → mock supervisor | 2.33 s（PASS，9 checks，2026-12-12） | 本地最小 adapter 端到端自测；含运行中实例 restart=stop+start 与 `/SKILL.md` 直接 URL GET/PUT；无真实 supervisor 或 guest 依赖 |
| `tools/publish-TEST.py --probe` | Windows，mock Skill URL 端点 | 2.3 s（PASS，20 checks，2026-12-12） | 验证快照、回滚和 Skill MD 直接 URL 发布 |
| `tools/supervisor/selftest.py`（默认 fast） | Windows，独立测试 release + 7912 daemon，单实例 | 14.8 s（PASS，2026-12-11，含 volume PUT/archive/DELETE 新增 8 项）；历史 12.3 s / 12.0 s / 9.1 s / 17.5 s | 2026-12-09 加入卷级只读 API 与 `tail`/SSE 检查（游标、reset、tail 尾行、追加跟随、流中删卷，约 3 s）；此前已有 `unit_checks`、`volume rm` 防呆；分段 daemon 2.5 s、实例约 9 s、清理 12 s |
| `tools/supervisor/selftest.py --full` | 同上，两实例并行 + 一次 ssh | 18.0 s（PASS，2026-12-09）；历史 17.2 s / 14.2 s / 26.1 s | 在 fast 基础上加 guest 侧 `/run` 隔离、`/persist` 写入、hostfs 拒绝、statfs/inode/uptime/uname，以及卷级与实例级浏览器/`us tail` 对照；本次分段：guest 13.0 s、清理 18.0 s（累计时间） |
| `tools/supervisor/selftest.py --probe`（2026-12-11） | Windows，7912 daemon，`release.test` 树，独立 data-root | 140.5 s 后在最后的 `prune --yes` 处 `TimeoutError`；前置检查全过（unit 1.1 s、daemon up 3.7 s、instances up 12.8 s、guest checks 14.1 s） | `us discovers the data-root token without --token`、`start` 无 pid、默认 inspect 无临时字段、显式 `fields=pid,rootfs` 可取均 PASS；末尾超时对应已登记的 safe-delete 批量清理钩子问题，不是本次改动 |
| 跨 release 树重启验证（2026-12-11） | `release.test` → `release.w4`，同一临时 data-root，7913 端口 | 6.5 s（PASS） | token 值保留、两轮 `us doctor` 均 0 且来源为 `<data-root>/supervisor/token` |
| `tools/publish-TEST.py`（2026-12-11 发布） | qcmd 沙箱外，`--env LDFLAGS=-lz`，完整 `make dist` + `pack_sdk` + 快照 | 41.2 s（exit 0） | `v0.7-git-g24f6354`，233 files / 46,223,341 bytes；独立 `--verify` PASS 1.7 s，`--list` 当前指针正确 |
| `tools/publish-TEST.py --no-build`（2026-12-11 发布） | qcmd 沙箱外，仅快照（job-63 supervisor 在跑，跳过 `make dist`） | 4 s（exit 0） | `v0.7-git-gec35a20-dirty`（快照目录 `userland_vm-v0.7-git-gec35a20-dirty`，含 `skills/` 白名单），234 files / 46,235,947 bytes；独立 `--verify` PASS，`--list` 当前指针正确 |
| `tools/fs_selftest.ps1` | Windows | 未计时（PASS） | 90 checks，0 failures |
| `tools/hostfs_selftest.ps1` | Windows | 未计时（PASS） | 150 checks，0 failures |
| `/data/app/test_std/bin/test_std.exe` | `rvvm_user -prefix <rootfs> /test_std`（直接，不 ssh） | < 30 s（PASS） | 159 checks，0 failed，7 skipped；times/tms 5 项 PASS，statx 在 Windows SKIP。之前经 SSH/pty 时出现的 dup(2) 基线 FAIL 在直接运行下不复现 |
| `test_std.exe`（2026-12-11） | `rvvm_user -prefix <guest-assets> /test_std.exe` | 294 ms（新增 EPIPE 检查 PASS；整体 1 failed/8 skipped） | 唯一失败是既有 `uname sysname` 基线差异 |
| `test_jobctl.exe`（2026-12-11） | `rvvm_user -prefix <guest-assets> /test_jobctl.exe` | 2.009 s（新增两条 WIFSIGNALED 断言 PASS） | 仍有 8 项既有 ctty 基线 FAIL |
| `rvvm_user -prefix <rootfs> /probe_fcntl_lock` | Windows 宿主，直接 userland | < 1 s（PASS） | fork/F_GETLK/F_SETLK/F_SETLKW/byte range/close 释放；`RVVM_TRACE=fd` 可见锁表 trace |
| `rvvm_user -prefix <rootfs> /probe_fcntl_simple` | 同上 | < 1 s（PASS） | 单进程 open/lock/getlk/unlock/close |
| `rvvm_user -prefix <rootfs> /probe_mmap_shared` | 同上 | 0.04 s（PASS） | P0：可写 `MAP_SHARED` 答 `ENODEV`、只读共享快照、私有映射不回写；P2 落地后同一探针会跑共享页用例 |

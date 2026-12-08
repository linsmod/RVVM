# 测试耗时记录

最后核对：2026-12-08。时间为本机 Windows / release 树的实测，仅作量级参考；
并行环境或冷缓存会不同。

| 测试 | 环境 | 实测 | 备注 |
|---|---|---|---|
| `tools/supervisor/selftest.py`（默认 fast） | Windows，独立测试 release + 7912 daemon，单实例 | 13.6 s（PASS，2026-12-08）；历史 6.3 s / 7.8 s | 新增 doctor/错误码/hint/stage 检查；本次实例启动约 7s，超出 <10s 目标，需留意机器负载。首跑 3 项 FAIL 是测试脚本丢弃 4xx body + inspect 白名单缺 `stage`，已修 |
| `tools/supervisor/selftest.py --full` | 同上，两实例并行 + 一次 ssh | 22.2 s（PASS，2026-12-08）；历史 12.7 s | 在 fast 基础上加 guest 侧 `/run` 隔离、`/persist` 写入、hostfs 拒绝、statfs/inode/uptime/uname；本次分段：daemon 2.7s、实例 11.8s、guest 16.7s、清理 22.1s（累计时间） |
| `tools/fs_selftest.ps1` | Windows | 未计时（PASS） | 90 checks，0 failures |
| `tools/hostfs_selftest.ps1` | Windows | 未计时（PASS） | 150 checks，0 failures |
| `/data/app/test_std/bin/test_std.exe` | `rvvm_user -prefix <rootfs> /test_std`（直接，不 ssh） | < 30 s（PASS） | 159 checks，0 failed，7 skipped；times/tms 5 项 PASS，statx 在 Windows SKIP。之前经 SSH/pty 时出现的 dup(2) 基线 FAIL 在直接运行下不复现 |
| `rvvm_user -prefix <rootfs> /probe_fcntl_lock` | Windows 宿主，直接 userland | < 1 s（PASS） | fork/F_GETLK/F_SETLK/F_SETLKW/byte range/close 释放；`RVVM_TRACE=fd` 可见锁表 trace |
| `rvvm_user -prefix <rootfs> /probe_fcntl_simple` | 同上 | < 1 s（PASS） | 单进程 open/lock/getlk/unlock/close |
| `rvvm_user -prefix <rootfs> /probe_mmap_shared` | 同上 | 0.04 s（PASS） | P0：可写 `MAP_SHARED` 答 `ENODEV`、只读共享快照、私有映射不回写；P2 落地后同一探针会跑共享页用例 |

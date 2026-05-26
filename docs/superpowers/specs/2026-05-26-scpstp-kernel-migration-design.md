# SCPS-TP Kernel Migration: v6.6 → v6.12

## Summary

Migrate SCPS-TP transparent TCP proxy gateway modifications from the
`scps-tp` branch (Linux v6.6) to the `kernel_update` branch (Linux v6.12).

## Scope

All 73 commits from `scps-tp` are migrated, organized into five sequential
commit groups ordered by dependency.

## Commit Groups

### 1. docs — Design Documentation
- Requirements analysis, high-level design, detailed design
- Test strategy, acceptance criteria, E2E test guide
- Kernel patch plan, CLAUDE.md updates
- Files: `docs/`, `CLAUDE.md`

### 2. arch/lkl — LKL Architecture
- New `tcp_proxy_hook.c`: netdev RX hook framework for TCP packet interception
- `host_ops.c`: extend with `lkl_printf`/`lkl_bug` documentation
- `Kconfig`: add `CONFIG_LKL_TCP_PROXY`
- `Makefile`: conditional build of `tcp_proxy_hook.o`
- `defconfig`: regenerated from `make defconfig`

### 3. kernel/net — Kernel Networking Patches
- TCP Option 20 (kind=20) for SCPS-TP capability negotiation (`CONFIG_TCP_SCPS_TP`)
- Transparent proxy wildcard port support (`CONFIG_IP_TRANSPARENT_PROXY`)
- `sysctl_tcp_init_cwnd`: runtime-tunable initial congestion window
- IPv4 route bypass for LKL TCP proxy (before fib_lookup)
- TSQ limit floor fix for non-paced, non-GSO connections
- sk_bound_dev_if inheritance in request sockets
- inet_saddr preservation for transparent proxy on bind
- Files: `net/ipv4/`, `include/net/`, `include/linux/`

### 4. ipacc-ng — Userspace TCP Proxy Gateway
- 24 source files: `main`, `session`, `classify`, `config`, `log`, `stats`,
  `netio` (fd/rawsock/netmap backends), `rate_ctl`, `lkl_proxy`, `tcp_hook`
- Session lookup with MAC binding, session buffer high-water FIFO
- BDP-derived TCP sysctl formulas, ARP injection for neighbour resolution
- Virtio TX virtqueue stall fix, epoll EAGAIN hot-loop fix
- Per-role stale-drop counters, WAN socket write statistics
- Files: `tools/lkl/ipacc-ng/`

### 5. tests — Test Suites
- Unit tests (8): classify, config, log, proxy, rate_ctl, scps, session, stats
- Integration tests (5): classify_adapter, classify_session, data_path, mac_pending, session_rate
- E2E tests, performance tests (perf_test_800ms), delay_relay
- Diagnostic scripts, fixtures
- Files: `tools/lkl/tests/`

## Migration Strategy

1. For each group, identify files on `scps-tp` that differ from `kernel_update`
2. Bring files over with `git checkout scps-tp -- <paths>`
3. For kernel patches (group 3), inspect each hunk against v6.12 API changes
4. Build-verify after each group commit
5. Each commit message captures root-cause/solution from original commits

## Risk Areas

- **v6.6 → v6.12 API drift**: networking subsystem may have changed function
  signatures, struct layouts, or removed/renamed symbols
- **defconfig compatibility**: v6.12 defconfig may differ significantly
- **Build integration**: ipacc-ng Makefile and Build files need to work with
  current toolchain setup

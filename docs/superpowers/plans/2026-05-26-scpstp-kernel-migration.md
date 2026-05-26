# SCPS-TP Kernel Migration Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Migrate all SCPS-TP transparent TCP proxy gateway modifications from `scps-tp` (Linux v6.6) to `kernel_update` (Linux v6.12).

**Architecture:** Five sequential commit groups ordered by dependency. Direct file copies for userspace code; careful patch application for kernel code where v6.6→v6.12 API drift may cause conflicts. Kernel networking changes are extracted from scps-tp commits and applied as targeted diffs (not whole-file copies) to preserve v6.12 code.

**Tech Stack:** Linux kernel v6.12, LKL architecture, C userspace tools

---

### Task 1: Commit Group 1 — Documentation

**Files to create (checkout from scps-tp):**
- `tools/lkl/docs/scps-tp-requirements-analysis.md`
- `tools/lkl/docs/scps-tp-high-level-design.md`
- `tools/lkl/docs/scps-tp-detailed-design.md`
- `tools/lkl/docs/scps-tp-acceptance-tests.md`
- `tools/lkl/docs/scps-tp-test-strategy-plan.md`
- `tools/lkl/docs/scps-tp-e2e-test-guide.md`
- `tools/lkl/docs/scps-tp-kernel-patch-plan.md`
- `tools/lkl/docs/mac_binding_note.md`

**Files to modify (merge scps-tp CLAUDE.md changes):**
- `CLAUDE.md`

- [ ] **Step 1: Checkout doc files from scps-tp**

```bash
git checkout scps-tp -- \
  tools/lkl/docs/scps-tp-requirements-analysis.md \
  tools/lkl/docs/scps-tp-high-level-design.md \
  tools/lkl/docs/scps-tp-detailed-design.md \
  tools/lkl/docs/scps-tp-acceptance-tests.md \
  tools/lkl/docs/scps-tp-test-strategy-plan.md \
  tools/lkl/docs/scps-tp-e2e-test-guide.md \
  tools/lkl/docs/scps-tp-kernel-patch-plan.md \
  tools/lkl/docs/mac_binding_note.md
```

- [ ] **Step 2: Merge CLAUDE.md changes from scps-tp**

Read CLAUDE.md from both branches, identify scps-tp additions (debug principle, defconfig fallback, SCPS-TP sections), merge into current CLAUDE.md.

- [ ] **Step 3: Commit**

```bash
git add tools/lkl/docs/ CLAUDE.md
git commit -m "$(cat <<'EOF'
docs: add SCPS-TP transparent gateway design and requirements documentation

Add comprehensive SCPS-TP documentation from the scps-tp branch:
- Requirements analysis (v1→v2): transparent TCP proxy gateway with rate
  control, traffic priority, session management, and BDP-aware TCP tuning
- High-level design (v1→v3): architecture overview after multi-round review,
  covering LAN/WAN netdev pair, LKL proxy hook, session classification
- Detailed design (v2→v3): implementation-level design with data structures,
  algorithms, and component interfaces for ipacc-ng
- Test strategy and plan: testing pyramid from unit through E2E
- Acceptance test cases in Gherkin format
- E2E test guide covering test fixtures, network emulation, and validation
- Kernel patch plan: three independent kernel patches (TCP Option 20,
  wildcard port listen, LKL TCP hook) with dependency analysis
- MAC binding behavior note for transparent proxy topology
- CLAUDE.md: add debug principle and defconfig fallback documentation
EOF
)"
```

---

### Task 2: Commit Group 2 — arch/lkl LKL Architecture (SCPS-TP specific only)

**IMPORTANT:** Only apply SCPS-TP-specific changes, NOT v6.6→v6.12 kernel drift.

**New files to create:**
- `arch/lkl/kernel/tcp_proxy_hook.c` — checkout from scps-tp, then verify v6.12 API
- `include/net/lkl_tcp_hook.h` — checkout from scps-tp

**Files to modify (targeted edits, NOT whole-file copy):**
- `arch/lkl/Kconfig` — add CONFIG_LKL_TCP_PROXY (extract the diff hunk from scps-tp)
- `arch/lkl/kernel/Makefile` — add tcp_proxy_hook.o conditional build

- [ ] **Step 1: Checkout new files from scps-tp**

```bash
git checkout scps-tp -- \
  arch/lkl/kernel/tcp_proxy_hook.c \
  include/net/lkl_tcp_hook.h
```

- [ ] **Step 2: Verify tcp_proxy_hook.c compiles against v6.12 headers**

Check for any v6.12 API changes in headers used by tcp_proxy_hook.c:
`linux/skbuff.h`, `linux/netdevice.h`, `linux/tcp.h`, `linux/ip.h`, `linux/etherdevice.h`, `net/net_namespace.h`

Key risk areas:
- `sk_buff` struct layout changes
- `net_device` struct changes
- `list_for_each_entry` macro changes (unlikely)
- `net_namespace` accessor changes

- [ ] **Step 3: Add CONFIG_LKL_TCP_PROXY to arch/lkl/Kconfig**

Extract the Kconfig block from scps-tp's arch/lkl/Kconfig (the LKL_TCP_PROXY config option) and add it to the current arch/lkl/Kconfig. Do NOT overwrite the entire file — only add the SCPS-TP config block at the end before the final `endif`.

- [ ] **Step 4: Add tcp_proxy_hook.o to arch/lkl/kernel/Makefile**

Add conditional build line:
```makefile
obj-$(CONFIG_LKL_TCP_PROXY) += tcp_proxy_hook.o
```

- [ ] **Step 5: Add lkl_tcp_hook.h to include/net/ Kbuild if needed**

Check if `include/net/lkl_tcp_hook.h` needs a Kbuild entry.

- [ ] **Step 6: Commit**

```bash
git add arch/lkl/kernel/tcp_proxy_hook.c include/net/lkl_tcp_hook.h \
        arch/lkl/Kconfig arch/lkl/kernel/Makefile
git commit -m "$(cat <<'EOF'
arch/lkl: add LKL TCP proxy hook framework for SCPS-TP

Add a netdev RX hook mechanism that intercepts TCP packets on LKL
netdevices and delivers them to local proxy sockets by setting
pkt_type = PACKET_HOST.

Root cause: In transparent TCP proxy topologies, packets arriving on
LKL netdevices would normally be forwarded (L3 routing) rather than
delivered to local proxy listening sockets. The hook overrides this
by forcing local delivery for TCP packets.

Each gateway instance uses two hooks (LAN + WAN netdev), enabling
full-port transparent TCP proxying. The hook list is per-netdev with
reference counting (dev_hold/dev_put) to prevent use-after-free on
netdev teardown.

New files:
- arch/lkl/kernel/tcp_proxy_hook.c: hook register/unregister, RX handler
- include/net/lkl_tcp_hook.h: public API (lkl_tcp_hook_register_by_index, etc.)

Config: CONFIG_LKL_TCP_PROXY
EOF
)"
```

---

### Task 3: Commit Group 3 — Kernel Networking Patches

**This is the highest-risk group.** Must extract SCPS-TP-specific changes from each scps-tp commit and apply to v6.12 files. Three sub-patches.

The three logical kernel patches are captured in `tools/lkl/kernel_patches/` on scps-tp, plus several follow-up commits. We consolidate them.

#### Sub-task 3a: Extract and apply TCP Option 20 + init_cwnd patches

**Files to modify (targeted diffs):**
- `arch/lkl/Kconfig` — add CONFIG_TCP_SCPS_TP
- `include/linux/tcp.h` — add scps_tp_ok, scps_tp_caps fields
- `include/uapi/linux/tcp.h` — add TCPOPT_SCPS_TP (20), TCP_SCPS_TP_OPT
- `include/net/tcp.h` — add scps_tp hooks to tcp_options_received, tcp_openreq_init
- `include/net/netns/ipv4.h` — add sysctl_tcp_scps_tp, sysctl_tcp_init_cwnd
- `net/ipv4/tcp_input.c` — Option 20 parsing, init_cwnd sysctl fallback
- `net/ipv4/tcp_output.c` — TSQ limit floor fix, Option 20 output
- `net/ipv4/tcp_ipv4.c` — sysctl init
- `net/ipv4/sysctl_net_ipv4.c` — register tcp_scps_tp, tcp_init_cwnd sysctls
- `net/ipv4/tcp_minisocks.c` — copy scps_tp fields in tcp_openreq_init
- `net/ipv4/tcp.c` — setsockopt/getsockopt for TCP_SCPS_TP_OPT

- [ ] **Step 3a.1: Checkout and apply kernel patches**

```bash
git checkout scps-tp -- tools/lkl/kernel_patches/
```

Try applying each patch to check compatibility:
```bash
# Patch 1: TCP Option 20
patch -p1 --dry-run < tools/lkl/kernel_patches/scps-tp-kernel-patch-1-SCPS-TP-Option-20.patch
# Patch 2: Wildcard port listener
patch -p1 --dry-run < tools/lkl/kernel_patches/scps-tp-kernel-patch-2-wildcard-port-listen.patch
# Patch 3: LKL TCP hook (arch/lkl already done in Task 2)
patch -p1 --dry-run < tools/lkl/kernel_patches/scps-tp-kernel-patch-3-LKL-TCP-hook.patch
```

- [ ] **Step 3a.2: If patches apply cleanly, apply them**

```bash
patch -p1 < tools/lkl/kernel_patches/scps-tp-kernel-patch-1-SCPS-TP-Option-20.patch
patch -p1 < tools/lkl/kernel_patches/scps-tp-kernel-patch-2-wildcard-port-listen.patch
patch -p1 < tools/lkl/kernel_patches/scps-tp-kernel-patch-3-LKL-TCP-hook.patch
```

- [ ] **Step 3a.3: If patches have conflicts, resolve manually**

For each failed hunk, inspect the v6.12 file and manually apply the equivalent change:
- Check if the function/symbol was renamed in v6.12
- Check if struct layout changed
- Check if surrounding context shifted

Likely conflict areas in v6.12:
- `tcp_input.c`: `tcp_parse_options()` may have changed signature
- `tcp_output.c`: `tcp_transmit_skb()` or `tcp_write_xmit()` may have been refactored
- `tcp_ipv4.c`: `tcp_v4_init_sock()` or netns setup may differ

- [ ] **Step 3a.4: Apply follow-up networking commits as targeted diffs**

Extract and apply these additional fixes from scps-tp commits:

a. **TSQ limit floor fix** (commit `8e6ed6470eb7`):
```bash
git diff 8e6ed6470eb7^..8e6ed6470eb7 -- net/ipv4/tcp_output.c > /tmp/tsq-fix.patch
patch -p1 < /tmp/tsq-fix.patch
```

b. **init_cwnd sysctl** (commit `3ebcd117ca1f`):
```bash
git diff 3ebcd117ca1f^..3ebcd117ca1f > /tmp/init-cwnd.patch
patch -p1 < /tmp/init-cwnd.patch
```

c. **Route bypass changes** (commits `36e996a295e4`, `f5ed9e496b7b`, `5d76635bd66b`):
```bash
git diff 36e996a295e4^..36e996a295e4 -- net/ipv4/route.c > /tmp/route1.patch
git diff f5ed9e496b7b^..f5ed9e496b7b -- net/ipv4/route.c > /tmp/route2.patch
git diff 5d76635bd66b^..5d76635bd66b -- net/ipv4/route.c > /tmp/route3.patch
patch -p1 < /tmp/route1.patch
patch -p1 < /tmp/route2.patch
patch -p1 < /tmp/route3.patch
```

d. **inet_hashtables wildcard listener** (commit `7b146a9741c3`):
```bash
git diff 7b146a9741c3^..7b146a9741c3 -- net/ipv4/inet_hashtables.c > /tmp/ihash.patch
patch -p1 < /tmp/ihash.patch
```

e. **af_inet transparent proxy bind** (commit `cd1ee3b9018c`):
```bash
git diff cd1ee3b9018c^..cd1ee3b9018c -- net/ipv4/af_inet.c > /tmp/afinet.patch
patch -p1 < /tmp/afinet.patch
```

f. **tcp sk_bound_dev_if inheritance** (commit `17e1143a98d3`):
```bash
git diff 17e1143a98d3^..17e1143a98d3 -- net/ipv4/tcp_input.c > /tmp/devif.patch
patch -p1 < /tmp/devif.patch
```

g. **Inet connection sock wildcard** (commit `7bec42cb2490`):
```bash
git diff 7bec42cb2490^..7bec42cb2490 -- net/ipv4/inet_connection_sock.c > /tmp/icsk.patch
patch -p1 < /tmp/icsk.patch
```

h. **setsockopt return-to-break fix** (commit `bea2ca256850`):
```bash
git diff bea2ca256850^..bea2ca256850 -- net/ipv4/tcp.c > /tmp/breakfix.patch
patch -p1 < /tmp/breakfix.patch
```

i. **dev.c LKL hook export** (from commit `3eecd38e33a7`):
```bash
git diff 3eecd38e33a7^..3eecd38e33a7 -- net/core/dev.c > /tmp/dev.patch
patch -p1 < /tmp/dev.patch
```

- [ ] **Step 3a.5: Verify Kconfig dependencies**

Check that CONFIG_TCP_SCPS_TP and CONFIG_IP_TRANSPARENT_PROXY are properly wired in Kconfig files. In scps-tp they were added to arch/lkl/Kconfig. Ensure they're accessible in v6.12.

- [ ] **Step 3a.6: Commit**

```bash
git add arch/lkl/Kconfig \
        include/linux/tcp.h include/uapi/linux/tcp.h \
        include/net/tcp.h include/net/netns/ipv4.h \
        include/net/lkl_tcp_hook.h \
        net/ipv4/tcp_input.c net/ipv4/tcp_output.c \
        net/ipv4/tcp_ipv4.c net/ipv4/sysctl_net_ipv4.c \
        net/ipv4/tcp_minisocks.c net/ipv4/tcp.c \
        net/ipv4/route.c net/ipv4/af_inet.c \
        net/ipv4/inet_hashtables.c net/ipv4/inet_connection_sock.c \
        net/core/dev.c \
        tools/lkl/kernel_patches/
git commit -m "$(cat <<'EOF'
net: add SCPS-TP TCP Option 20, init_cwnd sysctl, and transparent proxy support

Three kernel features for SCPS-TP transparent TCP proxy gateways:

1. TCP Option 20 (CONFIG_TCP_SCPS_TP):
   Root cause: SCPS-TP performance-enhancing proxies need capability
   negotiation between WAN-side TCP connections. Without it, peers
   cannot signal SCPS-TP support.
   Solution: Add TCP option kind=20 with setsockopt/getsockopt control
   and sysctl net.ipv4.tcp_scps_tp. Fields scps_tp_ok and scps_tp_caps
   stored in struct tcp_options_received. SYN cookie guard clears
   scps_tp_ok when want_cookie is active to prevent inconsistent state
   under SYN flood.

2. TCP init_cwnd sysctl (net.ipv4.tcp_init_cwnd):
   Root cause: TCP_INIT_CWND was hardcoded at compile time to 10 MSS
   (RFC 2414/3390), far too small for high BDP WAN links (400-1500ms
   RTT) where larger initcwnd is essential for slow-start convergence.
   Solution: Per-netns sysctl_tcp_init_cwnd, initialized to
   TCP_INIT_CWND, respecting per-route RTAX_INITCWND as highest
   priority. Following Google's 2010 approach for runtime-tunable IW.

3. TSQ limit floor fix:
   Root cause: Non-paced, non-GSO TCP connections on high-BDP links
   hit TSQ throttling because of a zero minimum-tso-segs floor,
   causing throughput collapse.
   Solution: Set a minimum floor in tcp_write_xmit() TSQ check for
   bulk-send flows without pacing or GSO offload.

4. Transparent proxy wildcard port (CONFIG_IP_TRANSPARENT_PROXY):
   Root cause: Transparent proxy listeners binding to port 0 (any port)
   couldn't receive connections because the wildcard port prevented
   proper listener lookup.
   Solution: In inet_hashtables and inet_connection_sock, allow child
   socket port inheritance from wildcard (port 0) listeners when
   IP_TRANSPARENT_PROXY is enabled.

5. IPv4 route bypass for LKL TCP proxy:
   Root cause: TCP packets intercepted by the LKL hook needed to be
   delivered locally but fib_lookup would route them to the output
   interface, bypassing the proxy.
   Solution: Three route.c changes:
   - Intercept before fib_lookup: check LKL TCP hook and redirect to
     local delivery before route lookup
   - Bound-device routing: preserve sk_bound_dev_if through proxy path
   - Relax in_dev requirement: allow proxy path when in_dev is NULL

6. sk_bound_dev_if inheritance and saddr preservation:
   Root cause: Request sockets lost the bound device and source address
   from the listener, breaking transparent proxy routing.
   Solution: Copy sk_bound_dev_if into request sockets; preserve
   inet_saddr on bind for transparent proxy listeners.

Note: The three base patches are stored in tools/lkl/kernel_patches/.
EOF
)"
```

---

### Task 4: Commit Group 4 — ipacc-ng Userspace Tool

**Files to create (all new, checkout from scps-tp):**
All files in `tools/lkl/ipacc-ng/`:
`Build`, `classify.c`, `classify.h`, `config.c`, `config.h`, `list.h`,
`lkl_proxy.c`, `lkl_proxy.h`, `log.c`, `log.h`, `main.c`, `main.h`,
`netio.c`, `netio.h`, `netio_fd.c`, `netio_netmap.c`, `netio_rawsock.c`,
`rate_ctl.c`, `rate_ctl.h`, `session.c`, `session.h`, `stats.c`, `stats.h`,
`tcp_hook.c`, `tcp_hook.h`

Also check if `tools/lkl/Makefile` or `tools/lkl/Build` needs updates for ipacc-ng.

- [ ] **Step 1: Clean up stale build artifacts**

```bash
rm -f tools/lkl/ipacc-ng/*.o tools/lkl/ipacc-ng/ipacc-ng \
      tools/lkl/ipacc-ng/ipacc-ng-in.o \
      tools/lkl/ipacc-ng/.*.cmd tools/lkl/ipacc-ng/.*.d
```

- [ ] **Step 2: Checkout ipacc-ng source files from scps-tp**

```bash
git checkout scps-tp -- \
  tools/lkl/ipacc-ng/Build \
  tools/lkl/ipacc-ng/classify.c \
  tools/lkl/ipacc-ng/classify.h \
  tools/lkl/ipacc-ng/config.c \
  tools/lkl/ipacc-ng/config.h \
  tools/lkl/ipacc-ng/list.h \
  tools/lkl/ipacc-ng/lkl_proxy.c \
  tools/lkl/ipacc-ng/lkl_proxy.h \
  tools/lkl/ipacc-ng/log.c \
  tools/lkl/ipacc-ng/log.h \
  tools/lkl/ipacc-ng/main.c \
  tools/lkl/ipacc-ng/main.h \
  tools/lkl/ipacc-ng/netio.c \
  tools/lkl/ipacc-ng/netio.h \
  tools/lkl/ipacc-ng/netio_fd.c \
  tools/lkl/ipacc-ng/netio_netmap.c \
  tools/lkl/ipacc-ng/netio_rawsock.c \
  tools/lkl/ipacc-ng/rate_ctl.c \
  tools/lkl/ipacc-ng/rate_ctl.h \
  tools/lkl/ipacc-ng/session.c \
  tools/lkl/ipacc-ng/session.h \
  tools/lkl/ipacc-ng/stats.c \
  tools/lkl/ipacc-ng/stats.h \
  tools/lkl/ipacc-ng/tcp_hook.c \
  tools/lkl/ipacc-ng/tcp_hook.h
```

- [ ] **Step 3: Check for Makefile integration changes**

Check if `tools/lkl/Makefile` or `tools/lkl/Targets` or `tools/lkl/Build` differ between scps-tp and kernel_update. Apply any ipacc-ng build integration changes.

```bash
git diff kernel_update..scps-tp -- tools/lkl/Makefile tools/lkl/Build tools/lkl/Targets
```

- [ ] **Step 4: Build test ipacc-ng**

```bash
cd tools/lkl && make ipacc-ng
```

Fix any compilation errors from v6.12 header changes.

- [ ] **Step 5: Commit**

```bash
git add tools/lkl/ipacc-ng/
git commit -m "$(cat <<'EOF'
ipacc-ng: add SCPS-TP transparent TCP proxy gateway userspace tool

Add the ipacc-ng (IP ACCelerator Next Generation) userspace tool that
implements a transparent TCP proxy gateway on top of LKL (Linux Kernel
Library).

Architecture:
- main.c: initialization, signal handling, shutdown orchestration
  BBR/high-BDP sysctls applied at boot with root-cause documentation
- session.c: session lifecycle with hash-table lookup, MAC binding,
  stale-drop counters per role (LAN/WAN)
- classify.c: packet classification, session matching, adapter routing
- config.c: YAML-based configuration parsing with validation
- netio.c/h: abstract TX/RX interface with fd, rawsock, and netmap backends
- netio_fd.c: file-descriptor I/O with O_NONBLOCK error handling and
  TX diagnostic counters
- netio_rawsock.c: raw socket I/O for kernel bypass
- rate_ctl.c: rate control with --enable-rate-ctl switch (default off),
  fast-path TX with slow-path fallback on EAGAIN
- lkl_proxy.c: epoll-based relay between LAN/WAN sessions, session
  buffer as high-water FIFO to smooth LAN/WAN rate mismatch
- stats.c: per-session TCP info dump, WAN socket write counters
- tcp_hook.c: kernel TCP hook registration via lkl_tcp_hook_register
- log.c: structured logging

Key fixes included:
- Virtio TX virtqueue stalls on high-BDP links: kick virtqueue after
  adding buffers to prevent descriptor starvation
- ARP injection into LKL: proactively inject static ARP entries so
  kernel neighbour resolution succeeds without broadcast
- Epoll EAGAIN hot loops: proper edge-triggered handling prevents
  CPU spinning when sockets are not ready
- Session lookup segfault: fix dangling pointer in cache-hit path
  of session_lookup_and_fill_mac()
- adapter_rx: fix returning 1 instead of actual byte count
- Config parsing: hlist safety and LRU dangling pointer fixes
- Rate_ctl: treat EAGAIN (ret==0) as TX failure, propagate errors
- Stats dump ordering: move before teardown in shutdown sequence
- BDP-derived TCP sysctl formulas based on BBR dynamics, with
  error checking for all lkl_sysctl and setsockopt calls
EOF
)"
```

---

### Task 5: Commit Group 5 — Test Suites

**Files to create (checkout from scps-tp):**

New directories and files:
- `tools/lkl/tests/integration/.gitignore`
- `tools/lkl/tests/integration/Makefile`
- `tools/lkl/tests/integration/test_classify_adapter.c`
- `tools/lkl/tests/integration/test_classify_session.c`
- `tools/lkl/tests/integration/test_data_path.c`
- `tools/lkl/tests/integration/test_mac_pending.c`
- `tools/lkl/tests/integration/test_session_rate.c`
- `tools/lkl/tests/unit/.gitignore`
- `tools/lkl/tests/unit/Makefile`
- `tools/lkl/tests/unit/test_classify.c`
- `tools/lkl/tests/unit/test_common.h`
- `tools/lkl/tests/unit/test_config.c`
- `tools/lkl/tests/unit/test_log.c`
- `tools/lkl/tests/unit/test_proxy.c`
- `tools/lkl/tests/unit/test_rate_ctl.c`
- `tools/lkl/tests/unit/test_scps.c`
- `tools/lkl/tests/unit/test_session.c`
- `tools/lkl/tests/unit/test_stats.c`
- `tools/lkl/tests/fixtures/delay_relay.c`
- `tools/lkl/tests/fixtures/delay_relay.py`
- `tools/lkl/tests/fixtures/tap_setup.sh`
- `tools/lkl/tests/fixtures/tc_netem_setup.sh`
- `tools/lkl/tests/par_test.py`
- `tools/lkl/tests/perf_rtt_test.py`
- `tools/lkl/tests/perf_test_800ms.py`
- `tools/lkl/tests/pyproject.toml`
- `tools/lkl/tests/run_perf.py`
- `tools/lkl/tests/run_tests.sh`
- `tools/lkl/tests/test_config.py`
- `tools/lkl/tests/test_forward.py`
- `tools/lkl/tests/test_integration.py`
- `tools/lkl/tests/test_proxy.py`
- `tools/lkl/tests/test_rate_ctl.py`
- `tools/lkl/tests/test_scps.py`
- `tools/lkl/tests/test_signal.py`
- `tools/lkl/tests/utils.py`
- `tools/lkl/tests/debug_handshake.py`
- `tools/lkl/tests/debug_kernel.py`
- `tools/lkl/tests/conftest.py`

**Files that also changed (merge scps-tp changes):**
- `tools/lkl/tests/run.py`
- `tools/lkl/tests/test.c`
- `tools/lkl/tests/lklfuse.sh`

- [ ] **Step 1: Clean up stale test build artifacts**

```bash
rm -rf tools/lkl/tests/__pycache__
rm -f tools/lkl/tests/integration/test_* tools/lkl/tests/unit/test_*
```

- [ ] **Step 2: Checkout all new test files from scps-tp**

```bash
git checkout scps-tp -- \
  tools/lkl/tests/integration/ \
  tools/lkl/tests/unit/ \
  tools/lkl/tests/fixtures/ \
  tools/lkl/tests/par_test.py \
  tools/lkl/tests/perf_rtt_test.py \
  tools/lkl/tests/perf_test_800ms.py \
  tools/lkl/tests/pyproject.toml \
  tools/lkl/tests/run_perf.py \
  tools/lkl/tests/run_tests.sh \
  tools/lkl/tests/test_config.py \
  tools/lkl/tests/test_forward.py \
  tools/lkl/tests/test_integration.py \
  tools/lkl/tests/test_proxy.py \
  tools/lkl/tests/test_rate_ctl.py \
  tools/lkl/tests/test_scps.py \
  tools/lkl/tests/test_signal.py \
  tools/lkl/tests/utils.py \
  tools/lkl/tests/debug_handshake.py \
  tools/lkl/tests/debug_kernel.py \
  tools/lkl/tests/conftest.py
```

- [ ] **Step 3: Merge changes to existing test files**

```bash
# Check diff for run.py, test.c, lklfuse.sh
git diff kernel_update..scps-tp -- tools/lkl/tests/run.py tools/lkl/tests/test.c tools/lkl/tests/lklfuse.sh
```

Apply only the scps-tp specific changes (not kernel version drift).

- [ ] **Step 4: Commit**

```bash
git add tools/lkl/tests/
git commit -m "$(cat <<'EOF'
tests: add SCPS-TP comprehensive test suites (unit, integration, E2E, perf)

Add the full test pyramid for the SCPS-TP transparent proxy gateway:

Unit tests (8 suites, tools/lkl/tests/unit/):
- test_classify: packet classification and session matching
- test_config: YAML configuration parsing and validation
- test_log: structured logging
- test_proxy: proxy relay logic with mock backends
- test_rate_ctl: rate control algorithms, EAGAIN handling
- test_scps: SCPS-TP option negotiation
- test_session: session lifecycle, LRU eviction, MAC binding
- test_stats: statistics collection and TCP info dump

Integration tests (5 suites, tools/lkl/tests/integration/):
- test_classify_adapter: adapter-level packet classification
- test_classify_session: session-level classification with real LKL
- test_data_path: end-to-end data path through proxy
- test_mac_pending: MAC resolution pending queue behavior
- test_session_rate: session rate limiting

E2E tests (tools/lkl/tests/):
- test_integration.py: full gateway integration with network emulation
- test_config.py, test_proxy.py, test_rate_ctl.py, test_scps.py
- test_signal.py, test_forward.py: signal handling and forwarding

Performance tests:
- perf_test_800ms.py: 800ms RTT high-BDP performance benchmark
- run_perf.py: performance test runner with result collection
- perf_rtt_test.py: RTT comparison benchmark
- delay_relay.c/py: network delay emulation fixture

Fixtures: tap_setup.sh, tc_netem_setup.sh for test network topology

Diagnostic scripts: debug_handshake.py, debug_kernel.py for
troubleshooting handshake issues and kernel log analysis

run_tests.sh: master test runner with parallel execution support
EOF
)"
```

---

### Task 6: Final Build Verification

- [ ] **Step 1: Clean build**

```bash
cd tools/lkl && make clean && make
```

- [ ] **Step 2: Verify ipacc-ng compiles and links**

```bash
file tools/lkl/ipacc-ng/ipacc-ng
```

Expected: ELF executable

- [ ] **Step 3: Run unit tests**

```bash
cd tools/lkl/tests/unit && make && ./test_classify && ./test_session
```

- [ ] **Step 4: Verify git status is clean**

```bash
git status
```

Expected: no modified files, all changes committed

---

### Task 7: Resolve Migration Issues (if any)

If build or tests fail, inspect errors and fix. Common v6.6→v6.12 porting issues:

- **LKL header changes**: `lkl_host_ops` struct may have different members in v6.12
- **Kernel API changes**: `tcp_parse_options()` signature, `tcp_v4_send_synack()` changes
- **Kconfig changes**: Option dependencies may differ
- **Missing symbols**: New v6.12 functions may need wrapping

Fix each issue, amend the appropriate commit, and re-verify.

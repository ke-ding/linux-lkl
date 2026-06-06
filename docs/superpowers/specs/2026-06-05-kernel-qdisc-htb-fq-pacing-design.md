# Replace Pacing Module with Kernel HTB+FQ Qdisc

> Date: 2026-06-05 | Status: approved | Branch: `kern_pacing`

## Motivation

Remove the ~750-line userspace pacing module (`pacing.c`/`pacing.h`) and replace it
with equivalent kernel-side qdisc scheduling using HTB+FQ.  The kernel has mature,
well-tested implementations of both schedulers; using them eliminates a bespoke
drain thread, two SPSC ring buffers, and a wall-clock credit model that must be
maintained alongside the kernel.

## Architecture

```mermaid
flowchart TD
    NIC_LAN["Physical NIC LAN"]
    NIC_WAN["Physical NIC WAN"]

    ADP_LAN["adapter_rx/tx<br/>LAN netdev"]
    ADP_WAN["adapter_rx/tx<br/>WAN netdev"]

    RX["LAN netdev RX<br/>tcp_hook: PACKET_HOST"]
    LISTEN["TCP listener"]
    ACCEPT["proxy_accept<br/>LAN socket"]
    RELAY["proxy_relay<br/>epoll data relay"]
    CONNECT["proxy_connect<br/>WAN socket BBR"]
    TCP_TX["TCP stack TX"]

    DQX["dev_queue_xmit<br/>WAN netdev"]
    RAW_SOCK["AF_PACKET raw socket<br/>bound to WAN netdev"]

    HTB["HTB root qdisc<br/>rate=WAN_bw<br/>burst=pacing_burst"]
    TCP_CLASS["class 1:1 TCP<br/>prio 0<br/>rate=(100-N)% ceil=100%"]
    NONTCP_CLASS["class 1:2 non-TCP<br/>prio 1<br/>rate=N% ceil=100%"]
    FQ1["FQ per-flow pacing"]
    FQ2["FQ fair queuing"]

    NIC_LAN <--> ADP_LAN
    NIC_WAN <--> ADP_WAN

    ADP_LAN -->|"TCP"| RX
    ADP_LAN -->|"non-TCP ARP ICMP UDP ..."| RAW_SOCK
    ADP_WAN -->|"WAN RX"| CONNECT
    ADP_WAN -->|"non-TCP"| ADP_LAN

    RX --> LISTEN
    LISTEN --> ACCEPT
    ACCEPT --> RELAY
    RELAY --> CONNECT
    CONNECT --> TCP_TX
    TCP_TX --> DQX
    RAW_SOCK --> DQX

    DQX --> HTB
    HTB -->|"ip_proto=6"| TCP_CLASS
    TCP_CLASS --> FQ1
    HTB -->|"default"| NONTCP_CLASS
    NONTCP_CLASS --> FQ2
    FQ1 --> ADP_WAN
    FQ2 --> ADP_WAN
```

### Rate-control logic

```
HTB root qdisc on eth<N> (WAN-facing netdev):
  rate = WAN_bandwidth, ceil = WAN_bandwidth
  burst = pacing_burst (downstream device buffer, default 128KB)

    class 1:1 — TCP
      filter: cls_flower ip_proto == 6
      rate   = (100 - max_non_tcp_pct)% WAN_bw   (default 90%)
      ceil   = 100% WAN_bw
      burst  = pacing_burst
      leaf qdisc: FQ (per-flow pacing via sk_pacing_rate)

    class 1:2 — non-TCP (ARP, ICMP, UDP, DNS, …)
      filter: HTB default class (unmatched traffic)
      rate   = max_non_tcp_pct% WAN_bw   (configurable, default 10% — minimum guarantee)
      ceil   = 100% WAN_bw               (can borrow idle bandwidth when TCP is quiet)
      burst  = pacing_burst * max_non_tcp_pct / 100 (scaled to rate share)
      cburst = pacing_burst              (full burst for borrowed traffic)
      leaf qdisc: FQ (fair queuing)
```

Key properties:
- **TCP gets priority** — HTB prio 0 dequeued before prio 1
- **non-TCP never starves** — `max_non_tcp_pct`% rate guarantee (default 10%), even under TCP flood
- **TCP takes 100% when non-TCP is idle** — the non-TCP rate is a *guarantee*, not a
  reservation; when class 1:2 has no backlog, class 1:1's ceil=100% allows it to
  consume the full bandwidth without any "borrow" traversal overhead
- **Flat 2-class tree** — only one parent; borrow traversal is O(1), CPU overhead
  is negligible. Both classes `ceil=100%`, so idle bandwidth is always fully utilized
- **FQ per-flow pacing** — BBR sets `sk_pacing_rate`; FQ enforces it per-socket,
  replacing the old credit-accumulation drain loop

### Data-flow changes

**WAN egress path:**

Today:
```
proxy WAN socket send() → LKL TCP TX → dev_queue_xmit(WAN netdev)
  → virtio_net → adapter_tx() → classify → ipmac → pacing_enqueue()
  → SPSC ring → drain thread (credit + 3-round scheduling)
  → AF_PACKET sendto → physical WAN NIC
```

After:
```
proxy WAN socket send() → LKL TCP TX → dev_queue_xmit(WAN netdev)
  → HTB+FQ qdisc (pacing + scheduling inside kernel)
  → virtio_net → adapter_tx() → classify → ipmac
  → AF_PACKET sendto → physical WAN NIC  (direct, no queue)
```

**Proxy layer — UNCHANGED:**
```
LAN NIC → adapter_rx() → LKL netdev RX → tcp_hook (PACKET_HOST)
  → local TCP listener → proxy_accept() → proxy_relay() → proxy_connect()
  → WAN TCP socket → ... (egress path above)
```
The proxy (lkl_proxy.c, tcp_hook.c, session.c) is **not modified** by this change.

**Non-TCP injection** (adapter_rx):

Today non-TCP bypasses LKL entirely and is forwarded host-side.  `ip_forward`
would only forward IP packets — ARP and other L2 protocols would be lost.

After this change, non-TCP (including ARP, ICMP, UDP, and all other L2 frames)
is sent through a LKL `AF_PACKET` + `SOCK_RAW` socket bound to the WAN netdev.
The kernel's `packet_sendmsg()` → `packet_xmit()` → `dev_queue_xmit()` path
guarantees the frame passes through the HTB+FQ qdisc before reaching
`adapter_tx()`.  This handles *every* L2 frame type uniformly — no special
casing for IP vs non-IP, no `ip_forward` dependency.

Classification: cls_flower with `ip_proto=6` matches TCP → class 1:1.
Everything else (UDP, ICMP, ARP, unknown L2) fails to match any flower filter
and falls into the HTB default class 1:2 (non-TCP).  ARP's `skb->protocol` is
`ETH_P_ARP`, so the flower `ip_proto` key is inapplicable — correct fallthrough.

WAN→LAN non-TCP continues to be forwarded directly (LAN side has no qdisc
and doesn't need pacing).

## Kernel Configuration

Enable in `arch/lkl/configs/defconfig`:
```
CONFIG_NET_SCHED=y
CONFIG_NET_SCH_HTB=y
CONFIG_NET_SCH_FQ=y
CONFIG_NET_CLS_FLOWER=y
CONFIG_NET_CLS=y
```

These are standard, well-tested kernel modules present in `net/sched/`:
- `sch_htb.c` — Hierarchical Token Bucket
- `sch_fq.c` — Fair Queue (per-flow pacing)
- `cls_flower.c` — Flower classifier

## Lib API Extensions

Extend `tools/lkl/lib/net.c` with:

```c
/* Add a class to an existing qdisc */
int lkl_class_add(int ifindex, uint32_t parent, uint32_t handle,
                  uint64_t rate_bps, uint64_t ceil_bps);

/* Add a filter to direct packets to a class */
int lkl_filter_add(int ifindex, uint32_t parent, uint32_t classid,
                   int proto, ...);
```

These follow the existing `lkl_qdisc_add()` pattern: netlink socket +
`RTM_NEWTCLASS` / `RTM_NEWTFILTER` messages via `rtnl_talk()`.

CLI remains mostly the same — `--wan-bandwidth`, `--wan-rtt` still drive the
BDP-derived TCP buffer sizing; only the pacing-specific knobs disappear:

| Remove | Keep |
|--------|------|
| `--disable-pacing` | `--wan-bandwidth` |
| | `--wan-rtt` |
| `--queue-factor` | `--max-tcp-connections` |
| | `--max-non-tcp-pct` (default 10, configurable non-TCP bandwidth cap) |
| | `--pacing-burst` (default 128KB, sets HTB burst = downstream device buffer) |
| | `--cc` (BBR default) |

New config:
```c
struct ipacc_cfg {
    ...
    struct {
        uint64_t wan_bandwidth_bps;
        int      wan_rtt_ms;
        int      max_non_tcp_pct;  /* non-TCP rate share %, default 10 */
        int      pacing_burst;     /* HTB burst = downstream buffer bytes, default 131072 (128KB) */
    } qdisc;
};
```

## File Changes

| Action | File | Notes |
|--------|------|-------|
| Delete | `tools/lkl/ipacc-ng/pacing.c` | Entire pacing module |
| Delete | `tools/lkl/ipacc-ng/pacing.h` | |
| Modify | `tools/lkl/ipacc-ng/config.h` | Replace `pacing_cfg` with `qdisc_cfg` |
| Modify | `tools/lkl/ipacc-ng/config.c` | Adapt CLI parsing |
| Modify | `tools/lkl/ipacc-ng/main.c` | Remove pacing_init/destroy; add qdisc setup after LKL boot |
| Modify | `tools/lkl/ipacc-ng/main.h` | Remove pacing references |
| Modify | `tools/lkl/ipacc-ng/netio.c` | Remove pacing from adapter_tx; inject non-TCP into LKL |
| Modify | `tools/lkl/ipacc-ng/stats.c` | Remove pacing stats |
| Modify | `tools/lkl/ipacc-ng/stats.h` | Remove pacing stats fields |
| Modify | `arch/lkl/configs/defconfig` | Enable NET_SCHED/HTB/FQ/CLS_FLOWER |
| Modify | `tools/lkl/lib/net.c` | Add `lkl_class_add()`, `lkl_filter_add()` |
| Modify | `tools/lkl/include/lkl_host.h` | Export new lib API |
| Modify | `tools/lkl/tests/unit/Makefile` | Remove test_pacing, add test_qdisc |
| Delete | `tools/lkl/tests/unit/test_pacing.c` | Replace with qdisc tests |
| New | `tools/lkl/tests/unit/test_qdisc.c` | Test HTB+FQ setup via lib API |
| Modify | `tools/lkl/tests/perf_test.py` | Remove --no-pacing flag |
| Modify | `tools/lkl/docs/` | Update design docs |
| **No change** | `tools/lkl/ipacc-ng/lkl_proxy.c` | Proxy layer preserved as-is |
| **No change** | `tools/lkl/ipacc-ng/tcp_hook.c` | TCP hook preserved as-is |
| **No change** | `tools/lkl/ipacc-ng/session.c` | Session management preserved as-is |
| **No change** | `arch/lkl/kernel/tcp_proxy_hook.c` | Kernel-side hook preserved as-is |

## Extreme-Case Verification

Same cases as the old pacing module:

### 9.6 kbps, 500 ms RTT
- HTB root rate = 1200 B/s (~1 MTU every 1.25 s)
- FQ paces each TCP flow at its `sk_pacing_rate`
- `max_non_tcp_pct`% non-TCP = 120 B/s (at default 10% = ~1 small UDP/ICMP per several seconds)
- No SPSC ring buffer → no `tcp_capacity` sizing concerns

### 622 Mbps, 1500 ms RTT
- HTB root rate = 77.75 MB/s
- FQ handles per-flow pacing with BBR's pacing rate
- non-TCP class gets ≤ `max_non_tcp_pct`% × WAN_bw (7.75 MB/s at default 10%)
- Kernel qdisc queue is backed by kernel memory (auto-sized), no manual
  `queue_factor` tuning needed; `pacing_burst` sets HTB burst/cburst

### 622 Mbps, 1 ms RTT
- Small BDP, high rate
- HTB token bucket updates at packet granularity (~81k pps)
- FQ per-flow pacing nearly a no-op at this RTT (BBR pacing rate ≈ line rate)

## Migration / Rollback

- Configuration is backward-compatible: `--wan-bandwidth` and `--wan-rtt`
  remain the required parameters
- Old `--disable-pacing` flag is ignored with a warning
- `--queue-factor` is ignored with a warning
- Rollback: revert the defconfig and restore the pacing module files

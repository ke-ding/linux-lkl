# MAC Binding in Transparent Proxy Gateways

## Overview

In the ipacc-ng transparent proxy architecture, each gateway pair (gw1/gw2)
terminates TCP connections at Layer-4 and creates new TCP connections toward
the peer gateway or the final server.  MAC addresses recorded in a session
are extracted from the **incoming SYN** frame on the interface where the
connection is first accepted.

## Two Deployment Scenarios

### 1. Layer-2 Transparent Pass-through (Bridge)

```
client ----(L2)---- gw1 ----(L2)---- gw2 ----(L2)---- server
```

- ARP requests/responses are forwarded transparently by gw1/gw2.
- The client ARP table: `server_ip → server_mac`.
- When the client sends a SYN, the Ethernet header is:
  `src_mac = client_mac, dst_mac = server_mac`.
- gw1 receives this SYN on the LAN side and stores:
  `orig_smac = client_mac, orig_dmac = server_mac`.
- gw1 replies SYN-ACK to the client via `adapter_tx`, which swaps MACs:
  `src_mac = server_mac, dst_mac = client_mac`.
  The client believes it is talking directly to the server.
- gw1 initiates a new SYN toward the server (via proxy_connect).
  Because gw1 and the server are in the same L2 domain (or bridged),
  the destination MAC can still be `server_mac`.
- In this scenario, the MAC binding recorded in the session is **valid
  on both the LAN and WAN sides** (assuming the bridge shares the same
  MAC address across ports).

### 2. Router Interconnection

```
client ---- gw1 ---- router ---- gw2 ---- server
```

- gw1 LAN receives the client SYN:
  `src_mac = client_mac, dst_mac = gw1_lan_mac` (or broadcast).
  Session stores: `orig_smac = client_mac, orig_dmac = gw1_lan_mac`.
- gw1 WAN sends a new SYN toward the server.  The next hop is the router,
  so LKL ARP resolves the **router's MAC**, not the server's MAC.
  Ethernet header: `src_mac = gw1_wan_mac, dst_mac = router_gw1_mac`.
- The router rewrites the Ethernet header:
  `src_mac = router_gw2_mac, dst_mac = gw2_wan_mac`.
- gw2 WAN receives this SYN.  Session stores:
  `orig_smac = router_gw2_mac, orig_dmac = gw2_wan_mac`.
- gw2 LAN sends a new SYN to the server.  LKL ARP resolves `server_mac`.
  Ethernet header should be: `src_mac = gw2_lan_mac, dst_mac = server_mac`.

**Key Point**: In the router scenario, the MAC binding stored in gw2's
session (`router_gw2_mac / gw2_wan_mac`) is **only valid on the WAN side**.
When gw2 sends packets to the server through the LAN side, `adapter_tx`
must **not** blindly overwrite the Ethernet header with the session MACs.
Instead, LKL's own ARP-generated MACs (`gw2_lan_mac → server_mac`) should
be preserved, or the session must store LAN-side MACs separately.

## How MACs Are Stored and Used

### Storage Path

1. `adapter_rx` receives a TCP SYN.
2. `classify_packet` extracts `smac`/`dmac` from the Ethernet header.
3. `mac_pending_store` saves the tuple + MACs into `mac_pending_table`.
4. `proxy_accept` calls `mac_pending_lookup_by_src` to retrieve the MACs.
5. MACs are copied into `ipacc_session.orig_smac` and `orig_dmac`.

### TX Path (adapter_tx)

In `session_lookup_and_fill_mac`, the `fill` label performs a swap:

```c
memcpy(smac, sess->orig_dmac, 6);  /* TX source MAC */
memcpy(dmac, sess->orig_smac, 6);  /* TX destination MAC */
```

This swap is correct for replying to the original SYN sender:
- Incoming SYN: `client_mac → gw_lan_mac`
- Outgoing reply: `gw_lan_mac → client_mac`

But for forwarding data to the **other side** of the proxy (e.g., gw2 →
server), the session MACs may not match the actual L2 next hop.

## Current Test Environment (veth + socketpair)

- WAN side uses `virtio_net_fd` over UNIX socketpairs.
- Ethernet frames are forwarded as raw bytes through the socketpair.
- veth interfaces do **not** enforce strict destination MAC filtering,
  which masks potential MAC mismatch issues that would occur on physical
  NICs.
- When debugging on physical hardware, pay close attention to whether
  `adapter_tx` overwrites LKL-generated MACs with session MACs that
  belong to a different L2 segment.

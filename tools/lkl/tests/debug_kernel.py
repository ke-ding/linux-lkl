#!/usr/bin/env python3
"""Minimal test to capture kernel logs from gateways."""
import subprocess, socket, sys, time, os

# Cleanup
subprocess.run(["pkill", "-9", "ipacc-ng"], capture_output=True)
subprocess.run(["pkill", "-9", "-f", "delay_relay"], capture_output=True)
time.sleep(0.5)
for ns in ["perf_client_ns", "perf_server_ns"]:
    subprocess.run(["ip", "netns", "del", ns], capture_output=True)
for dev in ["perf-v0", "perf-v1", "perf-v0-peer", "perf-v1-peer"]:
    subprocess.run(["ip", "link", "del", dev], capture_output=True)
time.sleep(0.5)

# Setup
subprocess.run(["ip", "netns", "add", "perf_client_ns"], check=True)
subprocess.run(["ip", "netns", "add", "perf_server_ns"], check=True)
subprocess.run(["ip", "netns", "exec", "perf_client_ns", "ip", "link", "set", "lo", "up"], check=True)
subprocess.run(["ip", "netns", "exec", "perf_server_ns", "ip", "link", "set", "lo", "up"], check=True)
subprocess.run(["ip", "link", "add", "perf-v0", "type", "veth", "peer", "name", "perf-v0-peer"], check=True)
subprocess.run(["ip", "link", "add", "perf-v1", "type", "veth", "peer", "name", "perf-v1-peer"], check=True)
subprocess.run(["ip", "link", "set", "perf-v0", "up"], check=True)
subprocess.run(["ip", "link", "set", "perf-v1", "up"], check=True)
subprocess.run(["ethtool", "-K", "perf-v0-peer", "tx", "off"], capture_output=True)
subprocess.run(["ethtool", "-K", "perf-v1-peer", "tx", "off"], capture_output=True)
subprocess.run(["ip", "link", "set", "perf-v0-peer", "netns", "perf_client_ns"], check=True)
subprocess.run(["ip", "link", "set", "perf-v1-peer", "netns", "perf_server_ns"], check=True)
subprocess.run(["ip", "netns", "exec", "perf_client_ns", "ip", "addr", "add", "10.210.0.1/24", "dev", "perf-v0-peer"], check=True)
subprocess.run(["ip", "netns", "exec", "perf_client_ns", "ip", "link", "set", "perf-v0-peer", "up"], check=True)
subprocess.run(["ip", "netns", "exec", "perf_server_ns", "ip", "addr", "add", "10.210.0.2/24", "dev", "perf-v1-peer"], check=True)
subprocess.run(["ip", "netns", "exec", "perf_server_ns", "ip", "link", "set", "perf-v1-peer", "up"], check=True)
print("Topology ready")

# Create relay
sv_a = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
sv_b = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
BUF_SZ = 8 * 1024 * 1024
for s in sv_a + sv_b:
    s.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, BUF_SZ)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, BUF_SZ)
gw1_sock, relay_a = sv_a
relay_b, gw2_sock = sv_b

relay = subprocess.Popen(
    [sys.executable, "tools/lkl/tests/fixtures/delay_relay.py",
     str(relay_a.fileno()), str(relay_b.fileno()), "50"],
    pass_fds=(relay_a.fileno(), relay_b.fileno()),
    stderr=subprocess.PIPE
)
relay_a.close(); relay_b.close()
time.sleep(0.3)

IPACC = "tools/lkl/ipacc-ng/ipacc-ng"

# Start gateways capturing stdout (kernel messages go there)
gw1 = subprocess.Popen(
    [IPACC, "--test-mode", "--lan", "perf-v0", "--wan-fd", str(gw1_sock.fileno()),
     "--wan-bandwidth", "100", "--wan-rtt", "50",
     "--log-level", "debug", "--max-sessions", "2"],
    pass_fds=(gw1_sock.fileno(),),
    stdout=subprocess.PIPE, stderr=subprocess.STDOUT
)
gw1_sock.close()

gw2 = subprocess.Popen(
    [IPACC, "--test-mode", "--lan", "perf-v1", "--wan-fd", str(gw2_sock.fileno()),
     "--wan-bandwidth", "100", "--wan-rtt", "50",
     "--log-level", "debug", "--max-sessions", "2"],
    pass_fds=(gw2_sock.fileno(),),
    stdout=subprocess.PIPE, stderr=subprocess.STDOUT
)
gw2_sock.close()

time.sleep(3)

# Check if gateways are alive
gw1_alive = gw1.poll() is None
gw2_alive = gw2.poll() is None
print(f"gw1 alive: {gw1_alive}, gw2 alive: {gw2_alive}")

if not gw1_alive:
    print("GW1 died:", gw1.stdout.read(4096).decode(errors='replace'))

# Start iperf3 server and client
subprocess.run(["ip", "netns", "exec", "perf_server_ns", "iperf3", "-s", "-p", "5201", "--daemon"])
time.sleep(0.3)

print("Starting iperf3 client...")
try:
    result = subprocess.run(
        ["ip", "netns", "exec", "perf_client_ns", "iperf3", "-c", "10.210.0.2",
         "-p", "5201", "-t", "5", "-J"],
        capture_output=True, text=True, timeout=15
    )
    print("iperf3:", result.stdout[:300] if result.stdout else result.stderr[:300])
except subprocess.TimeoutExpired:
    print("iperf3 timed out")

# Kill and read output
gw1.terminate(); gw2.terminate(); relay.terminate()
time.sleep(1)

# Read gateway output (non-blocking)
import select
for name, proc in [("GW1", gw1), ("GW2", gw2)]:
    output = b""
    try:
        fd = proc.stdout.fileno()
        while True:
            r, _, _ = select.select([fd], [], [], 1)
            if not r:
                break
            chunk = os.read(fd, 65536)
            if not chunk:
                break
            output += chunk
    except:
        pass
    text = output.decode(errors='replace')
    # Show kernel messages
    kernel_lines = [l for l in text.splitlines() if any(
        kw in l for kw in ['lkl_tcp_hook', 'LKL_TCP_PROXY', 'ip_route_input_slow',
                           'tcp_v4_rcv', 'inet_lookup', 'TRANSPARENT',
                           'PACKET_HOST', 'OTHERHOST', 'martian',
                           'no_route', 'unreach', 'session', 'accept',
                           'TCP', 'SYN', 'proxy', 'fib_lookup'])]
    print(f"\n=== {name} KERNEL MESSAGES ({len(kernel_lines)} lines) ===")
    for line in kernel_lines[:50]:
        print(f"  {line[:200]}")

    # Show all debug lines (ipacc_log)
    debug_lines = [l for l in text.splitlines() if 'DEBUG' in l or 'INFO' in l]
    print(f"\n=== {name} ipacc-ng LOGS ({len(debug_lines)} lines) ===")
    for line in debug_lines[:30]:
        print(f"  {line[:200]}")

print("\nDONE")

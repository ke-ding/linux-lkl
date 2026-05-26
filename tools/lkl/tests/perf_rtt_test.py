#!/usr/bin/env python3
"""Compare proxy throughput at different RTTs to find bottlenecks."""
import sys, os, time, json, subprocess, socket
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
IPACC_BIN = SCRIPT_DIR.parent / "ipacc-ng" / "ipacc-ng"
DELAY_RELAY = SCRIPT_DIR / "fixtures" / "delay_relay.py"

# Cleanup
subprocess.run('killall -9 ipacc-ng 2>/dev/null; killall -9 python3 2>/dev/null', shell=True)
time.sleep(0.3)
for ns in ['dbg_client_ns', 'dbg_server_ns']:
    subprocess.run(['sudo', 'ip', 'netns', 'del', ns], capture_output=True)
for dev in ['dbg-v0', 'dbg-v1', 'dbg-v0-peer', 'dbg-v1-peer']:
    subprocess.run(['sudo', 'ip', 'link', 'del', dev], capture_output=True)
time.sleep(0.5)

# Setup network once
subprocess.run(['sudo', 'ip', 'netns', 'add', 'dbg_client_ns'], check=True, capture_output=True)
subprocess.run(['sudo', 'ip', 'netns', 'add', 'dbg_server_ns'], check=True, capture_output=True)
subprocess.run(['sudo', 'ip', 'netns', 'exec', 'dbg_client_ns', 'ip', 'link', 'set', 'lo', 'up'], check=True, capture_output=True)
subprocess.run(['sudo', 'ip', 'netns', 'exec', 'dbg_server_ns', 'ip', 'link', 'set', 'lo', 'up'], check=True, capture_output=True)
subprocess.run(['sudo', 'ip', 'link', 'add', 'dbg-v0', 'type', 'veth', 'peer', 'name', 'dbg-v0-peer'], check=True, capture_output=True)
subprocess.run(['sudo', 'ip', 'link', 'add', 'dbg-v1', 'type', 'veth', 'peer', 'name', 'dbg-v1-peer'], check=True, capture_output=True)
subprocess.run(['sudo', 'ip', 'link', 'set', 'dbg-v0', 'up'], check=True, capture_output=True)
subprocess.run(['sudo', 'ip', 'link', 'set', 'dbg-v1', 'up'], check=True, capture_output=True)
subprocess.run(['sudo', 'ethtool', '-K', 'dbg-v0-peer', 'tx', 'off'], capture_output=True)
subprocess.run(['sudo', 'ethtool', '-K', 'dbg-v1-peer', 'tx', 'off'], capture_output=True)
subprocess.run(['sudo', 'ip', 'link', 'set', 'dbg-v0-peer', 'netns', 'dbg_client_ns'], check=True, capture_output=True)
subprocess.run(['sudo', 'ip', 'link', 'set', 'dbg-v1-peer', 'netns', 'dbg_server_ns'], check=True, capture_output=True)
subprocess.run(['sudo', 'ip', 'netns', 'exec', 'dbg_client_ns', 'ip', 'addr', 'add', '10.220.0.1/24', 'dev', 'dbg-v0-peer'], check=True, capture_output=True)
subprocess.run(['sudo', 'ip', 'netns', 'exec', 'dbg_client_ns', 'ip', 'link', 'set', 'dbg-v0-peer', 'up'], check=True, capture_output=True)
subprocess.run(['sudo', 'ip', 'netns', 'exec', 'dbg_server_ns', 'ip', 'addr', 'add', '10.220.0.2/24', 'dev', 'dbg-v1-peer'], check=True, capture_output=True)
subprocess.run(['sudo', 'ip', 'netns', 'exec', 'dbg_server_ns', 'ip', 'link', 'set', 'dbg-v1-peer', 'up'], check=True, capture_output=True)

for rtt in [10, 800]:
    # Kill any leftover ipacc-ng
    subprocess.run('killall -9 ipacc-ng 2>/dev/null', shell=True)
    time.sleep(0.5)

    sv_a = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
    sv_b = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
    for s in (sv_a[0], sv_a[1], sv_b[0], sv_b[1]):
        s.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 16*1024*1024)
        s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 16*1024*1024)

    relay = subprocess.Popen(
        [sys.executable, str(DELAY_RELAY), str(sv_a[1].fileno()), str(sv_b[1].fileno()), str(rtt)],
        pass_fds=(sv_a[1].fileno(), sv_b[1].fileno()),
        stderr=subprocess.DEVNULL,
    )
    sv_a[1].close(); sv_b[1].close()
    time.sleep(0.3)

    gw1 = subprocess.Popen(
        [str(IPACC_BIN), '--test-mode', '--lan', 'dbg-v0', '--wan-fd', str(sv_a[0].fileno()),
         '--wan-bandwidth', '100', '--wan-rtt', str(rtt), '--max-sessions', '2'],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, pass_fds=(sv_a[0].fileno(),),
    )
    gw2 = subprocess.Popen(
        [str(IPACC_BIN), '--test-mode', '--lan', 'dbg-v1', '--wan-fd', str(sv_b[0].fileno()),
         '--wan-bandwidth', '100', '--wan-rtt', str(rtt), '--max-sessions', '2'],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, pass_fds=(sv_b[0].fileno(),),
    )
    time.sleep(1.5)

    subprocess.run(['sudo', 'ip', 'netns', 'exec', 'dbg_server_ns', 'iperf3', '-s', '-p', '5201',
        '--daemon', '--logfile', '/tmp/iperf3-debug.log'], capture_output=True)
    time.sleep(0.5)

    result = subprocess.run(
        ['sudo', 'ip', 'netns', 'exec', 'dbg_client_ns', 'iperf3', '-c', '10.220.0.2',
         '-p', '5201', '-t', '5', '-P', '1', '-J'],
        capture_output=True, text=True, timeout=30,
    )
    if result.returncode == 0 and result.stdout.strip():
        data = json.loads(result.stdout)
        end = data.get('end', {})
        sr = end.get('sum_received', {})
        ss = end.get('sum_sent', {})
        sender_bps = ss.get('bits_per_second', 0)
        receiver_bps = sr.get('bits_per_second', 0)
        bytes_recv = sr.get('bytes', 0)
        print(f"RTT={rtt}ms: sender={sender_bps/1e6:.1f} Mbps, "
              f"receiver={receiver_bps/1e6:.1f} Mbps, "
              f"bytes={bytes_recv}")
    else:
        print(f"RTT={rtt}ms: FAIL rc={result.returncode}")

    for gw in [gw1, gw2]:
        gw.terminate()
        try: gw.wait(timeout=5)
        except: gw.kill()
    relay.terminate()
    try: relay.wait(timeout=5)
    except: relay.kill()
    time.sleep(0.5)

# Cleanup
subprocess.run(['sudo', 'ip', 'netns', 'del', 'dbg_client_ns', 'dbg_server_ns'], capture_output=True)
subprocess.run(['sudo', 'ip', 'link', 'del', 'dbg-v0', 'dbg-v1'], capture_output=True)
print("Done")

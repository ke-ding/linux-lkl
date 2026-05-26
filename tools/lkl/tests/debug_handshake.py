#!/usr/bin/env python3
"""Debug script: test TCP handshake with 800ms RTT to find where packets are lost."""
import sys, os, time, json, socket, subprocess, signal
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
IPACC_BIN = SCRIPT_DIR.parent / "ipacc-ng" / "ipacc-ng"
DELAY_RELAY = SCRIPT_DIR / "fixtures" / "delay_relay"

# Cleanup
for s in ['TERM', 'KILL']:
    subprocess.run(['pkill', f'-{s}', 'ipacc-ng'], capture_output=True)
    subprocess.run(['pkill', f'-{s}', '-f', 'delay_relay'], capture_output=True)
time.sleep(0.5)
for ns in ['dbg_client_ns', 'dbg_server_ns']:
    subprocess.run(['ip', 'netns', 'del', ns], capture_output=True)
for dev in ['dbg-v0', 'dbg-v1', 'dbg-v0-peer', 'dbg-v1-peer']:
    subprocess.run(['ip', 'link', 'del', dev], capture_output=True)
time.sleep(0.3)

# Setup network
subprocess.run(['ip', 'netns', 'add', 'dbg_client_ns'], check=True, capture_output=True)
subprocess.run(['ip', 'netns', 'add', 'dbg_server_ns'], check=True, capture_output=True)
subprocess.run(['ip', 'netns', 'exec', 'dbg_client_ns', 'ip', 'link', 'set', 'lo', 'up'], check=True, capture_output=True)
subprocess.run(['ip', 'netns', 'exec', 'dbg_server_ns', 'ip', 'link', 'set', 'lo', 'up'], check=True, capture_output=True)
subprocess.run(['ip', 'link', 'add', 'dbg-v0', 'type', 'veth', 'peer', 'name', 'dbg-v0-peer'], check=True, capture_output=True)
subprocess.run(['ip', 'link', 'add', 'dbg-v1', 'type', 'veth', 'peer', 'name', 'dbg-v1-peer'], check=True, capture_output=True)
subprocess.run(['ip', 'link', 'set', 'dbg-v0', 'up'], check=True, capture_output=True)
subprocess.run(['ip', 'link', 'set', 'dbg-v1', 'up'], check=True, capture_output=True)
subprocess.run(['ethtool', '-K', 'dbg-v0-peer', 'tx', 'off'], capture_output=True)
subprocess.run(['ethtool', '-K', 'dbg-v1-peer', 'tx', 'off'], capture_output=True)
subprocess.run(['ip', 'link', 'set', 'dbg-v0-peer', 'netns', 'dbg_client_ns'], check=True, capture_output=True)
subprocess.run(['ip', 'link', 'set', 'dbg-v1-peer', 'netns', 'dbg_server_ns'], check=True, capture_output=True)
subprocess.run(['ip', 'netns', 'exec', 'dbg_client_ns', 'ip', 'addr', 'add', '10.220.0.1/24', 'dev', 'dbg-v0-peer'], check=True, capture_output=True)
subprocess.run(['ip', 'netns', 'exec', 'dbg_client_ns', 'ip', 'link', 'set', 'dbg-v0-peer', 'up'], check=True, capture_output=True)
subprocess.run(['ip', 'netns', 'exec', 'dbg_server_ns', 'ip', 'addr', 'add', '10.220.0.2/24', 'dev', 'dbg-v1-peer'], check=True, capture_output=True)
subprocess.run(['ip', 'netns', 'exec', 'dbg_server_ns', 'ip', 'link', 'set', 'dbg-v1-peer', 'up'], check=True, capture_output=True)
print("Network setup done")

# Create socketpairs for relay
sv_a = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
sv_b = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
for s in (sv_a[0], sv_a[1], sv_b[0], sv_b[1]):
    s.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 16*1024*1024)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 16*1024*1024)

RTT_MS = int(sys.argv[1]) if len(sys.argv) > 1 else 800

tmpdir = Path('/tmp/debug-test')
tmpdir.mkdir(parents=True, exist_ok=True)

relay_stderr_path = tmpdir / 'relay_stderr.log'
relay_stderr_f = open(str(relay_stderr_path), 'w')
relay = subprocess.Popen(
    [str(DELAY_RELAY), str(sv_a[1].fileno()), str(sv_b[1].fileno()), str(RTT_MS)],
    pass_fds=(sv_a[1].fileno(), sv_b[1].fileno()),
    stderr=relay_stderr_f,
)
sv_a[1].close(); sv_b[1].close()
time.sleep(0.3)
print(f"Relay PID={relay.pid} RTT={RTT_MS}ms")
gw1_log = tmpdir / 'gw1.log'
gw2_log = tmpdir / 'gw2.log'

gw1_kern = tmpdir / 'gw1_kern.log'
gw2_kern = tmpdir / 'gw2_kern.log'
gw1_kern_f = open(str(gw1_kern), 'w')
gw2_kern_f = open(str(gw2_kern), 'w')

gw1 = subprocess.Popen(
    [str(IPACC_BIN), '--test-mode', '--lan', 'dbg-v0', '--wan-fd', str(sv_a[0].fileno()),
     '--wan-bandwidth', '100', '--wan-rtt', str(RTT_MS), '--log-level', 'info',
     '--log-file', str(gw1_log), '--max-sessions', '2'],
    stdout=gw1_kern_f, stderr=gw1_kern_f, pass_fds=(sv_a[0].fileno(),),
)
gw2 = subprocess.Popen(
    [str(IPACC_BIN), '--test-mode', '--lan', 'dbg-v1', '--wan-fd', str(sv_b[0].fileno()),
     '--wan-bandwidth', '100', '--wan-rtt', str(RTT_MS), '--log-level', 'info',
     '--log-file', str(gw2_log), '--max-sessions', '2'],
    stdout=gw2_kern_f, stderr=gw2_kern_f, pass_fds=(sv_b[0].fileno(),),
)

# Wait for gateways to be ready
deadline = time.monotonic() + 30
ready = False
while time.monotonic() < deadline:
    if gw1.poll() is not None:
        print(f"gw1 EXITED: {gw1_log.read_text()[-1000:] if gw1_log.exists() else 'no log'}")
        break
    if gw2.poll() is not None:
        print(f"gw2 EXITED: {gw2_log.read_text()[-1000:] if gw2_log.exists() else 'no log'}")
        break
    if gw1_log.exists() and gw2_log.exists():
        g1 = gw1_log.read_text()
        g2 = gw2_log.read_text()
        if 'initialized successfully' in g1 and 'initialized successfully' in g2:
            print("Gateways ready")
            ready = True
            break
    time.sleep(0.2)

if not ready:
    print("Gateways failed to start")
    if gw1_log.exists():
        print(f"--- gw1 log ---\n{gw1_log.read_text()[-2000:]}")
    if gw2_log.exists():
        print(f"--- gw2 log ---\n{gw2_log.read_text()[-2000:]}")
    sys.exit(1)

time.sleep(0.5)

# Try a single TCP connection via netcat
print('\n=== Starting TCP server ===')
# Kill any existing iperf3 server
subprocess.run(['pkill', '-f', 'iperf3.*5201'], capture_output=True)
time.sleep(0.2)

# Start iperf3 server in server namespace
subprocess.run(['ip', 'netns', 'exec', 'dbg_server_ns', 'iperf3', '-s', '-p', '5201',
    '--daemon', '--logfile', '/tmp/iperf3-debug.log'], capture_output=True)
time.sleep(0.5)

# Run a single-stream iperf3 test with short duration
print('\n=== iperf3 single stream, 5 seconds ===')
iperf = subprocess.Popen(
    ['ip', 'netns', 'exec', 'dbg_client_ns', 'iperf3', '-c', '10.220.0.2',
     '-p', '5201', '-t', '5', '-P', '1', '-J'],
    stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
)

# Send SIGUSR1 mid-test (at t=2.5s) to capture WAN-TCP state
time.sleep(2.5)
print('--- sending SIGUSR1 for mid-test TCP info ---')
gw1.send_signal(signal.SIGUSR1)
gw2.send_signal(signal.SIGUSR1)
time.sleep(0.5)  # Let the stats dump complete

result_stdout, result_stderr = iperf.communicate(timeout=30)
result = subprocess.CompletedProcess(
    ['iperf3'], iperf.returncode, result_stdout, result_stderr
)
print(f'Return code: {result.returncode}')
if result.returncode == 0:
    try:
        data = json.loads(result.stdout)
        end = data.get('end', {})
        sum_recv = end.get('sum_received', {})
        sum_sent = end.get('sum_sent', {})
        sender_bps = sum_sent.get('bits_per_second', 0)
        receiver_bps = sum_recv.get('bits_per_second', 0)
        bytes_recv = sum_recv.get('bytes', 0)
        print(f'Sender throughput:   {sender_bps/1e6:.2f} Mbps')
        print(f'Receiver throughput: {receiver_bps/1e6:.2f} Mbps')
        print(f'Bytes received:      {bytes_recv} ({bytes_recv/1e6:.2f} MB)')
        intervals = data.get('intervals', [])
        for intv in intervals:
            for ss in intv.get('streams', []):
                print(f"  {intv.get('start',0):.1f}-{intv.get('end',0):.1f}s: "
                      f"{ss.get('bits_per_second',0)/1e6:.2f} Mbps "
                      f"retrans={ss.get('retransmits',0)}")
    except Exception as e:
        print(f'JSON error: {e}')
        print(f'stdout: {result.stdout[:1000]}')
else:
    print(f'STDERR: {result.stderr[:500]}')
    print(f'STDOUT: {result.stdout[:500]}')

# Close our file handles so all data is flushed before reading
gw1_kern_f.close()
gw2_kern_f.close()

print('\n=== gw1 kernel log ===')
for l in gw1_kern.read_text().splitlines()[-120:]:
    print(l)

print('\n=== gw1 app log (last 60 lines) ===')
for l in gw1_log.read_text().splitlines()[-60:]:
    print(l)

print('\n=== gw2 kernel log ===')
for l in gw2_kern.read_text().splitlines()[-60:]:
    print(l)

print('\n=== gw2 app log (last 60 lines) ===')
if gw2_log.exists():
    for l in gw2_log.read_text().splitlines()[-60:]:
        print(l)

print('\n=== gw2: session_debug messages ===')
if gw2_log.exists():
    count = 0
    for l in gw2_log.read_text().splitlines():
        if 'session_debug' in l:
            print(l)
            count += 1
    if count == 0:
        print("(none found)")
    print(f"Total session_debug lines: {count}")

print('\n=== gw2: first 10 stale_drops ===')
if gw2_log.exists():
    count = 0
    for l in gw2_log.read_text().splitlines():
        if 'stale_drop' in l:
            print(l)
            count += 1
            if count >= 10:
                break

# Cleanup
for gw in [gw1, gw2]:
    try:
        gw.terminate()
        gw.wait(timeout=5)
    except:
        gw.kill()
try:
    relay.terminate()
    relay.wait(timeout=5)
except:
    relay.kill()
relay_stderr_f.close()

print('\n=== relay stderr ===')
if relay_stderr_path.exists():
    for l in relay_stderr_path.read_text().splitlines()[-30:]:
        print(l)

#!/usr/bin/env python3
"""Test parallel streams with debug logging."""
import sys, os, time, json, socket, subprocess
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
IPACC_BIN = SCRIPT_DIR.parent / "ipacc-ng" / "ipacc-ng"
DELAY_RELAY = SCRIPT_DIR / "fixtures" / "delay_relay.py"

# Cleanup
for s in ['TERM', 'KILL']:
    subprocess.run(['pkill', f'-{s}', 'ipacc-ng'], capture_output=True)
    subprocess.run(['pkill', f'-{s}', '-f', 'delay_relay'], capture_output=True)
time.sleep(0.5)
for ns in ['par_client_ns', 'par_server_ns']:
    subprocess.run(['ip', 'netns', 'del', ns], capture_output=True)
for dev in ['par-v0', 'par-v1', 'par-v0-peer', 'par-v1-peer']:
    subprocess.run(['ip', 'link', 'del', dev], capture_output=True)
time.sleep(0.3)

# Setup network
subprocess.run(['ip', 'netns', 'add', 'par_client_ns'], check=True, capture_output=True)
subprocess.run(['ip', 'netns', 'add', 'par_server_ns'], check=True, capture_output=True)
subprocess.run(['ip', 'netns', 'exec', 'par_client_ns', 'ip', 'link', 'set', 'lo', 'up'], check=True, capture_output=True)
subprocess.run(['ip', 'netns', 'exec', 'par_server_ns', 'ip', 'link', 'set', 'lo', 'up'], check=True, capture_output=True)
subprocess.run(['ip', 'link', 'add', 'par-v0', 'type', 'veth', 'peer', 'name', 'par-v0-peer'], check=True, capture_output=True)
subprocess.run(['ip', 'link', 'add', 'par-v1', 'type', 'veth', 'peer', 'name', 'par-v1-peer'], check=True, capture_output=True)
subprocess.run(['ip', 'link', 'set', 'par-v0', 'up'], check=True, capture_output=True)
subprocess.run(['ip', 'link', 'set', 'par-v1', 'up'], check=True, capture_output=True)
subprocess.run(['ethtool', '-K', 'par-v0-peer', 'tx', 'off'], capture_output=True)
subprocess.run(['ethtool', '-K', 'par-v1-peer', 'tx', 'off'], capture_output=True)
subprocess.run(['ip', 'link', 'set', 'par-v0-peer', 'netns', 'par_client_ns'], check=True, capture_output=True)
subprocess.run(['ip', 'link', 'set', 'par-v1-peer', 'netns', 'par_server_ns'], check=True, capture_output=True)
subprocess.run(['ip', 'netns', 'exec', 'par_client_ns', 'ip', 'addr', 'add', '10.220.0.1/24', 'dev', 'par-v0-peer'], check=True, capture_output=True)
subprocess.run(['ip', 'netns', 'exec', 'par_client_ns', 'ip', 'link', 'set', 'par-v0-peer', 'up'], check=True, capture_output=True)
subprocess.run(['ip', 'netns', 'exec', 'par_server_ns', 'ip', 'addr', 'add', '10.220.0.2/24', 'dev', 'par-v1-peer'], check=True, capture_output=True)
subprocess.run(['ip', 'netns', 'exec', 'par_server_ns', 'ip', 'link', 'set', 'par-v1-peer', 'up'], check=True, capture_output=True)
print("Network setup done")

# Relay
sv_a = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
sv_b = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)
for s in (sv_a[0], sv_a[1], sv_b[0], sv_b[1]):
    s.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 8*1024*1024)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 8*1024*1024)

relay = subprocess.Popen(
    [sys.executable, str(DELAY_RELAY), str(sv_a[1].fileno()), str(sv_b[1].fileno()), '1'],
    pass_fds=(sv_a[1].fileno(), sv_b[1].fileno()),
    stderr=subprocess.PIPE, text=True,
)
sv_a[1].close(); sv_b[1].close()
time.sleep(0.3)
print(f"Relay PID={relay.pid}")

tmpdir = Path('/tmp/par-test')
tmpdir.mkdir(parents=True, exist_ok=True)
gw1_log = tmpdir / 'gw1.log'
gw2_log = tmpdir / 'gw2.log'

gw1 = subprocess.Popen(
    [str(IPACC_BIN), '--test-mode', '--lan', 'par-v0', '--wan-fd', str(sv_a[0].fileno()),
     '--wan-bandwidth', '10000', '--wan-rtt', '1', '--log-level', 'debug',
     '--log-file', str(gw1_log), '--max-sessions', '256'],
    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, pass_fds=(sv_a[0].fileno(),),
)
gw2 = subprocess.Popen(
    [str(IPACC_BIN), '--test-mode', '--lan', 'par-v1', '--wan-fd', str(sv_b[0].fileno()),
     '--wan-bandwidth', '10000', '--wan-rtt', '1', '--log-level', 'debug',
     '--log-file', str(gw2_log), '--max-sessions', '256'],
    stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL, pass_fds=(sv_b[0].fileno(),),
)

# Wait for ready
deadline = time.monotonic() + 30
ready = False
while time.monotonic() < deadline:
    if gw1.poll() is not None:
        print(f"gw1 exited: {gw1_log.read_text()[-1000:]}")
        break
    if gw2.poll() is not None:
        print(f"gw2 exited: {gw2_log.read_text()[-1000:]}")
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
    sys.exit(1)

time.sleep(0.5)

# iperf3 server
subprocess.run(['ip', 'netns', 'exec', 'par_server_ns', 'iperf3', '-s', '-p', '5201',
    '--daemon', '--logfile', '/tmp/iperf3-par.log'], capture_output=True)
time.sleep(0.5)

# Run parallel test P=4
print('\n=== iperf3 -P 4 ===')
result = subprocess.run(
    ['ip', 'netns', 'exec', 'par_client_ns', 'iperf3', '-c', '10.220.0.2',
     '-p', '5201', '-t', '10', '-P', '4', '-J'],
    capture_output=True, text=True, timeout=30,
)
print(f'Return code: {result.returncode}')
if result.returncode == 0:
    try:
        data = json.loads(result.stdout)
        total = sum(s.get('bits_per_second', 0) for i in data.get('intervals', []) for s in i.get('streams', []))
        print(f'Total throughput: {total/1e6:.1f} Mbps')
    except Exception as e:
        print(f'JSON error: {e}\nFirst 500 chars: {result.stdout[:500]}')
else:
    print(f'STDERR: {result.stderr[:500]}')

print('\n=== gw1 log (last 60 lines) ===')
for l in gw1_log.read_text().splitlines()[-60:]:
    print(l)

print('\n=== gw2 log (last 30 lines) ===')
for l in gw2_log.read_text().splitlines()[-30:]:
    print(l)

# Cleanup
gw1.terminate(); gw2.terminate()
try: gw1.wait(timeout=5)
except: gw1.kill()
try: gw2.wait(timeout=5)
except: gw2.kill()
relay.terminate()
try: relay.wait(timeout=3)
except: relay.kill()
sv_a[0].close(); sv_b[0].close()
subprocess.run(['ip', 'netns', 'del', 'par_client_ns'], capture_output=True)
subprocess.run(['ip', 'netns', 'del', 'par_server_ns'], capture_output=True)
subprocess.run(['ip', 'link', 'del', 'par-v0'], capture_output=True)
subprocess.run(['ip', 'link', 'del', 'par-v1'], capture_output=True)
print('Done')

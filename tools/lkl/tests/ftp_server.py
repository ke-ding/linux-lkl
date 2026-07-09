#!/usr/bin/env python3
"""Minimal FTP server for gateway testing — runs inside a network namespace."""
import socket, sys, os, time

FILE_PATH = sys.argv[1]
PORT = int(sys.argv[2])
TIMEOUT = int(sys.argv[3])
FILE_SIZE = os.path.getsize(FILE_PATH)

ctrl = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
ctrl.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
ctrl.bind(("0.0.0.0", PORT))
ctrl.listen(1)
ctrl.settimeout(TIMEOUT)
print("FTP_READY", flush=True)

try:
    conn, addr = ctrl.accept()
    conn.settimeout(TIMEOUT)
    conn.sendall(b"220 FTP ready\r\n")

    data_sock = None
    bytes_sent = 0
    start_time = None
    end_time = None

    while True:
        data = conn.recv(4096)
        if not data:
            break
        for line in data.decode(errors="replace").split("\r\n"):
            line = line.strip()
            if not line:
                continue
            cmd = line[:4].upper()
            if cmd == "USER":
                conn.sendall(b"331 OK\r\n")
            elif cmd == "PASS":
                conn.sendall(b"230 OK\r\n")
            elif cmd == "PWD " or cmd == "XPWD":
                conn.sendall(b"257 /\r\n")
            elif cmd == "CWD ":
                conn.sendall(b"250 OK\r\n")
            elif cmd == "TYPE":
                conn.sendall(b"200 OK\r\n")
            elif cmd == "SYST":
                conn.sendall(b"215 UNIX Type: L8\r\n")
            elif cmd == "SIZE":
                conn.sendall(("213 %d\r\n" % FILE_SIZE).encode())
            elif cmd == "PASV":
                data_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
                data_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                data_sock.bind(("0.0.0.0", 0))
                data_sock.listen(1)
                dp = data_sock.getsockname()[1]
                resp = "227 Entering Passive Mode (10,210,0,2,%d,%d)\r\n" % (dp // 256, dp % 256)
                conn.sendall(resp.encode())
            elif cmd == "EPSV":
                conn.sendall(b"500 EPSV not supported\r\n")
            elif cmd == "RETR":
                if data_sock is None:
                    conn.sendall(b"425 Use PASV first\r\n")
                    continue
                conn.sendall(b"150 Opening data connection\r\n")
                dc, _ = data_sock.accept()
                start_time = time.monotonic()
                with open(FILE_PATH, "rb") as f:
                    while True:
                        chunk = f.read(65536)
                        if not chunk:
                            break
                        dc.sendall(chunk)
                        bytes_sent += len(chunk)
                end_time = time.monotonic()
                dc.close()
                data_sock.close()
                data_sock = None
                conn.sendall(b"226 Transfer complete\r\n")
            elif cmd == "QUIT":
                conn.sendall(b"221 Bye\r\n")
                break
            else:
                # Any unknown command — send a generic success to keep curl happy
                conn.sendall(b"200 OK\r\n")
    elapsed = (end_time - start_time) if start_time and end_time else 0
    print("FTP_DONE bytes=%d elapsed=%.3f" % (bytes_sent, elapsed), flush=True)
except Exception as e:
    print("FTP_ERROR %s" % e, flush=True)
finally:
    try: ctrl.close()
    except: pass

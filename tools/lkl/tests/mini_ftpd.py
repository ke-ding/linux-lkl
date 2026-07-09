#!/usr/bin/env python3
"""Minimal FTP server for directory mirror testing. Supports PASV, LIST, RETR."""
import socket, os, sys, threading, time

ROOT = sys.argv[1] if len(sys.argv) > 1 else "/tmp"
PORT = int(sys.argv[2]) if len(sys.argv) > 2 else 2121
BIND_IP = sys.argv[3] if len(sys.argv) > 3 else "0.0.0.0"


def send(conn, msg):
    conn.sendall((msg + "\r\n").encode())


def make_pasv_response(sock):
    host, port = sock.getsockname()
    p1, p2 = port // 256, port % 256
    parts = BIND_IP.replace(".", ",")
    return f"227 Entering Passive Mode ({parts},{p1},{p2})"


def list_dir(conn, path, data_sock):
    """Send directory listing, then close data connection."""
    send(conn, "150 Opening data connection")
    dc, _ = data_sock.accept()
    try:
        entries = os.listdir(path)
        entries.sort()
        for name in entries:
            full = os.path.join(path, name)
            try:
                st = os.lstat(full)
            except OSError:
                continue
            is_dir = "d" if os.path.isdir(full) else "-"
            size = st.st_size
            mtime = time.strftime("%b %d %H:%M", time.localtime(st.st_mtime))
            dc.sendall(f"{is_dir}rw-r--r-- 1 ftp ftp {size:>12} {mtime} {name}\r\n".encode())
    finally:
        dc.close()
        data_sock.close()
    send(conn, "226 Transfer complete")


def send_file(conn, filepath, data_sock):
    send(conn, "150 Opening data connection")
    dc, _ = data_sock.accept()
    try:
        with open(filepath, "rb") as f:
            while True:
                chunk = f.read(65536)
                if not chunk:
                    break
                dc.sendall(chunk)
    finally:
        dc.close()
        data_sock.close()
    send(conn, "226 Transfer complete")


def handle_client(conn, addr):
    conn.settimeout(300)  # 5 min idle timeout
    send(conn, "220 FTP server ready")
    data_sock = None
    cwd = ROOT
    binary_mode = False

    while True:
        try:
            data = conn.recv(4096)
        except Exception:
            break
        if not data:
            break

        for line in data.decode(errors="replace").split("\r\n"):
            line = line.strip()
            if not line:
                continue
            # Split into command and argument
            parts = line.split(None, 1)
            cmd = parts[0].upper()
            arg = parts[1] if len(parts) > 1 else ""

            if cmd == "USER":
                send(conn, "331 OK")
            elif cmd == "PASS":
                send(conn, "230 OK")
            elif cmd == "PWD" or cmd == "XPWD":
                rel = "/" if cwd == ROOT else "/" + os.path.relpath(cwd, ROOT)
                send(conn, f'257 "{rel}"')
            elif cmd == "CWD":
                if arg.startswith("/"):
                    new_path = os.path.normpath(os.path.join(ROOT, arg.lstrip("/")))
                else:
                    new_path = os.path.normpath(os.path.join(cwd, arg))
                if not new_path.startswith(ROOT):
                    new_path = ROOT
                if os.path.isdir(new_path):
                    cwd = new_path
                    send(conn, "250 OK")
                else:
                    send(conn, "550 Failed to change directory")
            elif cmd == "TYPE":
                binary_mode = (arg.upper() == "I" or arg.upper() == "A")
                send(conn, "200 OK")
            elif cmd == "SYST":
                send(conn, "215 UNIX Type: L8")
            elif cmd == "FEAT":
                send(conn, "211-Features:\r\n PASV\r\n211 End")
            elif cmd == "SIZE":
                fp = os.path.normpath(os.path.join(cwd, arg))
                if not fp.startswith(ROOT):
                    send(conn, "550 Not found")
                elif os.path.isfile(fp):
                    send(conn, f"213 {os.path.getsize(fp)}")
                else:
                    send(conn, "550 Not found")
            elif cmd == "PASV":
                if data_sock:
                    data_sock.close()
                data_sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
                data_sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                data_sock.bind((BIND_IP, 0))
                data_sock.listen(1)
                send(conn, make_pasv_response(data_sock))
            elif cmd == "RETR":
                if data_sock is None:
                    send(conn, "425 Use PASV first")
                    continue
                fp = os.path.normpath(os.path.join(cwd, arg))
                if not fp.startswith(ROOT) or not os.path.isfile(fp):
                    send(conn, "550 Not found")
                    data_sock.close()
                    data_sock = None
                    continue
                send_file(conn, fp, data_sock)
                data_sock = None
            elif cmd == "LIST" or cmd == "NLST":
                if data_sock is None:
                    ds = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
                    ds.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
                    ds.bind((BIND_IP, 0))
                    ds.listen(1)
                    data_sock = ds
                    send(conn, make_pasv_response(ds, conn_ip))
                list_dir(conn, cwd, data_sock)
                data_sock = None
            elif cmd == "QUIT":
                send(conn, "221 Bye")
                break
            elif cmd == "NOOP":
                send(conn, "200 OK")
            else:
                send(conn, "502 Not implemented")
    if data_sock:
        data_sock.close()
    conn.close()


def main():
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind((BIND_IP, PORT))
    srv.listen(10)
    print(f"FTP_READY port={PORT} root={ROOT}", flush=True)
    while True:
        conn, addr = srv.accept()
        t = threading.Thread(target=handle_client, args=(conn, addr), daemon=True)
        t.start()


if __name__ == "__main__":
    main()

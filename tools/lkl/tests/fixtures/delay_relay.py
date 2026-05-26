#!/usr/bin/env python3
"""
WAN delay relay — sits between two socketpairs to simulate WAN RTT.

Per design doc §6.3: since socketpair has near-zero RTT and tc netem
cannot be applied to socketpairs, a relay process holds packets in a
delay queue and forwards them after the configured RTT.

Usage:
  delay_relay.py <fd_a> <fd_b> <rtt_ms> [--jitter-ms J] [--loss-pct P]

The relay bridges two connected sockets (passed as fds). Packets
arriving on either fd are queued and released after <rtt_ms>/2
(one-way delay). Bidirectional delay is applied independently.
"""
import os
import sys
import select
import socket
import time
import random
import struct
import argparse


def set_nonblocking(fd):
    """Set fd to non-blocking mode."""
    import fcntl
    flags = fcntl.fcntl(fd, fcntl.F_GETFL)
    fcntl.fcntl(fd, fcntl.F_SETFL, flags | os.O_NONBLOCK)


def pack_msg(data, timestamp):
    """Pack a message with its arrival timestamp (network byte order)."""
    header = struct.pack("!Q", timestamp)
    return header + data


def unpack_msg(buf):
    """Unpack message, returning (data, timestamp) tuple."""
    if len(buf) < 8:
        return None, 0
    timestamp = struct.unpack("!Q", buf[:8])[0]
    return buf[8:], timestamp


class DelayQueue:
    """Ordered queue of (deadline, data) tuples sorted by deadline."""

    def __init__(self):
        self._queue = []

    def push(self, data, now, delay_ms):
        """Enqueue data to be released at now + delay_ms."""
        deadline = now + (delay_ms / 1000.0)
        self._queue.append((deadline, data))
        self._queue.sort(key=lambda x: x[0])

    def pop_ready(self, now):
        """Return list of data items whose deadline has passed."""
        ready = []
        while self._queue and self._queue[0][0] <= now:
            ready.append(self._queue.pop(0)[1])
        return ready

    def __len__(self):
        return len(self._queue)


def delay_relay_main():
    parser = argparse.ArgumentParser(description="WAN delay relay for ipacc-ng E2E tests")
    parser.add_argument("fd_a", type=int, help="File descriptor for endpoint A")
    parser.add_argument("fd_b", type=int, help="File descriptor for endpoint B")
    parser.add_argument("rtt_ms", type=int, help="Round-trip time in ms")
    parser.add_argument("--jitter-ms", type=int, default=0, help="Jitter in ms (+/-)")
    parser.add_argument("--loss-pct", type=float, default=0.0, help="Packet loss percentage (0-100)")
    parser.add_argument("--buffer-size", type=int, default=65536, help="Max receive buffer")
    parser.add_argument("--max-queue", type=int, default=10000, help="Max queued packets")
    args = parser.parse_args()

    one_way_delay = args.rtt_ms / 2.0

    # Set fds to non-blocking
    set_nonblocking(args.fd_a)
    set_nonblocking(args.fd_b)

    epoll = select.epoll()
    epoll.register(args.fd_a, select.EPOLLIN)
    epoll.register(args.fd_b, select.EPOLLIN)

    q_a_to_b = DelayQueue()
    q_b_to_a = DelayQueue()

    total_forwarded = 0
    total_dropped = 0

    print(f"[delay_relay] RTT={args.rtt_ms}ms one_way={one_way_delay}ms "
          f"jitter={args.jitter_ms}ms loss={args.loss_pct}% "
          f"fds=({args.fd_a},{args.fd_b})", file=sys.stderr)

    running = True
    while running:
        timeout = 0.1  # 100ms poll interval
        try:
            events = epoll.poll(timeout)
        except (KeyboardInterrupt, IOError):
            break

        for fd, event in events:
            if event & (select.EPOLLHUP | select.EPOLLERR):
                running = False
                break
            if event & select.EPOLLIN:
                try:
                    data = os.read(fd, args.buffer_size)
                except BlockingIOError:
                    continue
                except (OSError, IOError):
                    running = False
                    break
                if not data:
                    running = False
                    break

                now = time.monotonic()

                # Apply packet loss
                if args.loss_pct > 0 and random.random() < args.loss_pct / 100.0:
                    total_dropped += 1
                    continue

                # Apply jitter
                jitter = 0.0
                if args.jitter_ms > 0:
                    jitter = random.uniform(-args.jitter_ms, args.jitter_ms) / 1000.0
                actual_delay = max(0, one_way_delay / 1000.0 + jitter)

                if fd == args.fd_a:
                    if len(q_a_to_b) < args.max_queue:
                        q_a_to_b.push(data, now, actual_delay * 1000)
                    else:
                        total_dropped += 1
                else:
                    if len(q_b_to_a) < args.max_queue:
                        q_b_to_a.push(data, now, actual_delay * 1000)
                    else:
                        total_dropped += 1

        # Release ready data
        now = time.monotonic()
        for to_send in q_a_to_b.pop_ready(now):
            try:
                os.write(args.fd_b, to_send)
                total_forwarded += 1
            except BlockingIOError:
                # Socket buffer full — re-queue for retry next iteration
                q_a_to_b.push(to_send, now, 0)
            except (OSError, IOError):
                running = False
                break
        for to_send in q_b_to_a.pop_ready(now):
            try:
                os.write(args.fd_a, to_send)
                total_forwarded += 1
            except BlockingIOError:
                q_b_to_a.push(to_send, now, 0)
            except (OSError, IOError):
                running = False
                break

    epoll.close()
    print(f"[delay_relay] forwarded={total_forwarded} dropped={total_dropped}",
          file=sys.stderr)


if __name__ == "__main__":
    delay_relay_main()

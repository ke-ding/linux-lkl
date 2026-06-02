/*
 * udp_sender.c - CBR UDP traffic generator for pacing validation.
 *
 * Sends 1514-byte UDP datagrams back-to-back (no gap) to keep the
 * pacing queue saturated.  Optional --rate-mbps caps via busy-wait.
 *
 * Build:  gcc -O2 -o udp_sender udp_sender.c -lm
 * Usage:  ./udp_sender --dst-ip 10.211.0.2 --dst-port 9999 \
 *                --rate-mbps 400 --duration 5
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define PKT_SIZE 1514

static void usage(const char *prog)
{
	fprintf(stderr,
		"Usage: %s --dst-ip <ip> --dst-port <port> "
		"--rate-mbps <mbps> --duration <sec>\n",
		prog);
	exit(1);
}

int main(int argc, char **argv)
{
	const char *dst_ip = NULL;
	int dst_port = 0;
	double rate_mbps = 0.0;
	double duration_s = 0.0;
	int i;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--dst-ip") && i + 1 < argc)
			dst_ip = argv[++i];
		else if (!strcmp(argv[i], "--dst-port") && i + 1 < argc)
			dst_port = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--rate-mbps") && i + 1 < argc)
			rate_mbps = atof(argv[++i]);
		else if (!strcmp(argv[i], "--duration") && i + 1 < argc)
			duration_s = atof(argv[++i]);
		else
			usage(argv[0]);
	}

	if (!dst_ip || dst_port <= 0 || rate_mbps <= 0.0 || duration_s <= 0.0)
		usage(argv[0]);

	int fd = socket(AF_INET, SOCK_DGRAM, 0);

	if (fd < 0) {
		perror("socket");
		return 1;
	}

	struct sockaddr_in addr = {
		.sin_family = AF_INET,
		.sin_port   = htons((uint16_t)dst_port),
	};

	if (inet_pton(AF_INET, dst_ip, &addr.sin_addr) != 1) {
		fprintf(stderr, "Invalid IP: %s\n", dst_ip);
		return 1;
	}

	/*
	 * CBR: send PKT_SIZE-byte packets with a busy-wait pacing loop.
	 * Target inter-pkt gap: pkt_bits / rate_bps
	 */
	double pkt_bits = (double)PKT_SIZE * 8.0;
	double rate_bps = rate_mbps * 1e6;
	double gap_ns = pkt_bits / rate_bps * 1e9;

	uint8_t buf[PKT_SIZE];
	memset(buf, 0xAA, sizeof(buf));

	uint64_t pkts_sent = 0;
	uint64_t bytes_sent = 0;
	struct timespec t_start, t_now, t_deadline, t_next;

	clock_gettime(CLOCK_MONOTONIC, &t_start);
	t_deadline = t_start;
	t_deadline.tv_sec += (time_t)duration_s;
	t_next = t_start;

	fprintf(stderr, "udp_sender: dst=%s:%d rate=%.0fMbps pkt=%dB "
		"gap=%.0fns duration=%.0fs\n",
		dst_ip, dst_port, rate_mbps, PKT_SIZE, gap_ns, duration_s);

	while (1) {
		clock_gettime(CLOCK_MONOTONIC, &t_now);

		/* Check deadline */
		if (t_now.tv_sec > t_deadline.tv_sec ||
		    (t_now.tv_sec == t_deadline.tv_sec &&
		     t_now.tv_nsec >= t_deadline.tv_nsec))
			break;

		/* Send */
		ssize_t n = sendto(fd, buf, sizeof(buf), 0,
				   (const struct sockaddr *)&addr,
				   sizeof(addr));
		if (n < 0) {
			if (errno == ENOBUFS || errno == EAGAIN)
				continue;
			perror("sendto");
			break;
		}

		pkts_sent++;
		bytes_sent += (uint64_t)sizeof(buf);

		/* Busy-wait until next send slot */
		t_next.tv_nsec += (long)gap_ns;
		while (t_next.tv_nsec >= 1000000000L) {
			t_next.tv_nsec -= 1000000000L;
			t_next.tv_sec++;
		}

		while (1) {
			clock_gettime(CLOCK_MONOTONIC, &t_now);
			if (t_now.tv_sec > t_next.tv_sec ||
			    (t_now.tv_sec == t_next.tv_sec &&
			     t_now.tv_nsec >= t_next.tv_nsec))
				break;
		}
	}

	close(fd);

	clock_gettime(CLOCK_MONOTONIC, &t_now);
	double elapsed = (double)(t_now.tv_sec - t_start.tv_sec) +
			 (double)(t_now.tv_nsec - t_start.tv_nsec) / 1e9;
	double actual_mbps = (double)bytes_sent * 8.0 / elapsed / 1e6;

	fprintf(stderr,
		"udp_sender: done pkts=%llu bytes=%llu elapsed=%.2fs "
		"actual=%.2fMbps\n",
		(unsigned long long)pkts_sent,
		(unsigned long long)bytes_sent,
		elapsed, actual_mbps);

	return 0;
}

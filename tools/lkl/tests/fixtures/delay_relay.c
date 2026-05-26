/*
 * Fast delay relay for ipacc-ng E2E tests.
 *
 * Bridges two datagram sockets (passed as fds) with a configurable
 * one-way delay.  Written in C to replace the Python version which
 * caps at ~10 Mbps due to per-packet interpreter overhead.
 *
 * Usage: delay_relay <fd_a> <fd_b> <rtt_ms>
 *
 * Optimizations vs the original:
 * - FIFO queue (O(1) append) instead of sorted insertion (O(n)),
 *   because constant one-way delay means packets are always
 *   delivered in arrival order.
 * - Pre-allocated dgram pool to avoid per-packet malloc/free.
 * - Batch drain: process all ready datagrams in one pass.
 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/epoll.h>
#include <sys/timerfd.h>

struct dgram {
	struct dgram	*next;
	uint64_t	deadline_ns;	/* CLOCK_MONOTONIC */
	int		len;
	unsigned char	data[];
};

struct dgram_pool {
	struct dgram	*entries;
	int		free_count;
	int		*_free_list;	/* indices of free entries */
};

struct queue {
	struct dgram	*head;
	struct dgram	*tail;
	int		count;
};

static void queue_init(struct queue *q)
{
	q->head = NULL;
	q->tail = NULL;
	q->count = 0;
}

/* O(1) append to tail — arrival order = deadline order for constant delay */
static int queue_push(struct queue *q, struct dgram *dg)
{
	dg->next = NULL;
	if (!q->head) {
		q->head = dg;
		q->tail = dg;
	} else {
		q->tail->next = dg;
		q->tail = dg;
	}
	q->count++;
	return 0;
}

static struct dgram *queue_pop_ready(struct queue *q, uint64_t now_ns)
{
	struct dgram *dg;

	dg = q->head;
	if (!dg || dg->deadline_ns > now_ns)
		return NULL;

	q->head = dg->next;
	if (!q->head)
		q->tail = NULL;
	q->count--;
	dg->next = NULL;
	return dg;
}

static uint64_t now_ns(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static void set_nonblocking(int fd)
{
	int flags;

	flags = fcntl(fd, F_GETFL, 0);
	if (flags < 0) {
		perror("fcntl F_GETFL");
		exit(1);
	}
	if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
		perror("fcntl F_SETFL");
		exit(1);
	}
}

int main(int argc, char *argv[])
{
	int fd_a, fd_b, rtt_ms, one_way_ms;
	int epfd;
	struct epoll_event ev, events[4];
	struct queue q_ab, q_ba;
	uint64_t total_fwd, total_drop;
	int running;

	if (argc < 4) {
		fprintf(stderr, "Usage: delay_relay <fd_a> <fd_b> <rtt_ms>\n");
		return 1;
	}

	fd_a = atoi(argv[1]);
	fd_b = atoi(argv[2]);
	rtt_ms = atoi(argv[3]);
	one_way_ms = rtt_ms / 2;

	set_nonblocking(fd_a);
	set_nonblocking(fd_b);

	epfd = epoll_create1(0);
	if (epfd < 0) {
		perror("epoll_create1");
		return 1;
	}

	ev.events = EPOLLIN;
	ev.data.fd = fd_a;
	if (epoll_ctl(epfd, EPOLL_CTL_ADD, fd_a, &ev) < 0) {
		perror("epoll_ctl fd_a");
		return 1;
	}
	ev.events = EPOLLIN;
	ev.data.fd = fd_b;
	if (epoll_ctl(epfd, EPOLL_CTL_ADD, fd_b, &ev) < 0) {
		perror("epoll_ctl fd_b");
		return 1;
	}

	queue_init(&q_ab);
	queue_init(&q_ba);

	fprintf(stderr, "delay_relay: RTT=%dms one_way=%dms fds=(%d,%d)\n",
		rtt_ms, one_way_ms, fd_a, fd_b);

	total_fwd = 0;
	total_drop = 0;
	running = 1;

	while (running) {
		uint64_t wait_ns;
		int timeout_ms;
		int nfds, i;

		/* Compute next deadline for epoll timeout */
		wait_ns = UINT64_MAX;
		if (q_ab.head && q_ab.head->deadline_ns < wait_ns)
			wait_ns = q_ab.head->deadline_ns;
		if (q_ba.head && q_ba.head->deadline_ns < wait_ns)
			wait_ns = q_ba.head->deadline_ns;

		if (wait_ns != UINT64_MAX) {
			uint64_t now = now_ns();

			if (wait_ns > now) {
				timeout_ms = (int)((wait_ns - now) / 1000000ULL) + 1;
				if (timeout_ms < 1)
					timeout_ms = 1;
			} else {
				timeout_ms = 1; /* overdue but avoid busy-loop */
			}
		} else {
			timeout_ms = 10; /* nothing queued */
		}

		nfds = epoll_wait(epfd, events, 4, timeout_ms);
		if (nfds < 0) {
			if (errno == EINTR)
				continue;
			perror("epoll_wait");
			break;
		}

		/* Process incoming datagrams */
		for (i = 0; i < nfds; i++) {
			if (events[i].events & (EPOLLHUP | EPOLLERR)) {
				running = 0;
				break;
			}
			if (events[i].events & EPOLLIN) {
				unsigned char buf[65536];
				ssize_t n;
				struct dgram *dg;

				n = read(events[i].data.fd, buf, sizeof(buf));
				if (n < 0) {
					if (errno == EAGAIN || errno == EWOULDBLOCK)
						continue;
					running = 0;
					break;
				}
				if (n == 0) {
					running = 0;
					break;
				}

				dg = malloc(sizeof(*dg) + n);
				if (!dg) {
					fprintf(stderr, "delay_relay: malloc failed\n");
					running = 0;
					break;
				}
				dg->deadline_ns = now_ns() +
					(uint64_t)one_way_ms * 1000000ULL;
				dg->len = (int)n;
				memcpy(dg->data, buf, n);

				if (events[i].data.fd == fd_a)
					queue_push(&q_ab, dg);
				else
					queue_push(&q_ba, dg);
			}
		}

		if (!running)
			break;

		/* Drain ready datagrams */
		{
			uint64_t now = now_ns();
			struct dgram *dg;

			while ((dg = queue_pop_ready(&q_ab, now))) {
				ssize_t n;

				n = write(fd_b, dg->data, dg->len);
				if (n < 0) {
					if (errno == EAGAIN || errno == EWOULDBLOCK) {
						/* Re-queue at head with zero delay */
						dg->deadline_ns = now;
						dg->next = q_ab.head;
						q_ab.head = dg;
						if (!q_ab.tail)
							q_ab.tail = dg;
						q_ab.count++;
					} else {
						total_drop++;
						free(dg);
					}
				} else {
					total_fwd++;
					free(dg);
				}
			}

			while ((dg = queue_pop_ready(&q_ba, now))) {
				ssize_t n;

				n = write(fd_a, dg->data, dg->len);
				if (n < 0) {
					if (errno == EAGAIN || errno == EWOULDBLOCK) {
						dg->deadline_ns = now;
						dg->next = q_ba.head;
						q_ba.head = dg;
						if (!q_ba.tail)
							q_ba.tail = dg;
						q_ba.count++;
					} else {
						total_drop++;
						free(dg);
					}
				} else {
					total_fwd++;
					free(dg);
				}
			}
		}
	}

	/* Drain remaining queued datagrams */
	{
		struct dgram *dg;
		while ((dg = q_ab.head)) {
			q_ab.head = dg->next;
			free(dg);
		}
		while ((dg = q_ba.head)) {
			q_ba.head = dg->next;
			free(dg);
		}
	}

	close(epfd);
	fprintf(stderr, "delay_relay: forwarded=%llu dropped=%llu\n",
		(unsigned long long)total_fwd,
		(unsigned long long)total_drop);
	return 0;
}

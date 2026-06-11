/* SPDX-License-Identifier: GPL-2.0+ */
/*
 * anti_re.c — anti-reverse-engineering runtime protection
 *
 * Implements:
 *   - SHA-256 (RFC 6234, compact implementation)
 *   - ptrace self-trace anti-debugging
 *   - /proc/self/status TracerPid check
 *   - ARM BKPT instruction scanner
 *   - Timing-based single-step detection
 *   - .text integrity verification via embedded post-build hash
 *
 * The .text hash is embedded by tools/lkl/scripts/embed_hash.py after
 * linking.  Look for the symbol __ipacc_text_hash in .rodata.
 */

#include "anti_re.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <sys/ptrace.h>

/* ── SHA-256 (compact, public-domain derivation) ─────────────────────── */

struct sha256_ctx {
	uint32_t state[8];
	uint64_t count;
	uint8_t  buf[64];
};

static const uint32_t sha256_k[64] = {
	0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5,
	0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
	0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
	0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
	0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
	0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
	0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
	0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
	0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
	0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
	0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
	0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
	0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5,
	0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
	0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
	0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

static inline uint32_t sha256_rotr32(uint32_t x, unsigned int n)
{
	return (x >> n) | (x << (32 - n));
}

static inline uint32_t sha256_ch(uint32_t x, uint32_t y, uint32_t z)
{
	return (x & y) ^ (~x & z);
}

static inline uint32_t sha256_maj(uint32_t x, uint32_t y, uint32_t z)
{
	return (x & y) ^ (x & z) ^ (y & z);
}

static inline uint32_t sha256_bsig0(uint32_t x)
{
	return sha256_rotr32(x,  2) ^ sha256_rotr32(x, 13) ^ sha256_rotr32(x, 22);
}

static inline uint32_t sha256_bsig1(uint32_t x)
{
	return sha256_rotr32(x,  6) ^ sha256_rotr32(x, 11) ^ sha256_rotr32(x, 25);
}

static inline uint32_t sha256_ssig0(uint32_t x)
{
	return sha256_rotr32(x,  7) ^ sha256_rotr32(x, 18) ^ (x >> 3);
}

static inline uint32_t sha256_ssig1(uint32_t x)
{
	return sha256_rotr32(x, 17) ^ sha256_rotr32(x, 19) ^ (x >> 10);
}

static void sha256_transform(uint32_t state[8], const uint8_t block[64])
{
	uint32_t w[64];
	uint32_t a, b, c, d, e, f, g, h;
	int i;

	for (i = 0; i < 16; i++) {
		w[i] = ((uint32_t)block[i * 4 + 0] << 24) |
		       ((uint32_t)block[i * 4 + 1] << 16) |
		       ((uint32_t)block[i * 4 + 2] <<  8) |
		       ((uint32_t)block[i * 4 + 3]);
	}
	for (i = 16; i < 64; i++)
		w[i] = sha256_ssig1(w[i - 2]) + w[i - 7] +
		       sha256_ssig0(w[i - 15]) + w[i - 16];

	a = state[0]; b = state[1]; c = state[2]; d = state[3];
	e = state[4]; f = state[5]; g = state[6]; h = state[7];

	for (i = 0; i < 64; i++) {
		uint32_t t1 = h + sha256_bsig1(e) + sha256_ch(e, f, g) +
			      sha256_k[i] + w[i];
		uint32_t t2 = sha256_bsig0(a) + sha256_maj(a, b, c);
		h = g; g = f; f = e; e = d + t1;
		d = c; c = b; b = a; a = t1 + t2;
	}

	state[0] += a; state[1] += b; state[2] += c; state[3] += d;
	state[4] += e; state[5] += f; state[6] += g; state[7] += h;
}

static void sha256_init(struct sha256_ctx *ctx)
{
	ctx->state[0] = 0x6a09e667;
	ctx->state[1] = 0xbb67ae85;
	ctx->state[2] = 0x3c6ef372;
	ctx->state[3] = 0xa54ff53a;
	ctx->state[4] = 0x510e527f;
	ctx->state[5] = 0x9b05688c;
	ctx->state[6] = 0x1f83d9ab;
	ctx->state[7] = 0x5be0cd19;
	ctx->count = 0;
}

static void sha256_update(struct sha256_ctx *ctx, const void *data, size_t len)
{
	const uint8_t *p = (const uint8_t *)data;
	size_t i;

	for (i = 0; i < len; i++) {
		ctx->buf[ctx->count % 64] = p[i];
		ctx->count++;
		if ((ctx->count % 64) == 0)
			sha256_transform(ctx->state, ctx->buf);
	}
}

static void sha256_final(struct sha256_ctx *ctx, uint8_t digest[32])
{
	uint64_t bits = ctx->count * 8;
	int pad, i;

	pad = (ctx->count % 64 < 56) ? (56 - ctx->count % 64)
				     : (120 - ctx->count % 64);
	{
		uint8_t padding[120];
		memset(padding, 0, pad);
		padding[0] = 0x80;
		sha256_update(ctx, padding, pad);
	}

	{
		uint8_t len_buf[8];
		for (i = 0; i < 8; i++)
			len_buf[i] = (uint8_t)(bits >> (56 - i * 8));
		sha256_update(ctx, len_buf, 8);
	}

	for (i = 0; i < 8; i++) {
		digest[i * 4 + 0] = (uint8_t)(ctx->state[i] >> 24);
		digest[i * 4 + 1] = (uint8_t)(ctx->state[i] >> 16);
		digest[i * 4 + 2] = (uint8_t)(ctx->state[i] >>  8);
		digest[i * 4 + 3] = (uint8_t)(ctx->state[i]);
	}
}

/* ── anti-debug: ptrace self-trace ──────────────────────────────────── */

/*
 * PTRACE_TRACEME fails with EPERM if a debugger is already attached.
 * This is the most basic and reliable anti-debug check on Linux.
 */
static void anti_ptrace(void)
{
	if (ptrace(PTRACE_TRACEME, 0, 0, 0) == -1) {
		fprintf(stderr, "anti_re: debugger detected (ptrace)\n");
		_exit(1);
	}
}

/* ── anti-debug: TracerPid ──────────────────────────────────────────── */

/*
 * /proc/self/status contains "TracerPid:\t<pid>".  If non-zero, a process
 * (typically a debugger) is tracing us.
 */
static void anti_tracer_pid(void)
{
	FILE *fp;
	char line[128];

	fp = fopen("/proc/self/status", "r");
	if (!fp)
		return;

	while (fgets(line, sizeof(line), fp)) {
		int pid;

		if (sscanf(line, "TracerPid:\t%d", &pid) == 1) {
			if (pid != 0) {
				fprintf(stderr,
					"anti_re: debugger detected (TracerPid=%d)\n",
					pid);
				fclose(fp);
				_exit(1);
			}
			break;
		}
	}
	fclose(fp);
}

/* ── /proc/self/maps executable region helper ───────────────────────── */

static int find_exec_region(unsigned long *start, unsigned long *end)
{
	FILE *fp;
	char line[256];

	fp = fopen("/proc/self/maps", "r");
	if (!fp)
		return -1;

	while (fgets(line, sizeof(line), fp)) {
		unsigned long s, e;
		char perms[5];

		if (sscanf(line, "%lx-%lx %4s", &s, &e, perms) == 3) {
			if (perms[2] == 'x') { /* executable */
				*start = s;
				*end = e;
				fclose(fp);
				return 0;
			}
		}
	}
	fclose(fp);
	return -1;
}

/* ── anti-debug: breakpoint scan ────────────────────────────────────── */

/*
 * Scans the executable mapping from /proc/self/maps for ARM BKPT
 * instructions (0xe1200070) inserted by debuggers.  Also checks for
 * the Thumb-2 BKPT encoding (0xbe??).
 */
void anti_bp_scan(void)
{
	unsigned long start, end;

	if (find_exec_region(&start, &end) != 0) {
		fprintf(stderr,
			"anti_re: cannot find exec region for bp scan\n");
		return;
	}

#if defined(__aarch64__)
	{
		const uint32_t *p;
		for (p = (const uint32_t *)start;
		     (unsigned long)(p + 1) <= end; p++) {
			uint32_t w = *p;

			/*
			 * ARM64 BKPT #imm16
			 * Encoding: 1101.0100.001x.xxxx.xxxx.xxxx.xxx0.0000
			 */
			if ((w & 0xffe0001f) == 0xd4200000) {
				fprintf(stderr,
					"anti_re: AArch64 BKPT at %p (0x%08x)\n",
					(void *)p, w);
				_exit(1);
			}
		}
	}
#elif defined(__arm__)
	{
		const uint32_t *p;
		for (p = (const uint32_t *)start;
		     (unsigned long)(p + 1) <= end; p++) {
			uint32_t w = *p;

			/* ARM BKPT: 0xe1200070 (ARM mode) variants */
			if ((w & 0xfff000f0) == 0xe1200070) {
				fprintf(stderr,
					"anti_re: ARM BKPT at %p (0x%08x)\n",
					(void *)p, w);
				_exit(1);
			}
			/* Thumb BKPT: 0xbe?? in the lower half-word */
			if ((w & 0x0000ff00) == 0x0000be00) {
				fprintf(stderr,
					"anti_re: Thumb BKPT at %p (0x%08x)\n",
					(void *)p, w);
				_exit(1);
			}
		}
	}
#else
	/*
	 * x86 / x86_64: INT3 = 0xCC (single-byte breakpoint).
	 * Scan byte-by-byte; a debugger overwrites the first byte of
	 * the target instruction with 0xCC.
	 */
	{
		const unsigned char *p;
		for (p = (const unsigned char *)start;
		     (unsigned long)p < end; p++) {
			if (*p == 0xcc) {
				fprintf(stderr,
					"anti_re: x86 INT3 at %p\n",
					(void *)p);
				_exit(1);
			}
		}
	}
#endif
}

/* ── anti-debug: timing check ───────────────────────────────────────── */

static struct timespec anti_timing_t0;

void anti_timing_start(void)
{
	clock_gettime(CLOCK_MONOTONIC, &anti_timing_t0);
}

void anti_timing_end(unsigned int threshold_us)
{
	struct timespec t1;
	long elapsed_us;

	clock_gettime(CLOCK_MONOTONIC, &t1);
	elapsed_us = (t1.tv_sec - anti_timing_t0.tv_sec) * 1000000L +
		     (t1.tv_nsec - anti_timing_t0.tv_nsec) / 1000L;

	if (elapsed_us > (long)threshold_us) {
		fprintf(stderr,
			"anti_re: timing anomaly %ld us > %u us (single-step?)\n",
			elapsed_us, threshold_us);
		_exit(1);
	}
}

/* ── integrity check ────────────────────────────────────────────────── */

/*
 * The 32-byte SHA-256 hash of the .text section, embedded by
 * tools/lkl/scripts/embed_hash.py after linking.
 *
 * Placed in a dedicated section so the post-build script can locate
 * and patch it deterministically.
 */
__attribute__((section(".rodata.integrity"), aligned(32), used))
const uint8_t __ipacc_text_hash[32] = {
	[0 ... 31] = 0
};

int anti_integrity_check(void)
{
	unsigned long start, end;
	struct sha256_ctx ctx;
	uint8_t computed[32];
	int i;

	if (find_exec_region(&start, &end) != 0) {
		fprintf(stderr,
			"anti_re: cannot find exec region for integrity\n");
		return -1;
	}

	sha256_init(&ctx);
	sha256_update(&ctx, (const void *)start, end - start);
	sha256_final(&ctx, computed);

	for (i = 0; i < 32; i++) {
		if (computed[i] != __ipacc_text_hash[i]) {
			fprintf(stderr,
				"anti_re: .text integrity FAILED at byte %d\n",
				i);
			return -1;
		}
	}
	return 0;
}

/* ── entry point ────────────────────────────────────────────────────── */

void anti_re_early_init(void)
{
	/*
	 * Prevent --gc-sections from discarding __ipacc_text_hash by
	 * emitting a reference the linker can't elide.
	 */
	__asm__ __volatile__("" : : "r"(__ipacc_text_hash));
	anti_ptrace();
	anti_tracer_pid();
}

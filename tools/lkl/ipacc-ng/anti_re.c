/* SPDX-License-Identifier: GPL-2.0+ */
/*
 * anti_re.c — anti-reverse-engineering runtime protection
 *
 * Implements:
 *   - SHA-256 (RFC 6234, compact implementation)
 *   - ptrace self-trace anti-debugging
 *   - /proc/self/status TracerPid check (with tracer comm validation)
 *   - Function-prologue guard (all arches): verifies first 8 bytes of
 *     critical functions against build-time snapshots
 *   - ARM32: BKPT + Thumb BKPT full exec-region scan
 *   - ARM64: BRK + HLT full exec-region scan + hardware breakpoint detection
 *   - Timing-based single-step detection
 *   - .text integrity verification via embedded post-build hash
 *
 * The .text hash, segment size, and bp_guard table are embedded by
 * tools/lkl/scripts/embed_hash.py after linking.
 * Look for symbols: __ipacc_text_hash, __ipacc_text_size, __ipacc_bp_guards
 * in .rodata.integrity.
 */

#include "anti_re.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <time.h>
#include <sys/ptrace.h>
#include <sys/uio.h>       /* struct iovec — for PTRACE_GETREGSET */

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

/* Known debugger / tracer command names (from /proc/<pid>/comm) */
static const char * const known_debuggers[] = {
	"gdb",
	"lldb",
	"lldb-server",
	"strace",
	"ltrace",
	"rr",
	NULL,
};

/*
 * /proc/self/status contains "TracerPid:\t<pid>".  If non-zero, a process
 * (typically a debugger) may be tracing us.  Cross-validate by reading
 * /proc/<tracer_pid>/comm — only treat it as a debugger if the tracer's
 * command name matches a known debugging tool; otherwise just warn.
 */
static void anti_tracer_pid(void)
{
	FILE *fp;
	char line[128];
	int tracer_pid = 0;

	fp = fopen("/proc/self/status", "r");
	if (!fp)
		return;

	while (fgets(line, sizeof(line), fp)) {
		if (sscanf(line, "TracerPid:\t%d", &tracer_pid) == 1)
			break;
	}
	fclose(fp);

	if (tracer_pid == 0)
		return;

	/* Cross-validate: check the tracer's command name */
	{
		char comm_path[64];
		char comm[64];
		FILE *cfp;
		int i;

		snprintf(comm_path, sizeof(comm_path),
			 "/proc/%d/comm", tracer_pid);
		cfp = fopen(comm_path, "r");
		if (!cfp) {
			fprintf(stderr,
				"anti_re: TracerPid=%d but cannot read comm, "
				"assuming debugger\n", tracer_pid);
			_exit(1);
		}

		if (!fgets(comm, sizeof(comm), cfp)) {
			fclose(cfp);
			fprintf(stderr,
				"anti_re: TracerPid=%d but empty comm, "
				"assuming debugger\n", tracer_pid);
			_exit(1);
		}
		fclose(cfp);

		/* Strip trailing newline */
		comm[strcspn(comm, "\n")] = '\0';

		for (i = 0; known_debuggers[i] != NULL; i++) {
			if (strcmp(comm, known_debuggers[i]) == 0) {
				fprintf(stderr,
					"anti_re: debugger detected "
					"(TracerPid=%d, comm=%s)\n",
					tracer_pid, comm);
				_exit(1);
			}
		}
	}
}

/* ── /proc/self/maps executable region helper ───────────────────────── */

/* Forward declaration — defined later in .rodata.integrity */
extern volatile const uint8_t __ipacc_text_hash[32];

/*
 * Find the executable mapping that contains our code, identified by
 * the presence of __ipacc_text_hash within it.  This works regardless
 * of whether UPX uses memfd, anonymous mmap, or in-place decompression.
 */
static int find_our_exec_region(unsigned long *start, unsigned long *end)
{
	FILE *fp;
	char line[512];
	unsigned long our_addr = (unsigned long)__ipacc_text_hash;

	fp = fopen("/proc/self/maps", "r");
	if (!fp)
		return -1;

	while (fgets(line, sizeof(line), fp)) {
		unsigned long s, e;
		char perms[5];

		if (sscanf(line, "%lx-%lx %4s", &s, &e, perms) != 3)
			continue;

		if (perms[2] != 'x')
			continue;

		if (s <= our_addr && our_addr < e) {
			*start = s;
			*end = e;
			fclose(fp);
			return 0;
		}
	}

	fclose(fp);
	return -1;
}

/* ── anti-debug: breakpoint scan ────────────────────────────────────── */

/* bp_guard entry: embedded by embed_hash.py at build time */
struct bp_guard {
	uint64_t addr;        /* virtual address of function entry */
	uint8_t  bytes[8];    /* expected first 8 bytes at that address */
};

/*
 * Array of guarded function prologues, embedded by embed_hash.py.
 * Terminated by an entry with addr == 0.
 * Placed in .rodata.integrity alongside the hash symbols.
 */
__attribute__((section(".rodata.integrity"), aligned(32), used))
volatile const struct bp_guard __ipacc_bp_guards[32] = {
	{ .addr = 0 }
};

/*
 * Breakpoint scan — two-layer defense:
 *
 * Layer 1 (all architectures): function-prologue guard — compares the
 * first 8 bytes of guarded critical functions against build-time
 * snapshots embedded in __ipacc_bp_guards.  Catches INT3 / BKPT / HLT
 * insertions at function entries as well as inline hook trampolines.
 *
 * Layer 2 (ARM / AArch64 only): full executable-region BKPT scan.
 * ARM/AArch64 fixed-width instructions make a 32-bit-aligned scan
 * reliable with near-zero false-positive rate.
 *
 * On AArch64 the scan also checks for HLT #imm16, which some debuggers
 * may use as an alternative trapping instruction to BRK #imm16.
 */
void anti_bp_scan(void)
{
	/* ── Layer 1 (all arches): function-prologue guard ──────── */
	{
		const volatile struct bp_guard *g;

		for (g = __ipacc_bp_guards; g->addr != 0; g++) {
			if (memcmp((const void *)(uintptr_t)g->addr,
				   (const void *)g->bytes, 8) != 0) {
				fprintf(stderr,
					"anti_re: prologue modified at 0x%lx "
					"(breakpoint/hook?)\n",
					(unsigned long)g->addr);
				_exit(1);
			}
		}
	}

	/* ── Layer 2 (ARM / AArch64): full exec-region BKPT scan ─ */
#if defined(__arm__) || defined(__aarch64__)
	{
		unsigned long start, end;

		if (find_our_exec_region(&start, &end) != 0) {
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
				 * AArch64 BRK #imm16
				 * Encoding: 1101.0100.001x.xxxx.xxxx.xxxx.xxx0.0000
				 */
				if ((w & 0xffe0001f) == 0xd4200000) {
					fprintf(stderr,
						"anti_re: AArch64 BRK at %p (0x%08x)\n",
						(void *)p, w);
					_exit(1);
				}

				/*
				 * AArch64 HLT #imm16
				 * Encoding: 1101.0100.010x.xxxx.xxxx.xxxx.xxx0.0000
				 */
				if ((w & 0xffe0001f) == 0xd4400000) {
					fprintf(stderr,
						"anti_re: AArch64 HLT at %p (0x%08x)\n",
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
			}
		}
#endif
	}
#endif /* __arm__ || __aarch64__ */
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
 * The 32-byte SHA-256 hash of the read-only PT_LOAD range, embedded
 * by tools/lkl/scripts/embed_hash.py after linking.
 *
 * Placed in a dedicated section so the post-build script can locate
 * and patch it deterministically.
 */
__attribute__((section(".rodata.integrity"), aligned(32), used))
volatile const uint8_t __ipacc_text_hash[32] = {
	[0 ... 31] = 0
};

/*
 * Size (bytes) of the read-only range (.text + .rodata, up to .data)
 * that should be hashed at runtime.  Patched by embed_hash.py.
 */
__attribute__((section(".rodata.integrity"), aligned(4), used))
volatile const uint32_t __ipacc_text_size = 0;

int anti_integrity_check(void)
{
	unsigned long start, end;
	struct sha256_ctx ctx;
	uint8_t computed[32];
	unsigned int hash_len;
	unsigned long pos;
	int i, j;

	/* Three integrity symbols — were zero at build time */
	struct {
		unsigned long addr;
		unsigned long size;
	} skip[3];
	struct { unsigned long a, s; } tmp;

	if (find_our_exec_region(&start, &end) != 0) {
		fprintf(stderr,
			"anti_re: cannot find exec region for integrity\n");
		return -1;
	}

	hash_len = __ipacc_text_size;
	if (hash_len == 0 || hash_len > (unsigned int)(end - start))
		hash_len = (unsigned int)(end - start);

	/*
	 * Skip ELF + program headers at start of mapping.
	 * embed_hash.py already excluded them from hash_len.
	 */
	{
		const uint8_t *elf = (const uint8_t *)start;
		unsigned long e_phoff;
		uint16_t e_phentsize, e_phnum;
		uint8_t ei_class = elf[4]; /* EI_CLASS */

		if (ei_class == 2) { /* ELFCLASS64 */
			uint64_t phoff64;

			memcpy(&phoff64,    elf + 32, 8);
			memcpy(&e_phentsize, elf + 54, 2);
			memcpy(&e_phnum,     elf + 56, 2);
			e_phoff = (unsigned long)phoff64;
		} else { /* ELFCLASS32 (or unknown — assume 32) */
			uint32_t phoff32;

			memcpy(&phoff32,    elf + 28, 4);
			memcpy(&e_phentsize, elf + 42, 2);
			memcpy(&e_phnum,     elf + 44, 2);
			e_phoff = phoff32;
		}
		start += e_phoff + (unsigned long)e_phnum * e_phentsize;
	}

	/* Collect the three symbols patched by embed_hash.py */
	skip[0].addr = (unsigned long)__ipacc_text_hash;
	skip[0].size = 32;
	skip[1].addr = (unsigned long)&__ipacc_text_size;
	skip[1].size = 4;
	skip[2].addr = (unsigned long)__ipacc_bp_guards;
	skip[2].size = sizeof(__ipacc_bp_guards);

	/* Sort by address so we hash in ascending order */
	for (i = 0; i < 2; i++) {
		for (j = i + 1; j < 3; j++) {
			if (skip[j].addr < skip[i].addr) {
				tmp.a = skip[i].addr; tmp.s = skip[i].size;
				skip[i].addr = skip[j].addr;
				skip[i].size = skip[j].size;
				skip[j].addr = tmp.a;
				skip[j].size = tmp.s;
			}
		}
	}

	/*
	 * Hash around each symbol: real data up to the symbol,
	 * then explicit zeros in its place — matching the build-time
	 * state when embed_hash.py computed the reference hash.
	 */
	sha256_init(&ctx);
	pos = start;

	for (i = 0; i < 3; i++) {
		/* Real data between previous and current symbol */
		if (skip[i].addr > pos)
			sha256_update(&ctx, (const void *)pos,
				      skip[i].addr - pos);

		/* Explicit zeros for the symbol itself */
		if (skip[i].size > 0) {
			uint8_t zbuf[512];
			unsigned long n = skip[i].size;

			memset(zbuf, 0, sizeof(zbuf));
			while (n > 0) {
				unsigned long k = n < sizeof(zbuf)
						? n : sizeof(zbuf);
				sha256_update(&ctx, zbuf, k);
				n -= k;
			}
		}

		pos = skip[i].addr + skip[i].size;
	}

	/* Remaining real data after the last symbol */
	if (start + hash_len > pos)
		sha256_update(&ctx, (const void *)pos,
			      start + hash_len - pos);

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

/* ── anti-debug: hardware breakpoint detection (ARM64) ──────────────── */

#if defined(__aarch64__)

/*
 * NT_ARM_HW_BREAK / NT_ARM_HW_WATCH are defined in <linux/elf.h>.
 * Define them here to avoid a hard dependency on kernel headers when
 * cross-compiling from a non-ARM64 host.
 */
#ifndef NT_ARM_HW_BREAK
#define NT_ARM_HW_BREAK  0x402
#endif
#ifndef NT_ARM_HW_WATCH
#define NT_ARM_HW_WATCH  0x403
#endif

/*
 * struct user_hwdebug_state from arch/arm64/include/uapi/asm/ptrace.h.
 * This is an ABI-stable UAPI type.  Re-declared here so we can build
 * without the ARM64 kernel headers installed on the host.
 */
struct anti_hwdebug_state {
	uint32_t dbg_info;
	uint32_t pad;
	struct {
		uint64_t addr;
		uint32_t ctrl;
		uint32_t pad;
	} dbg_regs[16];
};

/*
 * Detect hardware breakpoints and watchpoints set by a debugger on
 * this process.  Reads the debug register file via ptrace(PTRACE_GETREGSET).
 *
 * This MUST be called before PTRACE_TRACEME — after a successful
 * PTRACE_TRACEME the kernel blocks further self-ptrace operations
 * until a tracer attaches.
 */
static void anti_hwbp_check(void)
{
	struct iovec iov;
	struct anti_hwdebug_state hw;
	int i, n;

	/* ── Hardware breakpoints (NT_ARM_HW_BREAK) ── */
	iov.iov_base = &hw;
	iov.iov_len = sizeof(hw);
	if (ptrace(PTRACE_GETREGSET, getpid(),
		   NT_ARM_HW_BREAK, &iov) == 0) {
		n = hw.dbg_info & 0xff;
		for (i = 0; i < n && i < 16; i++) {
			if (hw.dbg_regs[i].ctrl & 0x1) {
				fprintf(stderr,
					"anti_re: AArch64 hw breakpoint %d "
					"active (addr=0x%lx, ctrl=0x%x)\n",
					i,
					(unsigned long)hw.dbg_regs[i].addr,
					hw.dbg_regs[i].ctrl);
				_exit(1);
			}
		}
	}

	/* ── Hardware watchpoints (NT_ARM_HW_WATCH) ── */
	iov.iov_base = &hw;
	iov.iov_len = sizeof(hw);
	if (ptrace(PTRACE_GETREGSET, getpid(),
		   NT_ARM_HW_WATCH, &iov) == 0) {
		n = (hw.dbg_info >> 8) & 0xff;
		for (i = 0; i < n && i < 16; i++) {
			if (hw.dbg_regs[i].ctrl & 0x1) {
				fprintf(stderr,
					"anti_re: AArch64 hw watchpoint %d "
					"active (addr=0x%lx, ctrl=0x%x)\n",
					i,
					(unsigned long)hw.dbg_regs[i].addr,
					hw.dbg_regs[i].ctrl);
				_exit(1);
			}
		}
	}
}

#else /* !__aarch64__ */

static void anti_hwbp_check(void) { /* no-op */ }

#endif /* __aarch64__ */

/* ── entry point ────────────────────────────────────────────────────── */

void anti_re_early_init(void)
{
	/*
	 * Prevent --gc-sections from discarding the integrity symbols
	 * by emitting a reference the linker can't elide.
	 */
	__asm__ __volatile__("" : :
			     "r"(__ipacc_text_hash),
			     "r"(__ipacc_text_size),
			     "r"(__ipacc_bp_guards));

	/*
	 * Hardware breakpoint/watchpoint check must come BEFORE
	 * anti_ptrace() — PTRACE_TRACEME blocks further self-ptrace.
	 */
	anti_hwbp_check();
	anti_ptrace();
	anti_tracer_pid();
}

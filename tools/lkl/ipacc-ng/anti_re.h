/* SPDX-License-Identifier: GPL-2.0+ */
#ifndef IPACC_ANTI_RE_H
#define IPACC_ANTI_RE_H

/*
 * Anti-reverse-engineering protection module.
 *
 * Layers:
 *   - ptrace self-attach to detect debuggers (gdb, strace, ltrace)
 *   - /proc/self/status TracerPid check with tracer comm cross-validation
 *   - Function-prologue guard (all arches): verifies first 8 bytes of
 *     critical functions against build-time snapshots
 *   - Full exec-region BKPT scan (ARM32: ARM + Thumb; ARM64: BRK + HLT)
 *   - AArch64 hardware breakpoint/watchpoint detection
 *   - Timing check to detect single-step debugging
 *   - SHA-256 integrity verification of .text section
 *
 * Usage:
 *   anti_re_early_init()  — call once at startup, before any other work
 *   anti_bp_scan()        — call periodically at security-sensitive points
 *   anti_integrity_check()— returns 0 on success, -1 if .text was tampered
 */

void anti_re_early_init(void);
void anti_bp_scan(void);
int  anti_integrity_check(void);

/*
 * Timing check: call anti_timing_start() before a critical code block,
 * anti_timing_end() after.  If the elapsed wall-clock time exceeds
 * threshold_us (e.g. 500000 for 500 us), the process exits — the block
 * was likely single-stepped.
 */
void anti_timing_start(void);
void anti_timing_end(unsigned int threshold_us);

#endif /* IPACC_ANTI_RE_H */

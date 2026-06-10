#!/usr/bin/env python3
"""
Comprehensive e2e performance test for the transparent TCP gateway.

Runs the full bandwidth × RTT × loss matrix specified in CLAUDE.md:
- 15 bandwidths (9.6kbps .. 622mbps)
- 5 RTT delays (10ms .. 1400ms)
- 6 loss rates (0% .. 8%)
= 450 combinations × 3 trials × 300s each

Compares gateway throughput against channel baselines and computes
acceleration efficiency: efficiency = gateway_throughput / baseline_throughput.

Usage:
  sudo ./e2e_comprehensive_test.py                    # Full matrix
  sudo ./e2e_comprehensive_test.py --bw 100 --rtt 300 --loss 1  # Single case
  sudo ./e2e_comprehensive_test.py --bw 100           # All RTT×loss for one BW
  sudo ./e2e_comprehensive_test.py --resume            # Resume from last run
  sudo ./e2e_comprehensive_test.py --dry-run            # Print plan without running
  sudo ./e2e_comprehensive_test.py --no-low-bw          # Skip <1Mbps (problematic)
"""

import os, sys, json, time, argparse, statistics, signal
from pathlib import Path
from datetime import datetime, timedelta
from typing import Optional, Dict, List

SCRIPT_DIR = Path(__file__).resolve().parent
BASELINE_DIR = SCRIPT_DIR / "baselines"
# Resolve real user home even under sudo
_USER = os.environ.get('SUDO_USER', os.environ.get('USER', ''))
if _USER and _USER != 'root':
    _HOME = Path(f"/home/{_USER}")
else:
    _HOME = Path.home()
RESULTS_DIR = _HOME / "tmp"
RESULTS_FILE = RESULTS_DIR / "e2e_comprehensive_results.json"

# ---------------------------------------------------------------------------
# Test matrix (from CLAUDE.md)
# ---------------------------------------------------------------------------
BANDWIDTHS_MBPS = [
    0.0096, 0.032, 0.064, 0.128, 0.256, 0.512,
    1, 2, 8, 26, 35, 50, 100, 155, 622,
]
RTT_MS_VALUES = [10, 300, 500, 1000, 1400]
LOSS_PCT_VALUES = [0, 0.1, 1, 3, 5, 8]
DEFAULT_DURATION = 300
DEFAULT_TRIALS = 3

# Terminal colours
RED = '\033[0;31m'; GREEN = '\033[0;32m'; YELLOW = '\033[1;33m'
BLUE = '\033[0;34m'; CYAN = '\033[0;36m'; MAGENTA = '\033[0;35m'
BOLD = '\033[1m'; NC = '\033[0m'

def _print(colour, label, msg):
    print(f"{colour}[{label}]{NC} {msg}")

info = lambda m: _print(GREEN, "INFO", m)
warn = lambda m: _print(YELLOW, "WARN", m)
err = lambda m: _print(RED, "ERROR", m)
step = lambda m: _print(BLUE, "STEP", m)
perf = lambda m: _print(CYAN, "PERF", m)
header = lambda m: print(f"\n{MAGENTA}{BOLD}{'='*60}{NC}\n{MAGENTA}{BOLD}  {m}{NC}\n{MAGENTA}{BOLD}{'='*60}{NC}\n")


# ---------------------------------------------------------------------------
# Baseline helpers
# ---------------------------------------------------------------------------
def load_baseline(bw_mbps: float) -> Optional[dict]:
    """Load the channel baseline JSON for a given bandwidth."""
    bw_str = f"{bw_mbps:.4f}".rstrip('0').rstrip('.')
    path = BASELINE_DIR / f"baseline_{bw_str}mbps.json"
    if path.exists():
        try:
            return json.loads(path.read_text())
        except (json.JSONDecodeError, OSError):
            return None
    return None


def get_baseline_throughput(bw_mbps: float) -> float:
    """Return baseline throughput in Mbps, or 0 if unavailable."""
    bl = load_baseline(bw_mbps)
    if bl and bl.get("avg_mbps", 0) > 0:
        return bl["avg_mbps"]
    return 0.0


# ---------------------------------------------------------------------------
# Results persistence
# ---------------------------------------------------------------------------
def load_previous_results() -> Optional[dict]:
    """Load previous results for resumption."""
    if RESULTS_FILE.exists():
        try:
            return json.loads(RESULTS_FILE.read_text())
        except (json.JSONDecodeError, OSError):
            pass
    return None


def save_results(data: dict):
    """Atomically save results to JSON."""
    tmp = Path(str(RESULTS_FILE) + ".tmp")
    tmp.write_text(json.dumps(data, indent=2))
    tmp.rename(RESULTS_FILE)


def make_case_key(bw: float, rtt: int, loss: float) -> str:
    """Create a unique key for a test case."""
    bw_str = f"{bw:.4f}".rstrip('0').rstrip('.')
    loss_str = f"{loss:.1f}".rstrip('0').rstrip('.')
    return f"bw{bw_str}_rtt{rtt}_loss{loss_str}"


def case_completed(results_data: dict, bw: float, rtt: int, loss: float) -> bool:
    """Check if a test case has already been completed."""
    key = make_case_key(bw, rtt, loss)
    for r in results_data.get("results", []):
        if r.get("key") == key and r.get("completed", False):
            return True
    return False


# ---------------------------------------------------------------------------
# E2E Test Runner
# ---------------------------------------------------------------------------
class E2ERunner:
    """Runs comprehensive e2e tests by calling perf_test infrastructure."""

    def __init__(self, duration: int = DEFAULT_DURATION, trials: int = DEFAULT_TRIALS,
                 cc_algo: str = "bbr", extra_gw_args: list = None,
                 pacing_burst: int = None):
        self.duration = duration
        self.trials = trials
        self.cc_algo = cc_algo
        self.extra_gw_args = extra_gw_args or []
        self.pacing_burst = pacing_burst
        self.interrupted = False

        # Import perf_test at init time so errors surface early
        sys.path.insert(0, str(SCRIPT_DIR))
        from perf_test import (
            cleanup_previous, setup_network, run_single_test,
        )
        self._cleanup = cleanup_previous
        self._setup_net = setup_network
        self._run_test = run_single_test

        # Save original signal handlers
        self._original_sigint = signal.getsignal(signal.SIGINT)
        self._original_sigterm = signal.getsignal(signal.SIGTERM)

    def _sig_handler(self, signum, frame):
        info(f"Received signal {signum}, finishing current test then stopping...")
        self.interrupted = True

    def run_case(self, bw: float, rtt: int, loss: float, jitter: int = 0,
                 tmpdir: Path = None) -> dict:
        """Run one test case (multiple trials). Returns result dict."""
        if tmpdir is None:
            tmpdir = _HOME / "tmp" / f"e2e_{os.getpid()}"
            tmpdir.mkdir(parents=True, exist_ok=True)

        # Determine pacing burst based on bandwidth tier.
        # Explicit --pacing-burst overrides tier selection.
        burst = self.pacing_burst
        if burst is None:
            if bw >= 155:
                burst = 1048576   # 1 MB
            elif bw >= 8:
                burst = 524288    # 512 KB
            elif bw >= 1:
                burst = 262144    # 256 KB

        key = make_case_key(bw, rtt, loss)
        case_result = {
            "key": key,
            "bw_mbps": bw,
            "rtt_ms": rtt,
            "loss_pct": loss,
            "jitter_ms": jitter,
            "duration_s": self.duration,
            "pacing_burst": burst if burst else 131072,
            "trials": [],
            "completed": False,
        }

        # Set up network topology + tc for this case
        step(f"Setting up topology: BW={bw}Mbps RTT={rtt}ms loss={loss}%")
        try:
            (client_ns, server_ns, client_lan, server_lan,
             client_peer, server_peer, client_ip, server_ip,
             wan_gw1, wan_gw2) = self._setup_net(bw, rtt, loss, jitter)
        except Exception as e:
            err(f"Network setup failed: {e}")
            case_result["error"] = f"setup failed: {e}"
            return case_result

        extra_args = list(self.extra_gw_args) + ["--cc-algo", self.cc_algo]
        if burst:
            extra_args += ["--pacing-burst", str(burst)]

        for trial_idx in range(1, self.trials + 1):
            if self.interrupted:
                warn(f"Interrupted — skipping trial {trial_idx}/{self.trials}")
                break

            label = f"e2e_{key}_t{trial_idx}"
            info(f"  Trial {trial_idx}/{self.trials}: {label}")

            trial_start = time.monotonic()
            try:
                result = self._run_test(
                    label=label, rtt=rtt, loss=loss, wan_bw=bw,
                    duration=self.duration, parallel=1,
                    max_sessions=2,
                    client_lan=client_lan, server_lan=server_lan,
                    client_ns=client_ns, server_ns=server_ns,
                    client_peer=client_peer, server_ip=server_ip,
                    tmpdir=tmpdir, extra_gw_args=extra_args,
                )
            except Exception as e:
                result = {"success": False, "error": str(e),
                          "throughput_mbps": 0.0}

            trial_elapsed = time.monotonic() - trial_start
            trial_data = {
                "trial": trial_idx,
                "success": result.get("success", False),
                "throughput_mbps": round(result.get("throughput_mbps", 0), 4),
                "error": result.get("error", ""),
                "elapsed_s": round(trial_elapsed, 1),
            }
            case_result["trials"].append(trial_data)

            tp = result.get("throughput_mbps", 0)
            if result.get("success"):
                perf(f"    -> {GREEN}{tp:.4f} Mbps{NC} ({trial_elapsed:.0f}s)")
            else:
                warn(f"    -> {RED}FAIL{NC}: {result.get('error', 'unknown')[:80]}")

            # Small pause between trials to let ports/connections settle
            time.sleep(2)

        # Teardown WAN + cleanup
        try:
            from perf_test import teardown_wan
            teardown_wan()
        except Exception:
            pass
        try:
            self._cleanup()
        except Exception:
            pass
        time.sleep(0.5)

        # Compute aggregate stats
        successes = [t["throughput_mbps"] for t in case_result["trials"] if t["success"]]
        if successes:
            case_result["avg_throughput_mbps"] = round(statistics.mean(successes), 4)
            case_result["stdev_throughput_mbps"] = round(
                statistics.stdev(successes), 4) if len(successes) > 1 else 0.0
            case_result["min_throughput_mbps"] = round(min(successes), 4)
            case_result["max_throughput_mbps"] = round(max(successes), 4)
        else:
            case_result["avg_throughput_mbps"] = 0.0
            case_result["stdev_throughput_mbps"] = 0.0
            case_result["min_throughput_mbps"] = 0.0
            case_result["max_throughput_mbps"] = 0.0

        # Baseline comparison
        baseline_tp = get_baseline_throughput(bw)
        case_result["baseline_mbps"] = baseline_tp
        if baseline_tp > 0 and case_result["avg_throughput_mbps"] > 0:
            case_result["efficiency_vs_baseline_pct"] = round(
                case_result["avg_throughput_mbps"] / baseline_tp * 100, 1)
        else:
            case_result["efficiency_vs_baseline_pct"] = 0.0

        # Nominal ratio: actual throughput / target bandwidth
        if bw > 0 and case_result["avg_throughput_mbps"] > 0:
            case_result["nominal_ratio_pct"] = round(
                case_result["avg_throughput_mbps"] / bw * 100, 1)
        else:
            case_result["nominal_ratio_pct"] = 0.0

        case_result["completed"] = True
        return case_result

    def run_matrix(self, bw_list: List[float], rtt_list: List[int],
                   loss_list: List[float], resume_data: dict = None):
        """Run the full test matrix, saving results incrementally."""
        # Always try to merge with existing results to avoid overwriting
        if resume_data is None:
            resume_data = load_previous_results()
        results_data = resume_data or {
            "test_config": {
                "duration_s": self.duration,
                "trials_per_case": self.trials,
                "cc_algo": self.cc_algo,
            },
            "started": datetime.now().isoformat(),
            "completed": None,
            "results": [],
        }

        # Build task list, skipping already-completed cases
        tasks = []
        skipped = 0
        for bw in bw_list:
            for rtt in rtt_list:
                for loss in loss_list:
                    if case_completed(results_data, bw, rtt, loss):
                        skipped += 1
                        continue
                    tasks.append((bw, rtt, loss))

        total = len(tasks)

        header(f"E2E Comprehensive Test: {total} pending cases"
               f"{f' ({skipped} already completed)' if skipped > 0 else ''}")
        info(f"Duration: {self.duration}s, Trials per case: {self.trials}")
        info(f"CC algo: {self.cc_algo}")
        est_hours = total * (self.duration * self.trials + 30) / 3600.0
        info(f"Estimated remaining time: {est_hours:.1f} hours ({est_hours/24:.1f} days)")

        # Register signal handlers
        signal.signal(signal.SIGINT, self._sig_handler)
        signal.signal(signal.SIGTERM, self._sig_handler)

        tmpdir = _HOME / "tmp" / f"e2e_{os.getpid()}"
        tmpdir.mkdir(parents=True, exist_ok=True)

        case_start_time = time.monotonic()

        for idx, (bw, rtt, loss) in enumerate(tasks):
            if self.interrupted:
                warn("Interrupted — saving progress and exiting.")
                break

            case_num = idx + 1
            progress_pct = case_num / total * 100 if total > 0 else 0
            elapsed = time.monotonic() - case_start_time
            if case_num > 1:
                eta_seconds = (elapsed / (case_num - 1)) * (total - case_num + 1)
                eta_str = str(timedelta(seconds=int(eta_seconds)))
            else:
                eta_str = "calculating..."

            header(f"Case {case_num}/{total} ({progress_pct:.1f}%) ETA: {eta_str}"
                   f"\n  BW={bw}Mbps RTT={rtt}ms loss={loss}%")

            case_result = self.run_case(bw, rtt, loss, tmpdir=tmpdir)

            # Update or append result in the results list
            existing_idx = None
            for i, r in enumerate(results_data["results"]):
                if r.get("key") == case_result["key"]:
                    existing_idx = i
                    break
            if existing_idx is not None:
                results_data["results"][existing_idx] = case_result
            else:
                results_data["results"].append(case_result)

            # Quick summary for this case
            avg_tp = case_result.get("avg_throughput_mbps", 0)
            baseline_tp = case_result.get("baseline_mbps", 0)
            eff = case_result.get("efficiency_vs_baseline_pct", 0)
            nominal = case_result.get("nominal_ratio_pct", 0)
            perf(f"  Case result: avg={avg_tp:.4f} Mbps, nominal={nominal:.1f}%, "
                 f"baseline={baseline_tp:.2f} Mbps, eff={eff:.1f}%")

            # Save incrementally after each case
            results_data["last_updated"] = datetime.now().isoformat()
            save_results(results_data)

            # Small inter-case pause
            time.sleep(1)

        # Restore signal handlers
        signal.signal(signal.SIGINT, self._original_sigint)
        signal.signal(signal.SIGTERM, self._original_sigterm)

        results_data["completed"] = datetime.now().isoformat()
        save_results(results_data)

        return results_data


# ---------------------------------------------------------------------------
# Report generation
# ---------------------------------------------------------------------------
def print_final_report(results_data: dict):
    """Print a comprehensive final report with baseline comparison."""
    results = results_data.get("results", [])
    if not results:
        warn("No results to report.")
        return

    header("E2E Comprehensive Test — Final Report")

    # Overall stats
    completed = [r for r in results if r.get("completed")]
    successful = [r for r in completed if r.get("avg_throughput_mbps", 0) > 0]
    failed = [r for r in completed if r.get("avg_throughput_mbps", 0) == 0]

    print(f"\n{BOLD}Overall Statistics:{NC}")
    print(f"  Total test cases:     {len(results)}")
    print(f"  Completed:            {len(completed)}")
    print(f"  Successful (TP>0):    {len(successful)}")
    print(f"  Failed (TP=0):        {len(failed)}")

    if successful:
        effs = [r["efficiency_vs_baseline_pct"] for r in successful
                if r.get("efficiency_vs_baseline_pct", 0) > 0]
        if effs:
            print(f"  Efficiency range:     {min(effs):.1f}% – {max(effs):.1f}%")
            print(f"  Efficiency mean:      {statistics.mean(effs):.1f}%")
            print(f"  Efficiency median:    {statistics.median(effs):.1f}%")

    # Per-bandwidth summary
    print(f"\n{BOLD}Per-Bandwidth Summary:{NC}")
    print(f"  {'BW (Mbps)':<12} {'Cases':>6} {'Pass':>6} {'Avg TP':>10} {'Baseline':>10} {'Efficiency':>11}")
    print(f"  {'-'*12} {'-'*6} {'-'*6} {'-'*10} {'-'*10} {'-'*11}")

    for bw in BANDWIDTHS_MBPS:
        bw_results = [r for r in completed if abs(r.get("bw_mbps", 0) - bw) < 0.0001]
        if not bw_results:
            continue
        bw_pass = [r for r in bw_results if r.get("avg_throughput_mbps", 0) > 0]
        avg_tp = statistics.mean([r["avg_throughput_mbps"] for r in bw_pass]) if bw_pass else 0
        bl_tp = get_baseline_throughput(bw)
        eff = avg_tp / bl_tp * 100 if bl_tp > 0 and avg_tp > 0 else 0
        bw_str = f"{bw:.4f}".rstrip('0').rstrip('.')
        print(f"  {bw_str+' Mbps':<12} {len(bw_results):>6} {len(bw_pass):>6} "
              f"{avg_tp:>10.4f} {bl_tp:>10.2f} {eff:>10.1f}%")

    # Per-RTT summary
    print(f"\n{BOLD}Per-RTT Summary:{NC}")
    print(f"  {'RTT (ms)':<10} {'Cases':>6} {'Pass':>6} {'Avg TP':>10} {'Avg Eff':>10}")
    print(f"  {'-'*10} {'-'*6} {'-'*6} {'-'*10} {'-'*10}")
    for rtt in RTT_MS_VALUES:
        rtt_results = [r for r in completed if r.get("rtt_ms") == rtt]
        if not rtt_results:
            continue
        rtt_pass = [r for r in rtt_results if r.get("avg_throughput_mbps", 0) > 0]
        avg_tp = statistics.mean([r["avg_throughput_mbps"] for r in rtt_pass]) if rtt_pass else 0
        avg_eff = statistics.mean([r.get("efficiency_vs_baseline_pct", 0) for r in rtt_pass]) if rtt_pass else 0
        print(f"  {rtt:<10} {len(rtt_results):>6} {len(rtt_pass):>6} {avg_tp:>10.4f} {avg_eff:>9.1f}%")

    # Per-Loss summary
    print(f"\n{BOLD}Per-Loss Summary:{NC}")
    print(f"  {'Loss (%)':<10} {'Cases':>6} {'Pass':>6} {'Avg TP':>10} {'Avg Eff':>10}")
    print(f"  {'-'*10} {'-'*6} {'-'*6} {'-'*10} {'-'*10}")
    for loss in LOSS_PCT_VALUES:
        loss_results = [r for r in completed if abs(r.get("loss_pct", 0) - loss) < 0.001]
        if not loss_results:
            continue
        loss_pass = [r for r in loss_results if r.get("avg_throughput_mbps", 0) > 0]
        avg_tp = statistics.mean([r["avg_throughput_mbps"] for r in loss_pass]) if loss_pass else 0
        avg_eff = statistics.mean([r.get("efficiency_vs_baseline_pct", 0) for r in loss_pass]) if loss_pass else 0
        print(f"  {loss:<10} {len(loss_results):>6} {len(loss_pass):>6} {avg_tp:>10.4f} {avg_eff:>9.1f}%")

    # Detailed results table
    print(f"\n{BOLD}Detailed Results (sorted by bandwidth, then RTT, then loss):{NC}")
    hdr = (f"  {'BW':>8} {'RTT':>5} {'Loss':>6} "
           f"{'TP(Mbps)':>10} {'±Stdev':>8} {'Nom%':>6} {'Baseline':>9} {'Eff%':>7} {'Trials':>8}")
    print(hdr)
    print(f"  {'-'*8} {'-'*5} {'-'*6} {'-'*10} {'-'*8} {'-'*6} {'-'*9} {'-'*7} {'-'*8}")

    # Sort results by (bw, rtt, loss)
    sorted_results = sorted(completed, key=lambda r: (
        r.get("bw_mbps", 0), r.get("rtt_ms", 0), r.get("loss_pct", 0)))

    for r in sorted_results:
        avg_tp = r.get("avg_throughput_mbps", 0)
        stdev = r.get("stdev_throughput_mbps", 0)
        bl_tp = r.get("baseline_mbps", 0)
        eff = r.get("efficiency_vs_baseline_pct", 0)
        nominal = r.get("nominal_ratio_pct", 0)
        n_ok = sum(1 for t in r.get("trials", []) if t.get("success"))
        n_total = len(r.get("trials", []))

        # Color code by nominal ratio
        if nominal >= 90:
            color = GREEN
        elif nominal >= 70:
            color = YELLOW
        else:
            color = RED

        bw_str = f"{r['bw_mbps']:.4f}".rstrip('0').rstrip('.')
        print(f"  {bw_str:>8} {r['rtt_ms']:>5} {r['loss_pct']:>6} "
              f"{avg_tp:>10.4f} {stdev:>8.4f} {color}{nominal:>5.1f}%{NC} "
              f"{bl_tp:>9.2f} {eff:>6.1f}% {n_ok:>4}/{n_total:<3}")

    print(f"\n{GREEN}Results saved to: {RESULTS_FILE}{NC}")


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------
def main():
    parser = argparse.ArgumentParser(
        description="Comprehensive e2e TCP gateway performance test",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="""
Examples:
  sudo ./e2e_comprehensive_test.py                     # Full matrix
  sudo ./e2e_comprehensive_test.py --bw 100 --rtt 300  # Single case
  sudo ./e2e_comprehensive_test.py --bw 100            # One BW, all RTT×loss
  sudo ./e2e_comprehensive_test.py --resume             # Resume interrupted run
  sudo ./e2e_comprehensive_test.py --dry-run            # Print plan
  sudo ./e2e_comprehensive_test.py --no-low-bw          # Skip <1Mbps
  sudo ./e2e_comprehensive_test.py --report-only        # Print report from saved file
        """,
    )
    parser.add_argument("--bw", type=float, nargs="+", default=None,
                        help="Bandwidth(s) in Mbps (default: all 15)")
    parser.add_argument("--rtt", type=int, nargs="+", default=None,
                        help="RTT delay(s) in ms (default: all 5)")
    parser.add_argument("--loss", type=float, nargs="+", default=None,
                        help="Loss rate(s) in %% (default: all 6)")
    parser.add_argument("--jitter", type=int, default=0,
                        help="Jitter in ms (default: 0)")
    parser.add_argument("--duration", type=int, default=DEFAULT_DURATION,
                        help=f"iperf3 duration per trial in seconds (default: {DEFAULT_DURATION})")
    parser.add_argument("--trials", type=int, default=DEFAULT_TRIALS,
                        help=f"Number of trials per case (default: {DEFAULT_TRIALS})")
    parser.add_argument("--cc", type=str, default="bbr",
                        help="Congestion control algorithm (default: bbr)")
    parser.add_argument("--pacing-burst", type=int, default=None,
                        help="Pacing burst in bytes (default: gateway default, 128KB)")
    parser.add_argument("--resume", action="store_true",
                        help="Resume from previous interrupted run")
    parser.add_argument("--dry-run", action="store_true",
                        help="Print test plan without running")
    parser.add_argument("--report-only", action="store_true",
                        help="Print report from saved results and exit")
    parser.add_argument("--no-low-bw", action="store_true",
                        help="Skip bandwidths < 1 Mbps (known problematic)")
    args = parser.parse_args()

    # Report-only mode (no root needed)
    if args.report_only:
        data = load_previous_results()
        if data:
            print_final_report(data)
        else:
            err(f"No results file found at {RESULTS_FILE}")
        return 1 if not data else 0

    # Build filter lists
    bw_list = args.bw if args.bw else list(BANDWIDTHS_MBPS)
    rtt_list = args.rtt if args.rtt else list(RTT_MS_VALUES)
    loss_list = args.loss if args.loss else list(LOSS_PCT_VALUES)

    if args.no_low_bw:
        bw_list = [b for b in bw_list if b >= 1.0]

    total_cases = len(bw_list) * len(rtt_list) * len(loss_list)
    total_time_h = total_cases * args.trials * args.duration / 3600.0

    # Dry-run: print plan (no root needed)
    if args.dry_run:
        header("Test Plan (dry-run)")
        print(f"  Bandwidths: {bw_list}")
        print(f"  RTTs:       {rtt_list}")
        print(f"  Loss rates: {loss_list}")
        print(f"  Jitter:     {args.jitter} ms")
        print(f"  Duration:   {args.duration}s per trial")
        print(f"  Trials:     {args.trials} per case")
        print(f"  CC algo:    {args.cc}")
        print(f"  Total cases: {total_cases}")
        print(f"  Est. time:   {total_time_h:.1f} hours ({total_time_h/24:.1f} days)")
        print()
        print("  Test matrix:")
        for bw in bw_list:
            bw_str = f"{bw:.4f}".rstrip('0').rstrip('.')
            bl = load_baseline(bw)
            bl_tp = f"{bl['avg_mbps']:.2f}" if bl else "N/A"
            print(f"    BW={bw_str} Mbps (baseline={bl_tp} Mbps): "
                  f"{len(rtt_list)} RTTs × {len(loss_list)} losses = "
                  f"{len(rtt_list)*len(loss_list)} cases")
        return 0

    # Check root for actual test runs
    if os.geteuid() != 0:
        err("Must run as root (need network namespaces, tc, etc.)")
        return 1

    # Validate baseline availability (after dry-run check)
    missing_baselines = []
    for bw in bw_list:
        bl = load_baseline(bw)
        if not bl:
            missing_baselines.append(bw)
            warn(f"No baseline found for {bw} Mbps")
        elif bl.get("avg_mbps", 0) <= 0:
            warn(f"Baseline for {bw} Mbps has avg_mbps=0 (unreliable)")

    # Load previous results if resuming
    resume_data = None
    if args.resume:
        resume_data = load_previous_results()
        if resume_data:
            done = sum(1 for r in resume_data.get("results", []) if r.get("completed"))
            info(f"Resuming: {done} cases already completed")
        else:
            warn("No previous results found — starting fresh")

    # Run tests
    runner = E2ERunner(
        duration=args.duration,
        trials=args.trials,
        cc_algo=args.cc,
        pacing_burst=args.pacing_burst,
    )

    try:
        results_data = runner.run_matrix(bw_list, rtt_list, loss_list, resume_data)
    except KeyboardInterrupt:
        warn("Interrupted by user. Progress saved to {RESULTS_FILE}")
        results_data = load_previous_results()

    # Print final report
    if results_data:
        print_final_report(results_data)

    return 0


if __name__ == "__main__":
    sys.exit(main())

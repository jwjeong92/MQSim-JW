#!/usr/bin/env python3
"""
plot_rber_throughput.py

Visualises IFP token throughput degradation as RBER increases, together with
the theoretical per-page ECC failure probability.

Key insight:
  With ECC_Use_Binomial=true, each codeword's error count is independently
  sampled from Binomial(cw_bits, RBER).  A page needs at least one retry if
  ANY of its num_cw codewords has more than cap errors:

    P(page retry) = 1 - P(X ≤ cap)^num_cw,  X ~ Binom(cw_bits, RBER)

  This is a steep sigmoid centred around RBER ≈ cap/cw_bits (the deterministic
  threshold), but it rises significantly *before* that threshold due to the
  binomial variance.  E.g. at RBER=0.004 (below det. threshold of 0.00488),
  already ~77% of pages fail their first ECC decode.

Usage:
    python3 tools/analysis/plot_rber_throughput.py [results.csv] [output.png]

    results.csv  produced by tools/automation/run_rber_sweep.sh
                 (default: results/rber_sweep/results.csv)
    output.png   (default: results/rber_sweep/throughput_vs_read_count.png)
"""

import sys
import os
import csv
import math
import numpy as np
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

# ─── ECC / RBER model parameters (must match ssdconfig_ifp.xml + FTL.cpp) ───
ONCHIP_CAP       = 40          # on-chip correction capability (bits/codeword)
CW_BYTES         = 1024        # on-chip codeword size in bytes
CW_BITS          = CW_BYTES * 8  # = 8192
PAGE_BYTES       = 16384       # Flash_Parameter_Set::Page_Capacity
NUM_CW           = PAGE_BYTES // CW_BYTES  # = 16 codewords per page
REDUCTION_RATE   = 0.5
MAX_RETRIES      = 3
RETRY_LAT_NS     = 50_000      # IFP_ECC_Retry_Latency (ns)
DECODE_LAT_NS    = 1_000       # IFP_ECC_Decode_Latency (ns)
GEMV_LAT_NS      = 5_000       # Controller_GEMV_Latency (ns)

# Power-law RBER model coefficients (FTL.cpp)
EPSILON = 1.48e-3
ALPHA   = 3.90e-10;  K_EXP = 2.05
GAMMA   = 3.73e-9;   P_EXP = 0.33;  Q_EXP = 1.71

# Reference PE count for read-count mapping
REF_PE  = 100

# Deterministic threshold (for annotation)
DET_THRESHOLD = ONCHIP_CAP / CW_BITS  # ≈ 0.00488


# ─── Statistical helpers ─────────────────────────────────────────────────────

def binom_cdf(n: int, p: float, k: int) -> float:
    """P(X ≤ k) for X ~ Binomial(n, p) via normal approximation."""
    if p <= 0.0:
        return 1.0
    if p >= 1.0:
        return 0.0 if k < n else 1.0
    mu = n * p
    sigma = math.sqrt(n * p * (1.0 - p))
    if sigma < 1e-12:
        return 1.0 if mu <= k else 0.0
    z = (k + 0.5 - mu) / sigma
    return 0.5 * math.erfc(-z / math.sqrt(2.0))


def p_cw_fail(rber: float) -> float:
    """P(single codeword has > cap errors)."""
    return 1.0 - binom_cdf(CW_BITS, rber, ONCHIP_CAP)


def p_page_fail(rber: float) -> float:
    """P(page needs ≥1 retry) = 1 - P(all codewords pass)."""
    return 1.0 - (1.0 - p_cw_fail(rber)) ** NUM_CW


def expected_retry_prob(rber: float) -> dict:
    """
    P(0 retries), P(1 retry), ..., P(fallback) for a page.
    Each zone boundary is cap * 2^k because after k retries at reduction_rate=0.5
    we need initial_errors * 0.5^k ≤ cap → initial_errors ≤ cap * 2^k.
    """
    caps_k = [ONCHIP_CAP * (2 ** k) for k in range(MAX_RETRIES + 1)]
    # P(max_errors ≤ m) = CDF(m)^NUM_CW
    p_le = [binom_cdf(CW_BITS, rber, m) ** NUM_CW for m in caps_k]
    probs = {}
    probs[0] = p_le[0]
    for k in range(1, MAX_RETRIES + 1):
        probs[k] = p_le[k] - p_le[k - 1]
    probs["fallback"] = 1.0 - p_le[MAX_RETRIES]
    return probs


def expected_ecc_latency_ns(rber: float) -> float:
    """Expected ECC overhead per page (ns) under the stochastic model."""
    p = expected_retry_prob(rber)
    lat = 0.0
    for k in range(1, MAX_RETRIES + 1):
        lat += p[k] * k * RETRY_LAT_NS
    lat += p["fallback"] * (MAX_RETRIES * RETRY_LAT_NS + DECODE_LAT_NS + GEMV_LAT_NS)
    return lat


# ─── RBER → effective read count ─────────────────────────────────────────────

def rber_to_reads(rber: float, pe: int = REF_PE) -> float:
    """Inverse power-law: reads that produce RBER at given PE, retention=0."""
    rber_base = EPSILON + ALPHA * (pe ** K_EXP)
    rd = rber - rber_base
    if rd <= 0.0:
        return 0.0
    coeff = GAMMA * (pe ** P_EXP)
    return (rd / coeff) ** (1.0 / Q_EXP)


# ─── CSV loading ─────────────────────────────────────────────────────────────

def load_csv(path: str) -> list:
    rows = []
    with open(path) as f:
        reader = csv.DictReader(f)
        for row in reader:
            try:
                rber = float(row["rber"])
                tpt  = float(row["token_throughput_tps"]) \
                       if row.get("token_throughput_tps", "N/A") not in ("N/A", "") else None
                lat  = float(row["avg_token_latency_ms"]) \
                       if row.get("avg_token_latency_ms", "N/A") not in ("N/A", "") else None
                fb_raw = row.get("total_ifp_fallbacks", "0")
                fb  = int(fb_raw) if fb_raw not in ("N/A", "", None) else 0
                ret_raw = row.get("total_ecc_retries", "0")
                ret = int(ret_raw) if ret_raw not in ("N/A", "", None) else 0
            except (ValueError, KeyError):
                continue
            rows.append(dict(rber=rber, tpt=tpt, lat=lat,
                             fallbacks=fb, retries=ret))
    return sorted(rows, key=lambda r: r["rber"])


# ─── Main plot ───────────────────────────────────────────────────────────────

def plot(rows: list, out_path: str):
    valid = [r for r in rows if r["tpt"] is not None]
    if not valid:
        print("ERROR: No valid token throughput values in CSV.")
        print("  Did the simulations complete? Check results/rber_sweep/log_*.txt")
        return

    # Measured data
    rber_m   = [r["rber"] for r in valid]
    tpt_m    = [r["tpt"]  for r in valid]
    reads_m  = [rber_to_reads(r) for r in rber_m]
    baseline = max(tpt_m)

    # Theoretical curves (dense)
    rber_th = np.linspace(1e-4, max(rber_m) * 1.02, 300)
    p_fail_th   = [p_page_fail(r) for r in rber_th]
    e_lat_th    = [expected_ecc_latency_ns(r) for r in rber_th]
    reads_th    = [rber_to_reads(r) for r in rber_th]

    # Predicted throughput: tpt = 1 / (T0 + N_pages × E[ecc_lat per page])
    # where T0 = per-token baseline latency, N_pages = pages per token replay.
    #
    # N_pages is derived from simulation: pick the data point with the largest
    # ECC overhead (lowest tpt), solve:
    #   N_pages = (1/tpt_ref - T0_s) / (E[ecc_lat_ref] / 1e9)
    T0_s = 1.0 / baseline          # per-token baseline latency (seconds)
    # Find calibration point: the simulated point with maximum ECC overhead
    cal = min(valid, key=lambda r: r["tpt"])
    e_lat_cal = expected_ecc_latency_ns(cal["rber"])
    if e_lat_cal > 0 and cal["tpt"] < baseline:
        n_pages = (1.0 / cal["tpt"] - T0_s) / (e_lat_cal / 1e9)
    else:
        n_pages = 1.0  # degenerate fallback (should not happen)
    tpt_pred = [1.0 / (T0_s + n_pages * e / 1e9) if (T0_s + n_pages * e / 1e9) > 0
                else 0.0 for e in e_lat_th]

    fig, axes = plt.subplots(1, 2, figsize=(14, 5))
    fig.suptitle(
        "IFP Token Throughput vs. RBER  |  LLaMA-7B, ECC_Use_Binomial=true\n"
        f"On-chip ECC: cap={ONCHIP_CAP}b/{CW_BYTES}B codeword × {NUM_CW} codewords/page, "
        f"max_retries={MAX_RETRIES}, reduction={REDUCTION_RATE}, "
        f"N_pages/token≈{n_pages:.0f} (calibrated)",
        fontsize=11, fontweight="bold"
    )

    # ── Panel A: Throughput + P(page fail) vs RBER ───────────────────────────
    ax = axes[0]
    ax2 = ax.twinx()

    # P(page fail) theoretical curve on right y-axis
    ax2.plot(rber_th, [p * 100 for p in p_fail_th],
             color="tomato", linewidth=1.5, linestyle="--", label="P(page needs retry) [theory]")
    ax2.set_ylabel("P(page needs ≥1 ECC retry)  [%]", color="tomato", fontsize=10)
    ax2.tick_params(axis="y", labelcolor="tomato")
    ax2.set_ylim(0, 110)

    # Predicted throughput curve
    ax.plot(rber_th, tpt_pred, color="steelblue", linewidth=1.5,
            linestyle=":", alpha=0.7, label="Predicted throughput [theory]")
    # Measured throughput
    ax.scatter(rber_m, tpt_m, color="navy", s=60, zorder=4, label="Simulated throughput")
    ax.plot(rber_m, tpt_m, color="navy", linewidth=1.2, zorder=3)

    # Deterministic threshold annotation
    ax.axvline(DET_THRESHOLD, color="gray", linewidth=1.2, linestyle="--",
               label=f"Det. threshold = {DET_THRESHOLD:.5f}")

    # Annotate stochastic onset (~1% failure)
    rber_1pct = 0.003
    ax.axvline(rber_1pct, color="orange", linewidth=1.0, linestyle=":",
               label=f"Stochastic onset ≈ {rber_1pct}  (~1% pages fail)")

    ax.set_xlabel("RBER (Raw Bit Error Rate)", fontsize=10)
    ax.set_ylabel("Token Throughput (tokens/sec)", fontsize=10, color="navy")
    ax.tick_params(axis="y", labelcolor="navy")
    ax.set_title("(a) Throughput & Page-Fail Probability vs RBER", fontsize=10)
    ax.set_xlim(left=0, right=max(rber_m) * 1.02)
    ax.set_ylim(bottom=0)

    # Unified legend
    lines1, labs1 = ax.get_legend_handles_labels()
    lines2, labs2 = ax2.get_legend_handles_labels()
    ax.legend(lines1 + lines2, labs1 + labs2, fontsize=8, loc="upper right")
    ax.grid(True, alpha=0.25)

    # ── Panel B: Throughput vs effective read count @ PE=100 ─────────────────
    ax3 = axes[1]
    ax4 = ax3.twinx()

    ax4.plot(reads_th, [p * 100 for p in p_fail_th],
             color="tomato", linewidth=1.5, linestyle="--")
    ax4.set_ylabel("P(page needs ≥1 ECC retry)  [%]", color="tomato", fontsize=10)
    ax4.tick_params(axis="y", labelcolor="tomato")
    ax4.set_ylim(0, 110)

    ax3.plot(reads_th, tpt_pred, color="steelblue", linewidth=1.5,
             linestyle=":", alpha=0.7)
    valid_reads = [(reads_m[i], tpt_m[i]) for i in range(len(rber_m)) if reads_m[i] > 0]
    if valid_reads:
        rx, ry = zip(*valid_reads)
        ax3.scatter(rx, ry, color="navy", s=60, zorder=4)
        ax3.plot(rx, ry, color="navy", linewidth=1.2, zorder=3)

    reads_det = rber_to_reads(DET_THRESHOLD)
    reads_1pct = rber_to_reads(rber_1pct)
    ax3.axvline(reads_det, color="gray", linewidth=1.2, linestyle="--",
                label=f"Det. threshold ≈ {reads_det:.0f} reads")
    ax3.axvline(reads_1pct, color="orange", linewidth=1.0, linestyle=":",
                label=f"Stochastic onset ≈ {reads_1pct:.0f} reads")

    ax3.set_xlabel(f"Effective Reads / Page  (PE={REF_PE}, retention=0)", fontsize=10)
    ax3.set_ylabel("Token Throughput (tokens/sec)", fontsize=10, color="navy")
    ax3.tick_params(axis="y", labelcolor="navy")
    ax3.set_title("(b) Throughput vs Effective Read Count  (RBER inverse-mapped)", fontsize=10)
    ax3.set_xlim(left=0)
    ax3.set_ylim(bottom=0)
    ax3.legend(fontsize=8, loc="upper right")
    ax3.grid(True, alpha=0.25)

    plt.tight_layout()
    plt.savefig(out_path, dpi=150, bbox_inches="tight")
    print(f"Figure saved: {out_path}")

    # ── Summary table ─────────────────────────────────────────────────────────
    print()
    print(f"{'RBER':>8} {'Reads(PE=100)':>14} {'P(fail)':>9} "
          f"{'Tput(tps)':>12} {'Rel.%':>7} {'Fallbacks':>10}")
    print("-" * 66)
    for r in valid:
        reads = rber_to_reads(r["rber"])
        pf    = p_page_fail(r["rber"])
        rel   = r["tpt"] / baseline * 100
        print(f"{r['rber']:>8.4f} {reads:>14.0f} {pf:>8.1%} "
              f"{r['tpt']:>12.2f} {rel:>6.1f}% {r['fallbacks']:>10}")


def main():
    csv_path = sys.argv[1] if len(sys.argv) > 1 else "results/rber_sweep/results.csv"
    out_path = sys.argv[2] if len(sys.argv) > 2 else \
        os.path.join(os.path.dirname(csv_path), "throughput_vs_read_count.png")

    if not os.path.exists(csv_path):
        print(f"ERROR: CSV not found: {csv_path}")
        print("  Run first:  tools/automation/run_rber_sweep.sh")
        sys.exit(1)

    rows = load_csv(csv_path)
    print(f"Loaded {len(rows)} rows from {csv_path}")

    # Print theoretical summary
    print()
    print(f"Theoretical P(page retry) — Binomial(n={CW_BITS}, cap={ONCHIP_CAP}), "
          f"num_cw={NUM_CW}:")
    print(f"  {'RBER':>8}  {'P(cw>cap)':>12}  {'P(page fail)':>14}  {'E[ECC lat ns]':>14}")
    for rber in [0.001, 0.002, 0.003, 0.0035, 0.004, 0.0045, 0.005, 0.006, 0.010, 0.020]:
        pc = p_cw_fail(rber)
        pp = p_page_fail(rber)
        el = expected_ecc_latency_ns(rber)
        print(f"  {rber:>8.4f}  {pc:>12.6f}  {pp:>14.4%}  {el:>14.0f}")
    print(f"  Det. threshold = {ONCHIP_CAP}/{CW_BITS} = {DET_THRESHOLD:.5f}")
    reads_thresh = rber_to_reads(DET_THRESHOLD)
    print(f"  @ PE={REF_PE}: threshold ≈ {reads_thresh:.0f} reads/page")
    print()

    plot(rows, out_path)


if __name__ == "__main__":
    main()

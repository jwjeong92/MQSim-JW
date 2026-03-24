#!/bin/bash
# run_rber_sweep.sh
#
# Demonstrates that IFP token throughput decreases as RBER exceeds the ECC
# correction threshold (i.e., as per-page read count increases).
#
# Method:
#   Sweep ECC_Fixed_RBER across values that span 4 retry zones:
#     Zone 0: RBER ≤ cap/cw_bits          → 0 retries  (baseline throughput)
#     Zone 1: cap/cw_bits  < RBER ≤ 2×    → 1 ECC retry (+50 μs/page)
#     Zone 2: 2× cap/cw_bits < RBER ≤ 4× → 2 ECC retries (+100 μs/page)
#     Zone 3: 4× cap/cw_bits < RBER ≤ 8× → 3 retries (+150 μs/page)
#     Fallback: RBER > 8× cap/cw_bits     → on-chip exhausted, off-chip fallback
#
#   For each RBER, a temporary device config is generated with:
#     IFP_Enabled=true, ECC_Use_Binomial=false (deterministic), ECC_Fixed_RBER=<value>
#
#   Results are written to: results/rber_sweep/results.csv
#
# Usage:
#   cd /path/to/MQSim-JW
#   make -j$(nproc)
#   tools/automation/run_rber_sweep.sh
#
# Options:
#   -d DEVICE_CFG   Base device config (default: configs/device/ssdconfig_ifp.xml)
#   -w WORKLOAD     Workload config    (default: configs/workload/ifp_rber_experiment.xml)
#   -o OUTPUT_DIR   Output directory   (default: results/rber_sweep)
#   -h              Show this help
#
set -euo pipefail

PROJ_DIR="$(cd "$(dirname "$0")/../.." && pwd)"
BASE_DEVICE_CFG="$PROJ_DIR/configs/device/ssdconfig_ifp.xml"
WORKLOAD_CFG="$PROJ_DIR/configs/workload/ifp_rber_experiment.xml"
OUTPUT_DIR="$PROJ_DIR/results/rber_sweep"
MQSIM="$PROJ_DIR/mqsim"

while [[ $# -gt 0 ]]; do
    case "$1" in
        -d) BASE_DEVICE_CFG="$2"; shift 2 ;;
        -w) WORKLOAD_CFG="$2"; shift 2 ;;
        -o) OUTPUT_DIR="$2"; shift 2 ;;
        -h) sed -n '2,28p' "$0"; exit 0 ;;
        *)  echo "Unknown option: $1"; exit 1 ;;
    esac
done

# ─── ECC / RBER parameters (must match ssdconfig_ifp.xml) ───────────────────
# on-chip: cap=40, cw_bytes=1024 → cw_bits=8192, num_cw_per_page=16
#
# With ECC_Use_Binomial=true the failure rate per page is:
#   P(page retry) = 1 - P(X ≤ cap)^num_cw,  X ~ Binomial(cw_bits, RBER)
#
# This is a steep sigmoid — NOT a step function at cap/cw_bits.
# Stochastic failures begin well before the deterministic threshold:
#   RBER=0.003: ~1%  of pages fail  (det. threshold = 40/8192 ≈ 0.00488)
#   RBER=0.004: ~77% of pages fail  (deterministic says 0 retries!)
#   RBER=0.005: ~100% of pages fail
#
# Dense sampling in [0.002, 0.008] captures the full transition region.
RBER_VALUES=(
    0.001 0.0015 0.002 0.0025 0.003 0.0035 0.004 0.0045
    0.005 0.0055 0.006 0.007 0.008 0.009
    0.010 0.013 0.018 0.020 0.025 0.035 0.040 0.050 0.060
)

# ─── Setup ───────────────────────────────────────────────────────────────────
mkdir -p "$OUTPUT_DIR"
TMPDIR_SWEEP="$OUTPUT_DIR/tmp"
mkdir -p "$TMPDIR_SWEEP"

CSV="$OUTPUT_DIR/results.csv"
echo "rber,p_page_fail,token_throughput_tps,avg_token_latency_ms,total_ifp_fallbacks,total_ecc_retries" > "$CSV"

if [[ ! -x "$MQSIM" ]]; then
    echo "ERROR: mqsim binary not found at $MQSIM. Run 'make' first."
    exit 1
fi

echo "=== IFP RBER Sweep Experiment ==="
echo "Base device config : $BASE_DEVICE_CFG"
echo "Workload config    : $WORKLOAD_CFG"
echo "Output directory   : $OUTPUT_DIR"
echo "RBER values        : ${RBER_VALUES[*]}"
echo ""

# ECC threshold for zone labeling (deterministic: round(rber*8192) vs cap=40)
python3 - <<'PYEOF'
import math

def binom_cdf(n, p, k):
    if p <= 0: return 1.0
    if p >= 1: return 0.0 if k < n else 1.0
    mu = n * p; sigma = math.sqrt(n * p * (1 - p))
    if sigma < 1e-12: return 1.0 if mu <= k else 0.0
    return 0.5 * math.erfc(-(k + 0.5 - mu) / (sigma * math.sqrt(2)))

cap = 40; cw = 8192; ncw = 16
thresh_det = cap / cw
print(f"On-chip ECC: cap={cap}b, cw={cw}b ({cw//8}B), ncw={ncw}/page")
print(f"  Deterministic threshold = {thresh_det:.5f}  (round(RBER*{cw}) > {cap})")
print(f"  Stochastic P(page fails first-pass) = 1 - CDF({cap}; {cw}, RBER)^{ncw}")
print()
print(f"  {'RBER':>8}  {'P(cw>cap)':>12}  {'P(page fail)':>14}")
for rber in [0.002, 0.003, 0.0035, 0.004, 0.0045, 0.005, 0.006]:
    pc = 1 - binom_cdf(cw, rber, cap)
    pp = 1 - (1 - pc)**ncw
    print(f"  {rber:>8.4f}  {pc:>12.6f}  {pp:>14.4%}")
print()
print("  → Failures begin well below the deterministic threshold (RBER~0.003)")
PYEOF
echo ""

# ─── Helper: compute P(page fails first-pass) for zone label ──────────────────
p_page_fail() {
    local rber=$1
    python3 -c "
import math
def binom_cdf(n, p, k):
    if p <= 0: return 1.0
    if p >= 1: return 0.0 if k < n else 1.0
    mu = n*p; sigma = math.sqrt(n*p*(1-p))
    if sigma < 1e-12: return 1.0 if mu <= k else 0.0
    return 0.5 * math.erfc(-(k+0.5-mu)/(sigma*math.sqrt(2)))
rber = float('$rber')
pc = 1 - binom_cdf(8192, rber, 40)
pp = 1 - (1-pc)**16
print(f'{pp:.4f}')
"
}

# ─── Helper: parse XML value ──────────────────────────────────────────────────
xml_val() {
    local tag=$1 file=$2
    grep -oP "<${tag}>\K[^<]+" "$file" 2>/dev/null | head -1 || echo "N/A"
}

# ─── Run sweep ───────────────────────────────────────────────────────────────
total=${#RBER_VALUES[@]}
idx=0
for rber in "${RBER_VALUES[@]}"; do
    idx=$((idx + 1))
    rber_str="${rber//./_}"  # e.g. 0.005 → 0_005 for filenames
    pfail=$(p_page_fail "$rber")

    printf "[%2d/%d] RBER=%-8s (P(page_fail)=%s) ... " "$idx" "$total" "$rber" "$pfail"

    # Generate temp device config with patched ECC/IFP parameters.
    # ECC_Use_Binomial=true: errors per codeword are sampled from
    # Binomial(cw_bits, RBER), so only a fraction of pages need retries
    # (determined by the binomial CDF), not all pages above the threshold.
    TEMP_CFG="$TMPDIR_SWEEP/ssdconfig_rber_${rber_str}.xml"
    sed \
        -e "s|<IFP_Enabled>[^<]*</IFP_Enabled>|<IFP_Enabled>true</IFP_Enabled>|" \
        -e "s|<ECC_Use_Binomial>[^<]*</ECC_Use_Binomial>|<ECC_Use_Binomial>true</ECC_Use_Binomial>|" \
        -e "s|<ECC_Fixed_RBER>[^<]*</ECC_Fixed_RBER>|<ECC_Fixed_RBER>${rber}</ECC_Fixed_RBER>|" \
        -e "s|<ECC_Fixed_Retry_Count>[^<]*</ECC_Fixed_Retry_Count>|<ECC_Fixed_Retry_Count>-1</ECC_Fixed_Retry_Count>|" \
        "$BASE_DEVICE_CFG" > "$TEMP_CFG"

    # Output file for this run
    OUT_FILE="$OUTPUT_DIR/run_rber_${rber_str}.xml"

    # Run simulator (pipe empty string to bypass cin.get() at end of main)
    echo "" | "$MQSIM" -i "$TEMP_CFG" -w "$WORKLOAD_CFG" -o "$OUT_FILE" \
        > "$OUTPUT_DIR/log_${rber_str}.txt" 2>&1

    # Parse results
    tpt=$(xml_val "Token_Throughput_tokens_per_sec" "$OUT_FILE")
    lat=$(xml_val "Avg_Token_Latency_ms" "$OUT_FILE")
    fallbacks=$(xml_val "Total_IFP_Offchip_Fallbacks" "$OUT_FILE")
    retries=$(xml_val "Total_ECC_Retries" "$OUT_FILE")

    echo "throughput=${tpt} tps, fallbacks=${fallbacks}"

    echo "${rber},${pfail},${tpt},${lat},${fallbacks},${retries}" >> "$CSV"
done

# ─── Cleanup temp configs ─────────────────────────────────────────────────────
rm -rf "$TMPDIR_SWEEP"

echo ""
echo "=== Sweep complete ==="
echo "Results: $CSV"
echo ""
echo "Run the analysis script:"
echo "  python3 tools/analysis/plot_rber_throughput.py $CSV"

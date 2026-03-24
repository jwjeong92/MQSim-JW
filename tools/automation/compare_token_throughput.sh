#!/bin/bash
#
# compare_token_throughput.sh
#
# Compares token generation throughput between two LLM inference offloading strategies:
#   1. Weight-only offload (normal SSD reads, host does GEMV)
#   2. Weight+compute offload (IFP GEMV, dot-product done in-flash)
#
# Assumes no ECC errors or retry impacts (fresh flash, high correction capability).
#
# Usage:
#   ./tools/automation/compare_token_throughput.sh [options]
#
# Options:
#   -m MODEL          Model name: llama7b, llama13b, llama70b, opt6.7b (default: llama7b)
#   -n TOKENS         Number of tokens = Relay_Count (default: 100)
#   -c COMPUTE_US     Host compute time per token in us (default: 1000)
#   -d DEVICE_CONFIG  Base device config XML (default: configs/device/ssdconfig_ifp.xml)
#   -o OUTPUT_DIR     Output directory (default: results/throughput_comparison)
#   -h                Show help
#
set -e

# ─── Defaults ───────────────────────────────────────────────────────────────
MODEL="llama7b"
RELAY_COUNT=100
COMPUTE_TIME_US=1000
PROJ_DIR="$(cd "$(dirname "$0")/../.." && pwd)"
DEVICE_CFG_BASE="$PROJ_DIR/configs/device/ssdconfig_ifp_aif.xml"
OUTPUT_DIR=""

# ─── Parse arguments ────────────────────────────────────────────────────────
while [[ $# -gt 0 ]]; do
    case "$1" in
        -m) MODEL="$2"; shift 2 ;;
        -n) RELAY_COUNT="$2"; shift 2 ;;
        -c) COMPUTE_TIME_US="$2"; shift 2 ;;
        -d) DEVICE_CFG_BASE="$2"; shift 2 ;;
        -o) OUTPUT_DIR="$2"; shift 2 ;;
        -h)
            head -17 "$0" | tail -15
            exit 0 ;;
        *) echo "Unknown option: $1"; exit 1 ;;
    esac
done

if [ -z "$OUTPUT_DIR" ]; then
    OUTPUT_DIR="$PROJ_DIR/results/throughput_comparison"
fi

TRACE_DIR="$PROJ_DIR/traces/llm"

# ─── Extract SSD geometry from device config ──────────────────────────────
extract_xml_val() { grep -oP "<$1>\K[^<]+" "$DEVICE_CFG_BASE"; }
NUM_CHANNELS=$(extract_xml_val Flash_Channel_Count)
NUM_CHIPS=$(extract_xml_val Chip_No_Per_Channel)
NUM_DIES=$(extract_xml_val Die_No_Per_Chip)
NUM_PLANES=$(extract_xml_val Plane_No_Per_Die)

# Build comma-separated ID lists: "0,1,2,...,N-1"
make_id_list() { seq 0 $(($1 - 1)) | paste -sd, -; }
CHANNEL_IDS=$(make_id_list "$NUM_CHANNELS")
CHIP_IDS=$(make_id_list "$NUM_CHIPS")
DIE_IDS=$(make_id_list "$NUM_DIES")
PLANE_IDS=$(make_id_list "$NUM_PLANES")

echo "╔══════════════════════════════════════════════════════════════╗"
echo "║     Token Throughput Comparison: Weight-Only vs IFP GEMV    ║"
echo "╚══════════════════════════════════════════════════════════════╝"
echo ""
echo "  Model:             $MODEL"
echo "  Tokens (replays):  $RELAY_COUNT"
echo "  Host compute gap:  ${COMPUTE_TIME_US} us (weight-only mode)"
echo "  Device config:     $DEVICE_CFG_BASE"
echo "  SSD geometry:      ${NUM_CHANNELS}ch × ${NUM_CHIPS}chip × ${NUM_DIES}die × ${NUM_PLANES}plane"
echo "  Output dir:        $OUTPUT_DIR"
echo ""

# ─── Step 0: Build ──────────────────────────────────────────────────────────
echo ">>> Step 0: Building..."
cd "$PROJ_DIR"
# Clean build required: Makefile lacks header dependency tracking, so
# changing IO_Flow_Base.h (or other headers) can leave stale .o files.
make clean > /dev/null 2>&1
make -j$(nproc) 2>&1 | tail -1
make llm_trace_gen 2>&1 | tail -1
echo "    Build OK"

# ─── Step 1: Generate paired traces ────────────────────────────────────────
echo ""
echo ">>> Step 1: Generating paired traces"
mkdir -p "$TRACE_DIR"

echo "    Weight-only trace (type 1)..."
./llm_trace_gen -m "$MODEL" -t compact -mode weight_only \
    -c "$COMPUTE_TIME_US" -o "$TRACE_DIR/${MODEL}_read.trace" 2>&1 | \
    grep -E "(complete|duration)" | sed 's/^/    /'

echo "    IFP GEMV trace (type 2)..."
./llm_trace_gen -m "$MODEL" -t compact -mode weight_compute \
    -o "$TRACE_DIR/${MODEL}_ifp.trace" 2>&1 | \
    grep -E "(complete|duration)" | sed 's/^/    /'

# Verify type codes
READ_TYPES=$(grep -v '^#' "$TRACE_DIR/${MODEL}_read.trace" | awk '{print $5}' | sort -u | tr '\n' ' ')
IFP_TYPES=$(grep -v '^#' "$TRACE_DIR/${MODEL}_ifp.trace" | awk '{print $5}' | sort -u | tr '\n' ' ')
READ_LINES=$(grep -cv '^#' "$TRACE_DIR/${MODEL}_read.trace" || true)
IFP_LINES=$(grep -cv '^#' "$TRACE_DIR/${MODEL}_ifp.trace" || true)

echo "    Verification:"
echo "      Read trace: ${READ_LINES} requests, type codes: [${READ_TYPES}]"
echo "      IFP trace:  ${IFP_LINES} requests, type codes: [${IFP_TYPES}]"

# ─── Step 2: Create device configs ──────────────────────────────────────────
echo ""
echo ">>> Step 2: Creating device configs"
mkdir -p "$OUTPUT_DIR"

# Weight-only: IFP_Enabled=false (SSD does plain reads)
DEVICE_CFG_READ="$OUTPUT_DIR/ssdconfig_read.xml"
sed 's|<IFP_Enabled>true</IFP_Enabled>|<IFP_Enabled>false</IFP_Enabled>|' \
    "$DEVICE_CFG_BASE" > "$DEVICE_CFG_READ"
echo "    Read config:  $DEVICE_CFG_READ  (IFP_Enabled=false)"

# IFP GEMV: IFP_Enabled=true (SSD does in-flash dot-product)
DEVICE_CFG_IFP="$OUTPUT_DIR/ssdconfig_ifp.xml"
sed 's|<IFP_Enabled>false</IFP_Enabled>|<IFP_Enabled>true</IFP_Enabled>|' \
    "$DEVICE_CFG_BASE" > "$DEVICE_CFG_IFP"
echo "    IFP config:   $DEVICE_CFG_IFP  (IFP_Enabled=true)"

# ─── Step 3: Create workload configs ────────────────────────────────────────
echo ""
echo ">>> Step 3: Creating workload configs"

WORKLOAD_READ="$OUTPUT_DIR/workload_read.xml"
cat > "$WORKLOAD_READ" <<EOF
<?xml version="1.0" encoding="us-ascii"?>
<MQSim_IO_Scenarios>
  <IO_Scenario>
    <IO_Flow_Parameter_Set_Trace_Based>
      <Priority_Class>HIGH</Priority_Class>
      <Device_Level_Data_Caching_Mode>WRITE_CACHE</Device_Level_Data_Caching_Mode>
      <Channel_IDs>${CHANNEL_IDS}</Channel_IDs>
      <Chip_IDs>${CHIP_IDS}</Chip_IDs>
      <Die_IDs>${DIE_IDS}</Die_IDs>
      <Plane_IDs>${PLANE_IDS}</Plane_IDs>
      <Initial_Occupancy_Percentage>70</Initial_Occupancy_Percentage>
      <File_Path>${TRACE_DIR}/${MODEL}_read.trace</File_Path>
      <Percentage_To_Be_Executed>100</Percentage_To_Be_Executed>
      <Relay_Count>${RELAY_COUNT}</Relay_Count>
      <Time_Unit>MICROSECOND</Time_Unit>
    </IO_Flow_Parameter_Set_Trace_Based>
  </IO_Scenario>
</MQSim_IO_Scenarios>
EOF
echo "    Read workload:  $WORKLOAD_READ  (Relay_Count=$RELAY_COUNT)"

WORKLOAD_IFP="$OUTPUT_DIR/workload_ifp.xml"
cat > "$WORKLOAD_IFP" <<EOF
<?xml version="1.0" encoding="us-ascii"?>
<MQSim_IO_Scenarios>
  <IO_Scenario>
    <IO_Flow_Parameter_Set_Trace_Based>
      <Priority_Class>HIGH</Priority_Class>
      <Device_Level_Data_Caching_Mode>WRITE_CACHE</Device_Level_Data_Caching_Mode>
      <Channel_IDs>${CHANNEL_IDS}</Channel_IDs>
      <Chip_IDs>${CHIP_IDS}</Chip_IDs>
      <Die_IDs>${DIE_IDS}</Die_IDs>
      <Plane_IDs>${PLANE_IDS}</Plane_IDs>
      <Initial_Occupancy_Percentage>70</Initial_Occupancy_Percentage>
      <File_Path>${TRACE_DIR}/${MODEL}_ifp.trace</File_Path>
      <Percentage_To_Be_Executed>100</Percentage_To_Be_Executed>
      <Relay_Count>${RELAY_COUNT}</Relay_Count>
      <Time_Unit>MICROSECOND</Time_Unit>
    </IO_Flow_Parameter_Set_Trace_Based>
  </IO_Scenario>
</MQSim_IO_Scenarios>
EOF
echo "    IFP workload:   $WORKLOAD_IFP  (Relay_Count=$RELAY_COUNT)"

# ─── Step 4: Run simulations ────────────────────────────────────────────────
echo ""
echo ">>> Step 4: Running simulations"

OUTPUT_READ="$OUTPUT_DIR/output_read.xml"
OUTPUT_IFP="$OUTPUT_DIR/output_ifp.xml"

echo "    [1/2] Weight-only (normal read)..."
echo "" | "$PROJ_DIR/mqsim" \
    -i "$DEVICE_CFG_READ" \
    -w "$WORKLOAD_READ" \
    -o "$OUTPUT_READ" > "$OUTPUT_DIR/sim_log_read.txt" 2>&1
echo "    Done. Log: $OUTPUT_DIR/sim_log_read.txt"

echo "    [2/2] Weight+compute (IFP GEMV)..."
echo "" | "$PROJ_DIR/mqsim" \
    -i "$DEVICE_CFG_IFP" \
    -w "$WORKLOAD_IFP" \
    -o "$OUTPUT_IFP" > "$OUTPUT_DIR/sim_log_ifp.txt" 2>&1
echo "    Done. Log: $OUTPUT_DIR/sim_log_ifp.txt"

# ─── Step 5: Parse and compare ──────────────────────────────────────────────
echo ""
echo ">>> Step 5: Comparing results"
echo ""

python3 "$PROJ_DIR/tools/analysis/compare_token_throughput.py" \
    "$OUTPUT_READ" "$OUTPUT_IFP" \
    --model "$MODEL" \
    --tokens "$RELAY_COUNT" \
    --compute-us "$COMPUTE_TIME_US"

echo ""
echo "All output files saved to: $OUTPUT_DIR"

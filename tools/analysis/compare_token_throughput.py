#!/usr/bin/env python3
"""
Compare token generation throughput between Weight-Only and IFP GEMV offloading.

Parses two MQSim output XMLs (one per offloading mode) and prints a side-by-side
comparison of SSD-level metrics and derived token throughput.

Usage:
    python3 compare_token_throughput.py <read_output.xml> <ifp_output.xml> [options]

Options:
    --model MODEL       Model name for display (default: unknown)
    --tokens N          Token count for display (default: from XML Replay_Count)
    --compute-us US     Host compute time for display (default: unknown)
"""

import xml.etree.ElementTree as ET
import sys
import argparse


def parse_io_flow(xml_path):
    """Parse Host.IO_Flow element from MQSim output XML."""
    tree = ET.parse(xml_path)
    root = tree.getroot()

    # Find the IO_Flow element (nested under Host_System)
    flow = None
    for elem in root.iter():
        if elem.tag.endswith("IO_Flow"):
            flow = elem
            break

    if flow is None:
        raise ValueError(f"No IO_Flow element found in {xml_path}")

    def get(name, default="0"):
        el = flow.find(name)
        return el.text if el is not None else default

    return {
        # Request counts
        "request_count":        int(get("Request_Count")),
        "read_request_count":   int(get("Read_Request_Count")),
        "write_request_count":  int(get("Write_Request_Count")),
        # Throughput
        "iops":                 float(get("IOPS")),
        "iops_read":            float(get("IOPS_Read")),
        "bandwidth_bytes_s":    float(get("Bandwidth")),
        "bandwidth_read":       float(get("Bandwidth_Read")),
        # Read-phase metrics
        "read_phase_start_ns":  int(get("Read_Phase_Start_Time_ns")),
        "read_phase_end_ns":    int(get("Read_Phase_End_Time_ns")),
        "read_phase_dur_ns":    int(get("Read_Phase_Duration_ns")),
        "bw_read_phase":        float(get("Bandwidth_Read_Phase")),
        "iops_read_phase":      float(get("IOPS_Read_Phase")),
        # Latency (us)
        "avg_resp_us":          float(get("Device_Response_Time")),
        "min_resp_us":          float(get("Min_Device_Response_Time")),
        "max_resp_us":          float(get("Max_Device_Response_Time")),
        "avg_e2e_us":           float(get("End_to_End_Request_Delay")),
        # Token throughput
        "replay_count":         int(get("Replay_Count", "1")),
        "token_tput":           float(get("Token_Throughput_tokens_per_sec", "0")),
        "avg_token_lat_ms":     float(get("Avg_Token_Latency_ms", "0")),
        # IFP-specific (may not exist for normal-read run)
        "ifp_count":            int(get("IFP_GEMV_Request_Count", "0")),
        "ifp_avg_resp_us":      float(get("IFP_GEMV_Avg_Device_Response_Time_us", "0")),
        "ifp_min_resp_us":      float(get("IFP_GEMV_Min_Device_Response_Time_us", "0")),
        "ifp_max_resp_us":      float(get("IFP_GEMV_Max_Device_Response_Time_us", "0")),
        "ifp_avg_e2e_us":       float(get("IFP_GEMV_Avg_End_to_End_Delay_us", "0")),
        "ifp_bytes":            float(get("IFP_GEMV_Bytes_Transferred", "0")),
    }


def fmt_num(val, unit="", decimals=2):
    """Format a number with optional unit."""
    if isinstance(val, int):
        return f"{val:,}{unit}"
    if abs(val) >= 1e9:
        return f"{val/1e9:.{decimals}f}G{unit}"
    if abs(val) >= 1e6:
        return f"{val/1e6:.{decimals}f}M{unit}"
    if abs(val) >= 1e3:
        return f"{val/1e3:.{decimals}f}K{unit}"
    return f"{val:.{decimals}f}{unit}"


def print_row(label, val_read, val_ifp, delta_str=""):
    """Print a comparison row."""
    print(f"  {label:<40} {val_read:>16} {val_ifp:>16} {delta_str:>12}")


def delta_pct(a, b):
    """Percent change from a to b."""
    if a == 0:
        return "N/A"
    pct = (b - a) / a * 100
    sign = "+" if pct >= 0 else ""
    return f"{sign}{pct:.1f}%"


def main():
    parser = argparse.ArgumentParser(description="Compare token throughput: Weight-Only vs IFP GEMV")
    parser.add_argument("read_xml", help="MQSim output XML for weight-only (normal read) run")
    parser.add_argument("ifp_xml", help="MQSim output XML for IFP GEMV run")
    parser.add_argument("--model", default="unknown", help="Model name for display")
    parser.add_argument("--tokens", type=int, default=0, help="Token count override")
    parser.add_argument("--compute-us", type=float, default=0, help="Host compute time (us)")
    args = parser.parse_args()

    r = parse_io_flow(args.read_xml)
    i = parse_io_flow(args.ifp_xml)

    tokens = args.tokens if args.tokens > 0 else r["replay_count"]

    W = 90
    print("=" * W)
    print(f"  Token Generation Throughput Comparison")
    print(f"  Model: {args.model}   Tokens: {tokens}   Host compute gap: {args.compute_us} us")
    print("=" * W)

    hdr = f"  {'Metric':<40} {'Weight-Only':>16} {'IFP GEMV':>16} {'Delta':>12}"
    print(hdr)
    print("-" * W)

    # ── Request counts ──
    print_row("Total requests generated",
              f"{r['request_count']:,}", f"{i['request_count']:,}",
              delta_pct(r['request_count'], i['request_count']))
    print_row("Read requests",
              f"{r['read_request_count']:,}", f"{i['read_request_count']:,}")

    # ── SSD-level throughput ──
    print(f"\n  --- SSD-Level Throughput ---")
    print_row("IOPS (overall)",
              fmt_num(r['iops']), fmt_num(i['iops']),
              delta_pct(r['iops'], i['iops']))
    print_row("IOPS (read-phase only)",
              fmt_num(r['iops_read_phase']), fmt_num(i['iops_read_phase']),
              delta_pct(r['iops_read_phase'], i['iops_read_phase']))
    print_row("Bandwidth read-phase (MB/s)",
              fmt_num(r['bw_read_phase']/1e6), fmt_num(i['bw_read_phase']/1e6),
              delta_pct(r['bw_read_phase'], i['bw_read_phase']))

    # ── Latency ──
    print(f"\n  --- Per-Request Latency (us) ---")
    print_row("Avg device response time",
              fmt_num(r['avg_resp_us']), fmt_num(i['avg_resp_us']),
              delta_pct(r['avg_resp_us'], i['avg_resp_us']))
    print_row("Min device response time",
              fmt_num(r['min_resp_us']), fmt_num(i['min_resp_us']))
    print_row("Max device response time",
              fmt_num(r['max_resp_us']), fmt_num(i['max_resp_us']))
    print_row("Avg end-to-end delay",
              fmt_num(r['avg_e2e_us']), fmt_num(i['avg_e2e_us']),
              delta_pct(r['avg_e2e_us'], i['avg_e2e_us']))

    # ── IFP-specific ──
    if i["ifp_count"] > 0:
        print(f"\n  --- IFP GEMV Metrics (IFP run only) ---")
        print_row("IFP request count",
                  "N/A", f"{i['ifp_count']:,}")
        print_row("IFP avg device response (us)",
                  "N/A", fmt_num(i['ifp_avg_resp_us']))
        print_row("IFP min device response (us)",
                  "N/A", fmt_num(i['ifp_min_resp_us']))
        print_row("IFP max device response (us)",
                  "N/A", fmt_num(i['ifp_max_resp_us']))
        print_row("IFP avg end-to-end delay (us)",
                  "N/A", fmt_num(i['ifp_avg_e2e_us']))

    # ── Read phase duration ──
    print(f"\n  --- Read Phase Timing ---")
    r_dur_ms = r['read_phase_dur_ns'] / 1e6
    i_dur_ms = i['read_phase_dur_ns'] / 1e6
    print_row("Read phase duration (ms)",
              fmt_num(r_dur_ms), fmt_num(i_dur_ms),
              delta_pct(r_dur_ms, i_dur_ms))

    # ── Token throughput (key comparison) ──
    print(f"\n  {'='*86}")
    print(f"  --- TOKEN GENERATION THROUGHPUT ---")
    print_row("Replay count (= tokens)",
              str(r['replay_count']), str(i['replay_count']))

    if r['token_tput'] > 0 and i['token_tput'] > 0:
        print_row("Token throughput (tokens/sec)",
                  fmt_num(r['token_tput']), fmt_num(i['token_tput']),
                  delta_pct(r['token_tput'], i['token_tput']))
        print_row("Avg token latency (ms)",
                  fmt_num(r['avg_token_lat_ms']), fmt_num(i['avg_token_lat_ms']),
                  delta_pct(r['avg_token_lat_ms'], i['avg_token_lat_ms']))

        speedup = i['token_tput'] / r['token_tput']
        print(f"\n  >>> IFP GEMV speedup over weight-only: {speedup:.2f}x")
    elif r['token_tput'] > 0:
        print_row("Token throughput (tokens/sec)",
                  fmt_num(r['token_tput']), "N/A (replay<=1)")
    elif i['token_tput'] > 0:
        print_row("Token throughput (tokens/sec)",
                  "N/A (replay<=1)", fmt_num(i['token_tput']))
    else:
        print("  (Token throughput not available -- set Relay_Count > 1)")

    print(f"  {'='*86}")
    print()


if __name__ == "__main__":
    main()

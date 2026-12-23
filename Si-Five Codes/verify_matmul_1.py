#!/usr/bin/env python3
"""
verify_matmul_1.py — Bit-exact W4A8 GEMM verifier for HiFive Premier P550 (RV64GC).
Computes the exact reference matrix product C = A * B for the periodic W4A8 test
matrices (A in [-127, 127], B in [-8, 7]), checks 32x32-tiled FNV-1a hashes, and
reports wall-clock latency and throughput (GMAC/s, GOPS).
"""
import argparse
import re
import sys
import numpy as np

DEFAULT_CLK_HZ = 24_000_000  # HiFive Premier P550 @ 1.4 GHz
TILE_SZ = 32


def ref_hash_tiled32(N: int) -> int:
    r = np.arange(N, dtype=np.int64)[:, None]
    c = np.arange(N, dtype=np.int64)[None, :]
    A = (((r * 29 + c * 17 + 11) & 127) - ((r * 13 + c * 5 + 3) & 127)).astype(np.int32)

    k = np.arange(N, dtype=np.int64)[:, None]
    B = (((k * 5 - c * 11 + 19) & 15) - 8).astype(np.int32)

    C = A @ B

    h = np.uint32(2166136261)
    prime = np.uint32(16777619)
    for i0 in range(0, N, TILE_SZ):
        for j0 in range(0, N, TILE_SZ):
            tile = C[i0 : min(i0 + TILE_SZ, N), j0 : min(j0 + TILE_SZ, N)].astype(np.uint32).ravel()
            for v in tile:
                h = (h ^ v) * prime
    return int(h)


def parse_log(text: str):
    results = {}
    cur_n = None
    for line in text.splitlines():
        m_hdr = re.search(r"==\s*M=(\d+)\s+K=(\d+)\s+N=(\d+)", line)
        if m_hdr:
            m, k, n = int(m_hdr.group(1)), int(m_hdr.group(2)), int(m_hdr.group(3))
            cur_n = n if (m == k == n) else None
            continue

        m_swar = re.search(r"^\s*swar\s+best\s+([0-9.]+)\s*ms.*HASH=(0x[0-9A-Fa-f]+)", line)
        if m_swar and cur_n is not None:
            results[cur_n] = {"hash": int(m_swar.group(2), 16), "ms": float(m_swar.group(1)), "cyc": None}
            continue

        m_leg = re.search(r"N=(\d+)\s+CYC=(0x[0-9A-Fa-f]+)\s+HASH=(0x[0-9A-Fa-f]+)", line)
        if m_leg:
            n = int(m_leg.group(1))
            results[n] = {"hash": int(m_leg.group(3), 16), "ms": None, "cyc": int(m_leg.group(2), 16)}
    return results


def main():
    ap = argparse.ArgumentParser(description="Verify W4A8 GEMM FNV-1a hashes and throughput.")
    ap.add_argument("sizes", nargs="*", type=int, help="Optional matrix sizes N to print expected hashes for")
    ap.add_argument("--log", type=str, help="Path to benchmark output log file (or '-' for stdin)")
    ap.add_argument("--ghz", type=float, default=DEFAULT_CLK_HZ / 1e9, help="Clock frequency in GHz (default: 1.4)")
    args = ap.parse_args()

    if args.sizes and not args.log:
        for n in args.sizes:
            print(f"N={n:4d} EXPECTED_HASH=0x{ref_hash_tiled32(n):08X}")
        return 0

    if not args.log:
        ap.print_help()
        return 1

    raw = sys.stdin.read() if args.log == "-" else open(args.log).read()
    parsed = parse_log(raw)
    if not parsed:
        print("No benchmark entries found in log.", file=sys.stderr)
        return 1

    clk_hz = args.ghz * 1e9
    print(f"{'N':>5} | {'Status':<6} | {'Got Hash':<10} | {'Exp Hash':<10} | {'Time (ms)':>10} | {'GMAC/s':>8} | {'GOPS':>8}")
    print("-" * 72)

    passed = 0
    for n in sorted(parsed):
        rec = parsed[n]
        exp = ref_hash_tiled32(n)
        ok = rec["hash"] == exp
        if ok:
            passed += 1
        ms = rec["ms"] if rec["ms"] is not None else (rec["cyc"] / clk_hz * 1e3)
        macs = float(n) ** 3
        gmacs = (macs / (ms * 1e-3) * 1e-9) if ms > 0 else 0.0
        gops = 2.0 * gmacs
        print(f"{n:5d} | {'PASS' if ok else 'FAIL':<6} | 0x{rec['hash']:08X} | 0x{exp:08X} | {ms:10.3f} | {gmacs:8.2f} | {gops:8.2f}")

    total = len(parsed)
    print(f"\nVerified {passed}/{total} sizes (clock: {args.ghz:.2f} GHz).")
    return 0 if passed == total else 1


if __name__ == "__main__":
    sys.exit(main())

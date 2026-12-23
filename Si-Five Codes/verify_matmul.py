#!/usr/bin/env python3
import re
import sys
from operator import mul

TILE_SZ = 32
DEFAULT_CLK_HZ = 24_000_000
POW2_SIZES = [1 << p for p in range(1, 11)]

def is_pow2(n: int) -> bool:
    return n >= 2 and (n & (n - 1)) == 0

def compute_expected_hash(N: int, tile: int = TILE_SZ) -> int:
    if not is_pow2(N):
        raise ValueError(f"N={N} is not a power of 2 (2^n)")

    A_rows = [[((r * 29 + c * 17 + 11) & 127) - ((r * 13 + c * 5 + 3) & 127)
               for c in range(N)] for r in range(N)]
    BT = [[((k * 5 - c * 11 + 19) & 15) - 8
           for k in range(N)] for c in range(N)]

    h = 2166136261
    for i0 in range(0, N, tile):
        i_end = min(i0 + tile, N)
        for j0 in range(0, N, tile):
            j_end = min(j0 + tile, N)
            for r in range(i0, i_end):
                ar = A_rows[r]
                for c in range(j0, j_end):
                    v = sum(map(mul, ar, BT[c]))
                    h = ((h ^ (v & 0xFFFFFFFF)) * 16777619) & 0xFFFFFFFF
    return h

def verify_uart_log(lines, clk_hz: int = DEFAULT_CLK_HZ):
    pat_main = re.compile(r"^N=(\d+)\s+CYC=0x([0-9A-Fa-f]+)\s+HASH=0x([0-9A-Fa-f]+)")
    pat_prof = re.compile(
        r"^PROF\s+N=(\d+)\s+LOAD=0x([0-9A-Fa-f]+)\s+KERN=0x([0-9A-Fa-f]+)\s+"
        r"FNV=0x([0-9A-Fa-f]+)\s+LUSE=0x([0-9A-Fa-f]+)\s+MULI=0x([0-9A-Fa-f]+)"
    )

    prof_map = {}
    mul_lines = []
    main_rows = []

    for raw in lines:
        line = raw.strip()
        if "PLL_256MHZ=0" in line:
            clk_hz = 16_000_000
        if line.startswith("MUL_BENCH"):
            mul_lines.append(line)
        mp = pat_prof.match(line)
        if mp:
            prof_map[int(mp.group(1))] = tuple(int(mp.group(i), 16) for i in range(2, 7))
        mm = pat_main.match(line)
        if mm:
            main_rows.append((int(mm.group(1)), int(mm.group(2), 16), int(mm.group(3), 16)))

    if mul_lines:
        print("=== Multiplier Microbenchmark ===")
        for ml in mul_lines:
            print(" ", ml)
        print()

    checked = passed = 0
    print(f"{'N':>4} | {'St':<4} | {'Total Cyc':>13} | {'Tot/M':>6} | {'Krn/M':>6} | {'Load%':>5} | {'Krn%':>5} | {'FNV%':>5} | {'LUse/M':>6} | {'MulI/M':>6} | {'ms':>8}")
    print("-" * 102)

    for N, cyc, got in main_rows:
        if not is_pow2(N):
            continue
        exp = compute_expected_hash(N)
        ok = (got == exp)
        checked += 1
        passed += int(ok)
        macs = N ** 3
        tot_m = cyc / macs
        time_ms = (cyc / clk_hz) * 1000.0
        st = "PASS" if ok else "FAIL"

        if N in prof_map:
            ld, krn, fnv, luse, muli = prof_map[N]
            krn_m = krn / macs
            ld_p = 100.0 * ld / cyc if cyc else 0.0
            krn_p = 100.0 * krn / cyc if cyc else 0.0
            fnv_p = 100.0 * fnv / cyc if cyc else 0.0
            luse_m = luse / macs
            muli_m = muli / macs
            print(f"{N:4d} | {st:<4} | {cyc:13,d} | {tot_m:6.2f} | {krn_m:6.2f} | {ld_p:5.1f} | {krn_p:5.1f} | {fnv_p:5.1f} | {luse_m:6.3f} | {muli_m:6.3f} | {time_ms:8.2f}")
        else:
            print(f"{N:4d} | {st:<4} | {cyc:13,d} | {tot_m:6.2f} | {'-':>6} | {'-':>5} | {'-':>5} | {'-':>5} | {'-':>6} | {'-':>6} | {time_ms:8.2f}")

    if checked == 0:
        print("No 'N=... CYC=0x... HASH=0x...' lines found.")
    else:
        print(f"\nVerified {passed}/{checked} sizes (clock assumed: {clk_hz / 1e6:.0f} MHz).")

if __name__ == "__main__":
    args = sys.argv[1:]
    if not args:
        for n in POW2_SIZES:
            print(f"N={n:4d}  EXPECTED_HASH=0x{compute_expected_hash(n):08X}")
        sys.exit(0)

    if args[0] == "--log":
        if len(args) > 1 and args[1] != "-":
            with open(args[1], "r", encoding="utf-8", errors="ignore") as f:
                verify_uart_log(f.readlines())
        else:
            print("Paste UART lines, then press Ctrl+D:")
            verify_uart_log(sys.stdin.readlines())
    else:
        for tok in args:
            n = int(tok)
            print(f"N={n:4d}  EXPECTED_HASH=0x{compute_expected_hash(n):08X}")

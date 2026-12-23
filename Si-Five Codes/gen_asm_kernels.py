#!/usr/bin/env python3
"""
Generate hand-scheduled, zero-spill RV64GC assembly micro-kernels (uk_asm.inc)
for 4-lane W4A8 SWAR GEMM on SiFive HiFive Premier P550 (EIC7700X).

Signature:
  void uk_asm_RxV(const int8_t* ap, const uint64_t* bp,
                  size_t bstride, int nwin, uint64_t* acc);
"""

WIN = 32
SHAPES = [
    (1, 1), (1, 2), (1, 3), (1, 4),
    (2, 1), (2, 2), (2, 3), (2, 4),
    (3, 1), (3, 2), (3, 3), (3, 4),
    (4, 1), (4, 2), (4, 3),
]

CALLER_POOL = ["a5", "a6", "a7", "t0", "t1", "t2", "t3", "t4", "t5", "t6"]
CALLEE_POOL = ["s0", "s1", "s2", "s3", "s4", "s5", "s6", "s7", "s8", "s9", "s10", "s11"]


def emit_const_bias(reg, tmp):
    return [
        f"    addi {tmp}, zero, 1",
        f"    slli {reg}, {tmp}, 16",
        f"    or   {reg}, {reg}, {tmp}",
        f"    slli {tmp}, {reg}, 32",
        f"    or   {reg}, {reg}, {tmp}",
        f"    slli {reg}, {reg}, 15",
    ]


def emit_const_m16(reg, tmp):
    return [
        f"    lui  {reg}, 16",
        f"    addi {reg}, {reg}, -1",
        f"    slli {tmp}, {reg}, 32",
        f"    or   {reg}, {reg}, {tmp}",
    ]


def gen_kernel(MR, NV):
    name = f"uk_asm_{MR}x{NV}"
    pool = list(CALLER_POOL) + list(CALLEE_POOL)

    def alloc(n):
        assert len(pool) >= n, f"{name}: out of registers"
        regs = pool[:n]
        del pool[:n]
        return regs

    # Fixed ABI regs: a0=ap, a1=bp[0], a3=nwin, a4=acc; a2=bstride (free after prologue)
    bp = ["a1"] + alloc(NV - 1)
    P = [alloc(NV) for _ in range(MR)]

    scratch_pool = ["a2"] + pool
    need_bw, need_a, need_tmp = NV, min(MR, 2), 2
    assert len(scratch_pool) >= need_bw + need_a + need_tmp

    keep_consts = (len(scratch_pool) - (need_bw + need_a + need_tmp)) >= 2
    reg_bias = scratch_pool.pop() if keep_consts else None
    reg_m16 = scratch_pool.pop() if keep_consts else None

    n_a = min(MR, len(scratch_pool) - need_bw - need_tmp)
    bw = scratch_pool[:NV]
    a_regs = scratch_pool[NV : NV + n_a]
    tmps = scratch_pool[NV + n_a : NV + n_a + 2]

    used_all = set(bp) | {r for row in P for r in row} | set(bw) | set(a_regs) | set(tmps)
    if reg_bias:
        used_all.add(reg_bias)
    if reg_m16:
        used_all.add(reg_m16)
    saved = [r for r in CALLEE_POOL if r in used_all]
    frame = ((len(saved) * 8 + 15) // 16) * 16

    L = [
        f"    .globl {name}",
        f"    .type {name}, @function",
        f"    .p2align 2",
        f"{name}:",
        f"    blez a3, .Lret0_{MR}x{NV}",
    ]

    if frame > 0:
        L.append(f"    addi sp, sp, -{frame}")
        for idx, r in enumerate(saved):
            L.append(f"    sd   {r}, {idx * 8}(sp)")

    if NV > 1:
        L.append("    slli a2, a2, 3")
        for v in range(1, NV):
            L.append(f"    add  {bp[v]}, {bp[v - 1]}, a2")

    if keep_consts:
        L.extend(emit_const_bias(reg_bias, tmps[0]))
        L.extend(emit_const_m16(reg_m16, tmps[0]))

    L.append(f".Lwin_{MR}x{NV}:")

    if keep_consts:
        bias_src = reg_bias
    else:
        bias_src = tmps[0]
        L.extend(emit_const_bias(bias_src, tmps[1]))
    for r in range(MR):
        for v in range(NV):
            L.append(f"    mv   {P[r][v]}, {bias_src}")

    # Fully unrolled 32-step k-loop: zero inner branches, zero loop spills
    for kk in range(WIN):
        b_off = kk * 8
        a_base = kk * MR
        for v in range(NV):
            L.append(f"    ld   {bw[v]}, {b_off}({bp[v]})")
        for r in range(n_a):
            L.append(f"    lb   {a_regs[r]}, {a_base + r}(a0)")

        ops = [(r, v) for r in range(MR) for v in range(NV)]
        pending_add = None
        loaded_rows = n_a
        for step_idx, (r, v) in enumerate(ops):
            t = tmps[step_idx & 1]
            ar = a_regs[r % n_a]
            L.append(f"    mul  {t}, {ar}, {bw[v]}")
            if pending_add is not None:
                pr, pv, pt = pending_add
                L.append(f"    add  {P[pr][pv]}, {P[pr][pv]}, {pt}")
            pending_add = (r, v, t)

            if v == NV - 1 and loaded_rows < MR:
                next_r = r + n_a
                if next_r < MR:
                    L.append(f"    lb   {a_regs[next_r % n_a]}, {a_base + next_r}(a0)")
                    loaded_rows += 1

        if pending_add is not None:
            pr, pv, pt = pending_add
            L.append(f"    add  {P[pr][pv]}, {P[pr][pv]}, {pt}")

    L.append(f"    addi a0, a0, {WIN * MR}")
    for v in range(NV):
        L.append(f"    addi {bp[v]}, {bp[v]}, {WIN * 8}")

    ep_scratch = list(dict.fromkeys(list(bw) + list(a_regs) + list(tmps)))
    if keep_consts:
        m16_reg = reg_m16
        e0, e1, e2, e3 = ep_scratch[:4]
    else:
        m16_reg = ep_scratch[0]
        e0, e1, e2, e3 = ep_scratch[1:5]
        L.extend(emit_const_m16(m16_reg, e0))

    for r in range(MR):
        for v in range(NV):
            idx = r * NV + v
            off_e, off_o = idx * 16, idx * 16 + 8
            pr = P[r][v]
            L.append(f"    ld   {e0}, {off_e}(a4)")
            L.append(f"    and  {e1}, {pr}, {m16_reg}")
            L.append(f"    ld   {e2}, {off_o}(a4)")
            L.append(f"    srli {e3}, {pr}, 16")
            L.append(f"    add  {e0}, {e0}, {e1}")
            L.append(f"    and  {e3}, {e3}, {m16_reg}")
            L.append(f"    sd   {e0}, {off_e}(a4)")
            L.append(f"    add  {e2}, {e2}, {e3}")
            L.append(f"    sd   {e2}, {off_o}(a4)")

    L.append("    addi a3, a3, -1")
    L.append(f"    bnez a3, .Lwin_{MR}x{NV}")

    if frame > 0:
        for idx, r in enumerate(saved):
            L.append(f"    ld   {r}, {idx * 8}(sp)")
        L.append(f"    addi sp, sp, {frame}")

    L.append(f".Lret0_{MR}x{NV}:")
    L.append("    ret")
    L.append(f"    .size {name}, .-{name}")
    return "\n".join(L)


def generate(out_path="uk_asm.inc"):
    asm_blocks = [gen_kernel(mr, nv) for (mr, nv) in SHAPES]
    decls = [
        f"void uk_asm_{mr}x{nv}(const int8_t*, const uint64_t*, size_t, int, uint64_t*);"
        for (mr, nv) in SHAPES
    ]

    dispatch_lines = []
    for mr in range(1, 5):
        dispatch_lines.append(f"        case {mr}:")
        dispatch_lines.append("            switch (nv) {")
        for nv in range(1, 5):
            if (mr, nv) in SHAPES:
                dispatch_lines.append(f"                case {nv}: return uk_asm_{mr}x{nv};")
        dispatch_lines.append("                default: return nullptr;")
        dispatch_lines.append("            }")

    lines = [
        "// Auto-generated by gen_asm_kernels.py -- RV64GC hand-scheduled SWAR micro-kernels",
        "#if defined(__riscv) && __riscv_xlen == 64",
        "#define HAVE_ASM_KERNELS 1",
        'extern "C" {',
        *decls,
        "}",
        "",
        '__asm__(',
        '    ".text\\n"',
    ]
    for blk in asm_blocks:
        for ln in blk.splitlines():
            lines.append(f'    "{ln}\\n"')
    lines.extend([
        ');',
        "",
        "static inline UKFn get_uk_asm(int mr, int nv) {",
        "    switch (mr) {",
        *dispatch_lines,
        "        default: return nullptr;",
        "    }",
        "}",
        "#else",
        "static inline UKFn get_uk_asm(int, int) { return nullptr; }",
        "#endif",
        "",
    ])

    with open(out_path, "w") as f:
        f.write("\n".join(lines))
    print("emitted shapes:", ", ".join(f"{mr}x{nv}" for mr, nv in SHAPES))


if __name__ == "__main__":
    generate()

#!/bin/bash
set -e

cd ~/P550_RV64GC_MATMUL
OUTDIR="results_8x4"
mkdir -p "$OUTDIR"

sudo dmesg -n 1

# Always restore to 1.4 GHz on exit or Ctrl+C
restore_1400() {
  echo 1400000 | sudo tee /sys/devices/system/cpu/cpu*/cpufreq/scaling_max_freq >/dev/null 2>&1 || true
  echo performance | sudo tee /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor >/dev/null 2>&1 || true
  echo -n "Restored cur_freq (all cores): "
  cat /sys/devices/system/cpu/cpu*/cpufreq/scaling_cur_freq 2>/dev/null | paste -sd' ' || true
}
trap restore_1400 EXIT

set_freq() {
  local KHZ=$1
  echo userspace | sudo tee /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor >/dev/null
  echo "$KHZ" | sudo tee /sys/devices/system/cpu/cpu*/cpufreq/scaling_min_freq >/dev/null
  echo "$KHZ" | sudo tee /sys/devices/system/cpu/cpu*/cpufreq/scaling_max_freq >/dev/null
  echo "$KHZ" | sudo tee /sys/devices/system/cpu/cpu*/cpufreq/scaling_setspeed >/dev/null
  echo -n "Confirmed cur_freq (all cores): "
  cat /sys/devices/system/cpu/cpu*/cpufreq/scaling_cur_freq | paste -sd' '
}

SIZES=(2 4 8 16 32 64 128 256)        # 8 sizes: 2^1 .. 2^8 (capped at 256)
NUM_TESTS=3
TOTAL_PER_FREQ=$((NUM_TESTS * ${#SIZES[@]} * 4))  # 3 * 8 * 4 = 96 runs

for FREQ_PAIR in "24000 24mhz 0.024" "100000 100mhz 0.100"; do
  read -r KHZ LABEL GHZ <<< "$FREQ_PAIR"
  RUN=0

  echo ""
  echo "================================================================================"
  echo "  LOCKING TO ${LABEL} (${GHZ} GHz) | 3 Tests x 8 Sizes x 4 Cores = ${TOTAL_PER_FREQ} Runs"
  echo "================================================================================"
  set_freq "$KHZ"

  MERGED_CSV="${OUTDIR}/paper_baseline_${LABEL}.csv"
  rm -f "$MERGED_CSV"

  # ----------------------------------------------------------------------------
  # TEST 1/3: PAPER BASELINE (int16, int8, swar_w4a8, bf16_sw, bf16_acc, fp32)
  # ----------------------------------------------------------------------------
  for T in 1 2 3 4; do
    CORES=$(seq -s, 0 $((T-1)))
    for N in "${SIZES[@]}"; do
      RUN=$((RUN + 1))
      printf "\n[%3d/%d] %6s | TEST 1/3 (PAPER-BASELINE) | CORES=%d [pinned: %s] | N=%d\n" \
        "$RUN" "$TOTAL_PER_FREQ" "$LABEL" "$T" "$CORES" "$N"
      echo "--------------------------------------------------------------------------------"
      TMP_CSV="${OUTDIR}/tmp_${LABEL}_${T}c_N${N}.csv"
      taskset -c "$CORES" ./p550_gemm --paper-baseline --sweep "$N" \
        --threads "$T" --reps 3 --ghz "$GHZ" --csv "$TMP_CSV" \
        2>/dev/null | grep -v pac193x | tee -a "${OUTDIR}/test1_paper_${LABEL}.log"

      if [ ! -f "$MERGED_CSV" ]; then
        cat "$TMP_CSV" > "$MERGED_CSV"
      else
        tail -n +2 "$TMP_CSV" >> "$MERGED_CSV"
      fi
      rm -f "$TMP_CSV"
    done
  done

  # ----------------------------------------------------------------------------
  # TEST 2/3: LEGACY BIT-EXACT (SWAR W4A8)
  # ----------------------------------------------------------------------------
  for T in 1 2 3 4; do
    CORES=$(seq -s, 0 $((T-1)))
    for N in "${SIZES[@]}"; do
      RUN=$((RUN + 1))
      printf "\n[%3d/%d] %6s | TEST 2/3 (LEGACY-SWAR)    | CORES=%d [pinned: %s] | N=%d\n" \
        "$RUN" "$TOTAL_PER_FREQ" "$LABEL" "$T" "$CORES" "$N"
      echo "--------------------------------------------------------------------------------"
      taskset -c "$CORES" ./p550_gemm --legacy --sweep "$N" \
        --no-tune --reps 3 --threads "$T" --kernels swar \
        2>/dev/null | grep -v pac193x | tee -a "${OUTDIR}/test2_legacy_${LABEL}.log"
    done
  done

  # ----------------------------------------------------------------------------
  # TEST 3/3: EXTREME LANE-SATURATION (SWAR vs INT8)
  # ----------------------------------------------------------------------------
  for T in 1 2 3 4; do
    CORES=$(seq -s, 0 $((T-1)))
    for N in "${SIZES[@]}"; do
      RUN=$((RUN + 1))
      printf "\n[%3d/%d] %6s | TEST 3/3 (EXTREME-SAT)    | CORES=%d [pinned: %s] | N=%d\n" \
        "$RUN" "$TOTAL_PER_FREQ" "$LABEL" "$T" "$CORES" "$N"
      echo "--------------------------------------------------------------------------------"
      taskset -c "$CORES" ./p550_gemm --extreme --m "$N" --k "$N" --n "$N" \
        --no-tune --reps 3 --threads "$T" --kernels swar,int8 \
        2>/dev/null | grep -v pac193x | tee -a "${OUTDIR}/test3_extreme_${LABEL}.log"
    done
  done
done

echo ""
echo "================================================================================"
echo "  ALL 192 RUNS COMPLETE (96 @ 24 MHz + 96 @ 100 MHz) — Saved in ./${OUTDIR}/"
echo "================================================================================"
ls -lh "$OUTDIR"
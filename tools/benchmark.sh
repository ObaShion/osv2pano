#!/usr/bin/env bash
# Speed matrix for README: converts the same 10 s of one clip with different settings and prints a
# Markdown table. Outputs go to a temporary folder and are deleted.
#
#   tools/benchmark.sh build/osv2pano CLIP.OSV [start_seconds] [duration_seconds]
set -euo pipefail

BIN=${1:?usage: benchmark.sh OSV2PANO_BINARY CLIP.OSV [start] [duration]}
CLIP=${2:?usage: benchmark.sh OSV2PANO_BINARY CLIP.OSV [start] [duration]}
START=${3:-4}
DUR=${4:-10}
OUT=$(mktemp -d)
trap 'rm -rf "$OUT"' EXIT

# label | options
CASES=(
  "6000×3000 59.94p, NVDEC → CUDA → NVENC (default)|"
  "6000×3000 29.97p|--fps 29.97"
  "3840×1920 59.94p|--width 3840"
  "3840×1920 29.97p|--width 3840 --fps 29.97"
  "6000×3000 59.94p, --level none --seam none|--level none --seam none"
  "6000×3000 59.94p, software decode|--hwdec none"
  "6000×3000 59.94p, libx265 (CPU encoder)|--encoder libx265"
  "6000×3000 59.94p, CPU backend|--device cpu"
)

echo "| Setting | Speed [fps] | × real time |"
echo "|---|---:|---:|"
for c in "${CASES[@]}"; do
  label=${c%%|*}
  opts=${c#*|}
  d=$DUR
  # the slow paths get a shorter clip
  [[ "$opts" == *libx265* || "$opts" == *"device cpu"* ]] && d=3
  # shellcheck disable=SC2086
  log=$("$BIN" "$CLIP" --start "$START" --duration "$d" -o "$OUT" --overwrite $opts 2>&1 || true)
  line=$(grep -o 'done: .*' <<<"$log" || echo "")
  if [[ -z "$line" ]]; then
    echo "| $label | failed | |"
    continue
  fi
  fps=$(sed -E 's/.* ([0-9.]+) fps.*/\1/' <<<"$line")
  rt=$(sed -E 's/.*\(([0-9.]+)x realtime\).*/\1/' <<<"$line")
  echo "| $label | $fps | $rt |"
done

# one JPEG still (includes opening the file and the first decode)
t0=$(date +%s.%N)
"$BIN" "$CLIP" --still "$START" -o "$OUT" --overwrite >/dev/null 2>&1
t1=$(date +%s.%N)
awk -v a="$t0" -v b="$t1" 'BEGIN { printf "| `--still` (one 6000×3000 JPEG) | %.1f s per image | |\n", b - a }'

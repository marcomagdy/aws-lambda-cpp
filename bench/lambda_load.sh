#!/usr/bin/env bash
# Invokes a deployed bench function N times, one at a time, with a payload of P bytes.
# usage: bench/lambda_load.sh <function-name> <payload-bytes> <count>
# Then read the numbers with the Logs Insights queries in bench/README.md.
set -euo pipefail
fn=${1:?function name}
bytes=${2:?payload bytes}
count=${3:?count}
dir=$(mktemp -d)
trap 'rm -rf "$dir"' EXIT

# Same shape as the mock's payload: {"text":"word0 word1 ..."}
python3 - "$bytes" > "$dir/payload.json" <<'PY'
import sys
n = int(sys.argv[1])
head, tail = '{"text":"', '"}'
words, size, i = [], len(head) + len(tail), 0
while size < n:
    w = f"word{i} "[: n - size]
    words.append(w)
    size += len(w)
    i += 1
sys.stdout.write(head + "".join(words) + tail)
PY

for ((i = 1; i <= count; i++)); do
    aws lambda invoke --function-name "$fn" \
        --cli-binary-format raw-in-base64-out \
        --payload "fileb://$dir/payload.json" \
        "$dir/out.json" > /dev/null
    if (( i % 50 == 0 )); then echo "$fn: $i/$count"; fi
done
echo "$fn: done, last response $(wc -c < "$dir/out.json") bytes"

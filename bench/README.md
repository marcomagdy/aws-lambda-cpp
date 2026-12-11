# Arena benchmarks

Does a per-invocation bump arena make the runtime faster? Three questions:

1. **Runtime only.** Does the runtime gain if only it uses the arena? (The `std::string` API keeps its signature.)
2. **Arena handed to the handler.** What does an allocation-heavy handler gain? This is an advanced opt-in API.
3. **Sizing.** Can we reserve more address space than the function's memory? This decides how to size the arena.

Results so far are in [`results/SUMMARY.md`](results/SUMMARY.md). Raw tables are in `results/*.md`.

## What is measured

`bench_runtime` forks a mock Runtime API (`mock_runtime_api.h`) and runs `run_handler` against it over loopback TCP. The mock runs in its own process, so its CPU and allocations stay out of the numbers. It checks every post: the path names the right request id, and for `echo` the body matches the payload byte for byte.

Each loop turn is split at the handler boundary:

| column | meaning |
|---|---|
| `rt` | runtime part: post the previous response, then get and parse the next event |
| `h` | handler part, including building the response object |
| `p50/p99 us` | wall time percentiles |
| `cpu us` | process CPU time per turn (the mock is excluded) |
| `allocs`, `alloc B` | malloc-family calls and bytes per turn, libcurl's included (glibc only) |
| `loop us` | a whole turn |

Handlers (`handlers.h`) do the same work in every flavour. A unit test checks that their output is byte-identical.

| handler | what it does |
|---|---|
| `noop` | returns `"ok"`. Isolates the runtime. |
| `echo` | returns the payload. The arena API views it with no copy. |
| `work` | tokenizes the payload, counts tokens in a hash map, serializes the counts. Uses the heap. |
| `work_arena` | the same work, with every allocation in the arena (mode 2). |

APIs:

| `--api` | meaning |
|---|---|
| `legacy` | `run_handler(std::string API)`. The arena is internal to the runtime. |
| `heap` | `legacy` with `AWS_LAMBDA_CPP_ARENA_BYTES=0`: the runtime's heap loop. Close to the pre-arena runtime. |
| `arena` | `run_handler(arena API)`. The handler gets `arena&`. |

The true baseline is commit `c40fdcf` (the runtime before the arena) built with the same bench sources. `heap` differs from it by two small fixes in the shared code path.

## Run locally (Linux)

```bash
cmake -S . -B build/rel -DCMAKE_BUILD_TYPE=Release -DENABLE_BENCHMARKS=ON
cmake --build build/rel -j
bench/run.sh build/rel mylabel heap legacy arena      # writes bench/results/mylabel.md
QUICK=1 REPS=1 bench/run.sh build/rel smoke arena     # fast smoke run

# One cell
build/rel/bench/bench_runtime --api arena --handler work_arena --payload 65536 --count 2000 --reps 5
```

To reproduce the true baseline:

```bash
git worktree add /tmp/base c40fdcf && cp bench/* /tmp/base/bench/
cmake -S /tmp/base -B build/base -DCMAKE_BUILD_TYPE=Release -DENABLE_BENCHMARKS=ON && cmake --build build/base -j
/tmp/base/bench/run.sh $PWD/build/base baseline legacy
```

## Docker / Colima (macOS)

```bash
colima start --cpu 4 --memory 8          # arm64 on Apple Silicon. Add --arch x86_64 for emulated x86 (slow, CPU numbers are not comparable)
docker build -f bench/Dockerfile -t lambda-cpp-bench .
docker run --rm -v "$PWD/bench/results:/src/bench/results" lambda-cpp-bench docker-colima heap legacy arena

# Sizing probe under a Lambda-like cgroup limit
for m in 128m 1024m; do
  docker run --rm --memory=$m --memory-swap=$m --entrypoint build/bench/arena_probe lambda-cpp-bench --touch 32
done
```

## Real Lambda

### Build the zips

Build on Amazon Linux 2023 so glibc matches `provided.al2023`. The packager bundles the shared libraries.

```bash
docker run --rm -v "$PWD:/src" -w /src public.ecr.aws/amazonlinux/amazonlinux:2023 bash -c '
  dnf install -y cmake ninja-build gcc-c++ libcurl-devel zip git python3 >/dev/null &&
  cmake -S . -B build/al2023 -GNinja -DCMAKE_BUILD_TYPE=Release -DENABLE_BENCHMARKS=ON &&
  ninja -C build/al2023 package-bench_lambda package-arena_probe'
ls build/al2023/bench/*.zip    # bench_lambda.zip, arena_probe.zip
```

Build once per architecture: run the container with `--platform linux/arm64` (native on Apple Silicon) or `linux/amd64`.

### 1. The sizing probe (answers question 3)

```bash
ROLE=arn:aws:iam::<account>:role/<lambda-basic-execution-role>
for mem in 128 1024 10240; do
  aws lambda create-function --function-name arena-probe-$mem --runtime provided.al2023 \
    --architectures arm64 --memory-size $mem --timeout 60 --role $ROLE --handler probe \
    --zip-file fileb://build/al2023/bench/arena_probe.zip
done
aws lambda invoke --function-name arena-probe-128 --cli-binary-format raw-in-base64-out \
  --payload '{"touch_mb": 32}' /dev/stdout | python3 -m json.tool
```

What to read in the report:

| field | why it matters |
|---|---|
| `overcommit_memory` | 0 (heuristic) or 1: `MAP_NORESERVE` reservations are free. 2 (strict): every reservation counts against `CommitLimit`, and the arena must stay small. |
| `rlimit_as` | a finite value caps total address space. |
| `cgroup_*` | the real physical limit. Only touched pages count against it. |
| `probes[].max_ok_mb` | the largest reservation that worked, per strategy. `noreserve` is what the arena uses. |
| `touch` | confirms RSS rises only by touched pages and drops after `madvise(DONTNEED)`. |

`touch_mb` near the memory size shows where the OOM kill lands. Expect the invocation to fail; that's the point.

### 2. The A/B (answers questions 1 and 2)

One zip serves every variant. The handler setting selects it.

| function | handler | env |
|---|---|---|
| `bench-heap-<h>` | `legacy.<h>` | `AWS_LAMBDA_CPP_ARENA_BYTES=0` |
| `bench-legacy-<h>` | `legacy.<h>` | |
| `bench-arena-<h>` | `arena.<h>` | |
| `bench-arena-work_arena` | `arena.work_arena` | |

```bash
mk() { # name handler [env]
  aws lambda create-function --function-name $1 --runtime provided.al2023 --architectures arm64 \
    --memory-size 1024 --timeout 60 --role $ROLE --handler $2 \
    --environment "Variables={BENCH_REPORT_EVERY=50${3:+,$3}}" \
    --zip-file fileb://build/al2023/bench/bench_lambda.zip
}
mk bench-heap-work   legacy.work AWS_LAMBDA_CPP_ARENA_BYTES=0
mk bench-legacy-work legacy.work
mk bench-arena-work  arena.work
mk bench-arena-work_arena arena.work_arena

for f in bench-heap-work bench-legacy-work bench-arena-work bench-arena-work_arena; do
  bench/lambda_load.sh $f 65536 500
done
```

Logs Insights over `/aws/lambda/bench-*`:

```
# Billed time and memory, per function
filter @type = "REPORT"
| stats count() as n, avg(@duration) as avg_ms, pct(@duration, 50) as p50_ms, pct(@duration, 99) as p99_ms,
        avg(@billedDuration) as billed_ms, max(@maxMemoryUsed / 1048576) as max_mem_mb
  by @log

# In-process numbers, per function
filter @message like /BENCH_STATS/
| parse @message 'BENCH_STATS {"api":"*","handler":"*","arena_bytes":"*","n":*,"rt_cpu_us":*,"rt_allocs":*,"rt_alloc_bytes":*,"h_cpu_us":*,"h_wall_us":*,"h_allocs":*,"h_alloc_bytes":*,"maxrss_kb":*}'
  as api, handler, arena_bytes, n, rt_cpu_us, rt_allocs, rt_alloc_bytes, h_cpu_us, h_wall_us, h_allocs, h_alloc_bytes, maxrss_kb
| stats avg(rt_cpu_us), avg(rt_allocs), avg(h_cpu_us), avg(h_wall_us), avg(h_allocs), max(maxrss_kb) by @log
```

Read `@duration` with care. It covers the handler and the post, and its noise floor is around a millisecond. The `BENCH_STATS` CPU numbers are the sharper signal. Runtime wall time on Lambda includes waiting for the next event, so it is not reported.

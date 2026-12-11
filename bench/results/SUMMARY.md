# Arena benchmark: results so far

Measured on a cloud Linux container: x86_64, 4 vCPU Xeon @ 2.3 GHz, Release builds, loopback mock Runtime API. Each value is the median of 5 runs. Raw tables:
- [`baseline.md`](baseline.md): the runtime before the arena (`c40fdcf`).
- [`heap.md`](heap.md): the new runtime with the arena off.
- [`arena.md`](arena.md): the new runtime, `legacy` and `arena` APIs.

Real Lambda adds network and freeze/thaw on top. Read these as CPU and allocation costs inside the process, not end-to-end latency.

## Headline

| | runtime allocs / invoke | runtime CPU, 128 B | runtime CPU, 1 MB | runtime CPU, 6 MB | RSS, 6 MB |
|---|--:|--:|--:|--:|--:|
| baseline | 169–179 | 84 µs | 1777 µs | 11265 µs | 40 MB |
| heap (arena off) | 155–165 | 76 µs | 1759 µs | 9984 µs | 34 MB |
| **legacy API, arena inside (mode 1)** | **95** | 71 µs | 397 µs | 1907 µs | 24 MB |
| **arena API (mode 1)** | **88** | 70 µs | 280 µs | 1299 µs | 18 MB |

All rows use the `noop` handler, so they isolate the runtime.

1. **Small payloads (≤ 4 KB): no measurable CPU win.** Runtime allocations drop by half (170 → 95 → 88), but runtime CPU moves 84 → 70 µs at most, within noise. libcurl and syscalls dominate. **All 88 remaining allocations are libcurl's own:** per-transfer buffers, about 106 KB per invoke. A per-invocation arena can't take them, because curl's state outlives the invocation.
2. **Large payloads: a big win, even without changing the API.** At 6 MB, runtime CPU per invoke falls from 11.3 ms to 1.9 ms with the existing `std::string` API, and to 1.3 ms with the arena API. The old path grows the body string by doubling, copies it into the request, and then copies it again for curl. Most of that memory is fresh `mmap` pages that fault in on every invocation. The arena extends the body in place and keeps its pages warm.
3. **Echo with the arena API is zero-copy.** At 6 MB, a full loop turn goes from 15.5 ms (baseline) to 12.1 ms (legacy API) to 5.5 ms (arena API).
4. **Mode 2 (handler allocates from the arena) is about 2× on allocation-heavy code.** For the tokenize + hash map + serialize handler, compared with the same work on the heap:

   | payload | heap handler | arena handler | allocations |
   |--:|--:|--:|--:|
   | 4 KB | 56 µs | 29 µs | 551 → 0 |
   | 64 KB | 808 µs | 562 µs | 7441 → 0 |
   | 1 MB | 34.5 ms | 18.5 ms | 105K → 0 |
   | 6 MB | 385 ms | 190 ms | 582K → 0 |

   **But it can run out.** At 6 MB the default 64 MiB arena was not enough. Freed vector buffers and hash-map rehashes stay dead until reset. That cell needed `AWS_LAMBDA_CPP_ARENA_BYTES=1GiB`, and RSS reached 87 MB. This is the "advanced, be careful" cost of mode 2: memory use is the high-water mark of everything allocated, not the live set.

## Sizing (can the arena reserve more than the function's memory?)

Measured here, and in Docker with `--memory=128m` and `1024m`. Overcommit was mode 0 (heuristic) and `RLIMIT_AS` was unlimited.

| strategy | largest reservation |
|---|--:|
| `PROT_READ\|WRITE` | 8 GB (bounded by RAM: heuristic overcommit) |
| `+ MAP_NORESERVE` (what the arena uses) | 64 TB (the probe's limit) |
| `PROT_NONE` | 64 TB |

- The reservation succeeds the same way under a 128 MB cgroup.
- Touching 64 MB of a 256 MB reservation raised RSS by exactly 64 MB, and `madvise(DONTNEED)` returned it.
- Touching 200 MB under a 128 MB cgroup was OOM-killed.

**So only touched pages count.** The arena can reserve far more than the function's memory, as long as Lambda's microVM is not in strict overcommit (mode 2). **Still to confirm on real Lambda:** `overcommit_memory`, `RLIMIT_AS`, and the `noreserve` probe at 128/1024/10240 MB, on x86_64 and arm64. Run `arena_probe` there (see `bench/README.md`). If Lambda turns out to be mode 2, size the arena from `AWS_LAMBDA_FUNCTION_MEMORY_SIZE` instead of a fixed 64 MiB. The runtime already halves the request on failure, down to a 16 MiB floor, and falls back to the heap.

The runtime keeps 8 MiB of arena pages committed across resets and returns the rest with `madvise`. A 6 MB payload therefore stays warm, and a one-off 50 MB spike doesn't pin memory.

## Caveats

- Loopback and a 4-vCPU container. On Lambda, especially at low memory with fractional vCPU, absolute times will differ. The relative CPU and allocation results should carry over; confirm with `bench_lambda`.
- p99 is noisy here. Other tenants share the host.
- The allocation counter is glibc-only (it interposes `malloc`). It is off under ASan.

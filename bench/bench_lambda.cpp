// Benchmark function for real Lambda (or the Runtime Interface Emulator).
// The handler setting picks the variant: "<api>.<handler>"
//   legacy.noop | legacy.echo | legacy.work
//   arena.noop  | arena.echo  | arena.work | arena.work_arena
// Baseline: legacy.* with AWS_LAMBDA_CPP_ARENA_BYTES=0 (heap loop).
// Every BENCH_REPORT_EVERY invocations (default 50) it logs one line:
//   BENCH_STATS {...}   means since the last line, first (cold) invocation excluded.
// CPU and allocations only: on Lambda the runtime part also waits for the next event.

#include "alloc_counter.h"
#include "handlers.h"

#include <aws/lambda-runtime/runtime.h>

#include <sys/resource.h>
#include <time.h>

#include <cstdio>
#include <cstdlib>
#include <string>

using namespace aws::lambda_runtime;

namespace {

uint64_t cpu_ns()
{
    timespec ts;
    clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

uint64_t wall_ns()
{
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

struct stats {
    std::string api, handler;
    long every = 50;
    long seen = 0; // invocations so far
    long n = 0;    // in the current window
    uint64_t last_exit_cpu = 0;
    bench::alloc_stats last_exit_mem{0, 0};
    double rt_cpu = 0, rt_allocs = 0, rt_bytes = 0, h_cpu = 0, h_wall = 0, h_allocs = 0, h_bytes = 0;
    uint64_t entry_cpu = 0, entry_wall = 0;
    bench::alloc_stats entry_mem{0, 0};

    void enter()
    {
        entry_cpu = cpu_ns();
        entry_wall = wall_ns();
        entry_mem = bench::alloc_snapshot();
        if (seen > 0) {
            rt_cpu += static_cast<double>(entry_cpu - last_exit_cpu) / 1e3;
            rt_allocs += static_cast<double>(entry_mem.count - last_exit_mem.count);
            rt_bytes += static_cast<double>(entry_mem.bytes - last_exit_mem.bytes);
        }
    }

    void leave()
    {
        uint64_t const c = cpu_ns();
        uint64_t const w = wall_ns();
        bench::alloc_stats const m = bench::alloc_snapshot();
        if (seen > 0) {
            h_cpu += static_cast<double>(c - entry_cpu) / 1e3;
            h_wall += static_cast<double>(w - entry_wall) / 1e3;
            h_allocs += static_cast<double>(m.count - entry_mem.count);
            h_bytes += static_cast<double>(m.bytes - entry_mem.bytes);
            if (++n == every) {
                report();
            }
        }
        ++seen;
        // Measure from after the report, so its printf does not count.
        last_exit_cpu = cpu_ns();
        last_exit_mem = bench::alloc_snapshot();
    }

    void report()
    {
        rusage ru;
        getrusage(RUSAGE_SELF, &ru);
        double const d = static_cast<double>(n);
        char const* arena_env = getenv("AWS_LAMBDA_CPP_ARENA_BYTES");
        printf(
            "BENCH_STATS {\"api\":\"%s\",\"handler\":\"%s\",\"arena_bytes\":\"%s\",\"n\":%ld,"
            "\"rt_cpu_us\":%.2f,\"rt_allocs\":%.1f,\"rt_alloc_bytes\":%.0f,"
            "\"h_cpu_us\":%.2f,\"h_wall_us\":%.2f,\"h_allocs\":%.1f,\"h_alloc_bytes\":%.0f,\"maxrss_kb\":%ld}\n",
            api.c_str(),
            handler.c_str(),
            arena_env ? arena_env : "default",
            n,
            rt_cpu / d,
            rt_allocs / d,
            rt_bytes / d,
            h_cpu / d,
            h_wall / d,
            h_allocs / d,
            h_bytes / d,
            ru.ru_maxrss);
        fflush(stdout);
        n = 0;
        rt_cpu = rt_allocs = rt_bytes = h_cpu = h_wall = h_allocs = h_bytes = 0;
    }
};

stats g;

} // namespace

int main(int argc, char** argv)
{
    std::string spec = argc > 1 ? argv[1] : "legacy.noop";
    size_t dot = spec.find('.');
    g.api = dot == std::string::npos ? "legacy" : spec.substr(0, dot);
    g.handler = dot == std::string::npos ? spec : spec.substr(dot + 1);
    if (char const* e = getenv("BENCH_REPORT_EVERY")) {
        g.every = std::max(1L, strtol(e, nullptr, 10));
    }

    if (g.api == "legacy") {
        auto inner = bench::legacy_handler(g.handler);
        run_handler([&inner](invocation_request const& req) {
            g.enter();
            invocation_response res = inner(req);
            g.leave();
            return res;
        });
    }
#ifdef AWS_LAMBDA_RUNTIME_HAS_ARENA
    else if (g.api == "arena") {
        auto inner = bench::arena_handler(g.handler);
        run_handler([&inner](arena_invocation_request const& req, arena& a) {
            g.enter();
            arena_invocation_response res = inner(req, a);
            g.leave();
            return res;
        });
    }
#endif
    else {
        fprintf(stderr, "unknown api %s\n", g.api.c_str());
        return 2;
    }
    return 0;
}

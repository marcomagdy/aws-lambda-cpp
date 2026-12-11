// End-to-end runtime benchmark.
// Forks a mock Runtime API, then drives run_handler against it.
// Splits each loop turn in two: the runtime's part (post previous response + get next)
// and the handler's part. Reports wall time, CPU time and allocations for each.

#include "alloc_counter.h"
#include "mock_runtime_api.h"
#include "handlers.h"

#include <aws/lambda-runtime/runtime.h>

#include <signal.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace aws::lambda_runtime;

namespace {

uint64_t now_ns(clockid_t clk)
{
    timespec ts;
    clock_gettime(clk, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

struct mark {
    uint64_t wall;
    uint64_t cpu;
    bench::alloc_stats mem;
};

inline mark take_mark()
{
    return {now_ns(CLOCK_MONOTONIC), now_ns(CLOCK_PROCESS_CPUTIME_ID), bench::alloc_snapshot()};
}

// Preallocated. Recording must not allocate.
std::vector<mark> g_entry;
std::vector<mark> g_exit;
size_t g_index = 0;

struct options {
    std::string handler = "noop";
    std::string api = "legacy";
    std::string label = "dev";
    std::string out;
    size_t payload = 128;
    long count = 2000;
    long warmup = 200;
    int reps = 5;
    bool header = false;
};

struct rep_result {
    double rt_wall_p50, rt_wall_p99, rt_cpu, rt_allocs, rt_bytes;
    double h_wall_p50, h_cpu, h_allocs, h_bytes;
    double loop_wall;
};

double pct(std::vector<double> v, double p)
{
    std::sort(v.begin(), v.end());
    size_t i = static_cast<size_t>(p * static_cast<double>(v.size() - 1));
    return v[i];
}

double median(std::vector<double> v)
{
    return pct(std::move(v), 0.5);
}

pid_t start_server(options const& o, int* port)
{
    int fd = bench::listen_loopback(0, port);
    if (fd < 0) {
        exit(1);
    }
    pid_t pid = fork();
    if (pid == 0) {
        std::string payload = bench::make_payload(o.payload);
        bench::serve_result r = bench::serve(fd, payload, o.count, o.handler == "echo");
        if (r.errors || r.posted != o.count) {
            fprintf(stderr, "mock: %ld posted, %ld errors\n", r.posted, r.errors);
            _exit(1);
        }
        _exit(0);
    }
    close(fd);
    return pid;
}

void run_once(options const& o)
{
    // heap: the std::string API with the arena off. Close to the pre-arena runtime.
    if (o.api == "legacy" || o.api == "heap") {
        auto inner = bench::legacy_handler(o.handler);
        run_handler([&inner](invocation_request const& req) {
            g_entry[g_index] = take_mark();
            invocation_response res = inner(req);
            g_exit[g_index] = take_mark();
            ++g_index;
            return res;
        });
    }
#ifdef AWS_LAMBDA_RUNTIME_HAS_ARENA
    else if (o.api == "arena") {
        auto inner = bench::arena_handler(o.handler);
        run_handler([&inner](arena_invocation_request const& req, arena& a) {
            g_entry[g_index] = take_mark();
            arena_invocation_response res = inner(req, a);
            g_exit[g_index] = take_mark();
            ++g_index;
            return res;
        });
    }
#endif
    else {
        fprintf(stderr, "unknown api %s\n", o.api.c_str());
        exit(2);
    }
}

rep_result measure(options const& o)
{
    g_entry.assign(static_cast<size_t>(o.count), mark{});
    g_exit.assign(static_cast<size_t>(o.count), mark{});
    g_index = 0;

    int port = 0;
    pid_t server = start_server(o, &port);
    char ep[64];
    snprintf(ep, sizeof ep, "127.0.0.1:%d", port);
    setenv("AWS_LAMBDA_RUNTIME_API", ep, 1);

    run_once(o);

    // The mock exits after the runtime's last poll. Non-zero means a bad response.
    int status = 0;
    waitpid(server, &status, 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
        fprintf(stderr, "mock runtime api reported errors\n");
        exit(4);
    }

    if (g_index != static_cast<size_t>(o.count)) {
        fprintf(stderr, "only %zu of %ld invocations ran\n", g_index, o.count);
        exit(3);
    }

    // Runtime part of turn i: from handler exit i-1 to handler entry i.
    std::vector<double> rt_wall, h_wall;
    double rt_cpu = 0, rt_allocs = 0, rt_bytes = 0, h_cpu = 0, h_allocs = 0, h_bytes = 0;
    size_t const first = static_cast<size_t>(std::max(1L, o.warmup));
    size_t const n = g_index - first;
    for (size_t i = first; i < g_index; i++) {
        mark const& a = g_exit[i - 1];
        mark const& b = g_entry[i];
        mark const& c = g_exit[i];
        rt_wall.push_back(static_cast<double>(b.wall - a.wall) / 1e3);
        rt_cpu += static_cast<double>(b.cpu - a.cpu) / 1e3;
        rt_allocs += static_cast<double>(b.mem.count - a.mem.count);
        rt_bytes += static_cast<double>(b.mem.bytes - a.mem.bytes);
        h_wall.push_back(static_cast<double>(c.wall - b.wall) / 1e3);
        h_cpu += static_cast<double>(c.cpu - b.cpu) / 1e3;
        h_allocs += static_cast<double>(c.mem.count - b.mem.count);
        h_bytes += static_cast<double>(c.mem.bytes - b.mem.bytes);
    }
    double const dn = static_cast<double>(n);
    rep_result r;
    r.rt_wall_p50 = pct(rt_wall, 0.5);
    r.rt_wall_p99 = pct(rt_wall, 0.99);
    r.rt_cpu = rt_cpu / dn;
    r.rt_allocs = rt_allocs / dn;
    r.rt_bytes = rt_bytes / dn;
    r.h_wall_p50 = pct(h_wall, 0.5);
    r.h_cpu = h_cpu / dn;
    r.h_allocs = h_allocs / dn;
    r.h_bytes = h_bytes / dn;
    r.loop_wall = static_cast<double>(g_exit[g_index - 1].wall - g_exit[first - 1].wall) / 1e3 / dn;
    return r;
}

options parse(int argc, char** argv)
{
    options o;
    for (int i = 1; i < argc; i++) {
        std::string k = argv[i];
        auto val = [&]() -> char const* { return i + 1 < argc ? argv[++i] : ""; };
        if (k == "--handler")
            o.handler = val();
        else if (k == "--api")
            o.api = val();
        else if (k == "--label")
            o.label = val();
        else if (k == "--out")
            o.out = val();
        else if (k == "--payload")
            o.payload = strtoul(val(), nullptr, 10);
        else if (k == "--count")
            o.count = strtol(val(), nullptr, 10);
        else if (k == "--warmup")
            o.warmup = strtol(val(), nullptr, 10);
        else if (k == "--reps")
            o.reps = atoi(val());
        else if (k == "--header")
            o.header = true;
        else {
            fprintf(stderr, "unknown flag %s\n", k.c_str());
            exit(2);
        }
    }
    if (o.warmup >= o.count) {
        o.warmup = o.count / 10;
    }
    return o;
}

char const* k_header = "| label | api | handler | payload B | rt p50 us | rt p99 us | rt cpu us | rt allocs | rt alloc "
                       "B "
                       "| h p50 us | h cpu us | h allocs | h alloc B | loop us | maxrss KB |\n"
                       "|---|---|---|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|--:|\n";

} // namespace

int main(int argc, char** argv)
{
    options o = parse(argc, argv);
    if (o.api == "heap") {
        setenv("AWS_LAMBDA_CPP_ARENA_BYTES", "0", 1);
    }
    FILE* out = o.out.empty() ? stdout : fopen(o.out.c_str(), "a");
    if (!out) {
        perror("fopen");
        return 1;
    }
    if (o.header) {
        fputs(k_header, out);
        return 0;
    }

    std::vector<rep_result> reps;
    for (int i = 0; i < o.reps; i++) {
        reps.push_back(measure(o));
    }
    auto med = [&](double rep_result::*f) {
        std::vector<double> v;
        for (auto const& r : reps)
            v.push_back(r.*f);
        return median(v);
    };
    rusage ru;
    getrusage(RUSAGE_SELF, &ru);
    fprintf(
        out,
        "| %s | %s | %s | %zu | %.1f | %.1f | %.2f | %.1f | %.0f | %.1f | %.2f | %.1f | %.0f | %.1f | %ld |\n",
        o.label.c_str(),
        o.api.c_str(),
        o.handler.c_str(),
        o.payload,
        med(&rep_result::rt_wall_p50),
        med(&rep_result::rt_wall_p99),
        med(&rep_result::rt_cpu),
        med(&rep_result::rt_allocs),
        med(&rep_result::rt_bytes),
        med(&rep_result::h_wall_p50),
        med(&rep_result::h_cpu),
        med(&rep_result::h_allocs),
        med(&rep_result::h_bytes),
        med(&rep_result::loop_wall),
        ru.ru_maxrss);
    return 0;
}

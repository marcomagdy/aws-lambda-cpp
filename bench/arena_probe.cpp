// How much virtual memory can we reserve up front? Answers the arena sizing question.
// Usage:
//   arena_probe [--touch MB] [--max-gb N]   print a JSON report
//   arena_probe --lambda                    run as a Lambda function; each invoke returns the report.
//                                           Payload {"touch_mb": N} touches N MB of a reservation.
// Strategies:
//   rw         PROT_READ|PROT_WRITE, MAP_PRIVATE|MAP_ANONYMOUS
//   noreserve  rw + MAP_NORESERVE
//   prot_none  PROT_NONE reservation. Commit later with mprotect.

#include <aws/lambda-runtime/runtime.h>

#include <sys/mman.h>
#include <sys/resource.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>

namespace {

std::string read_file(char const* path)
{
    std::ifstream f(path);
    if (!f) {
        return "n/a";
    }
    std::stringstream ss;
    ss << f.rdbuf();
    std::string s = ss.str();
    while (!s.empty() && (s.back() == '\n' || s.back() == ' ')) {
        s.pop_back();
    }
    return s;
}

std::string meminfo(char const* key)
{
    std::ifstream f("/proc/meminfo");
    std::string line;
    size_t klen = strlen(key);
    while (std::getline(f, line)) {
        if (line.compare(0, klen, key) == 0 && line[klen] == ':') {
            size_t i = klen + 1;
            while (i < line.size() && line[i] == ' ') {
                i++;
            }
            return line.substr(i);
        }
    }
    return "n/a";
}

std::string rlimit_str(int res)
{
    rlimit rl;
    getrlimit(res, &rl);
    if (rl.rlim_cur == RLIM_INFINITY) {
        return "unlimited";
    }
    return std::to_string(rl.rlim_cur);
}

std::string json_str(std::string const& s)
{
    std::string o = "\"";
    for (char c : s) {
        if (c == '"' || c == '\\') {
            o += '\\';
            o += c;
        }
        else if (c == '\n') {
            o += "\\n";
        }
        else {
            o += c;
        }
    }
    return o + "\"";
}

void* map(char const* strategy, size_t bytes)
{
    int prot = PROT_READ | PROT_WRITE;
    int flags = MAP_PRIVATE | MAP_ANONYMOUS;
    if (!strcmp(strategy, "noreserve")) {
        flags |= MAP_NORESERVE;
    }
    else if (!strcmp(strategy, "prot_none")) {
        prot = PROT_NONE;
        flags |= MAP_NORESERVE;
    }
    void* p = mmap(nullptr, bytes, prot, flags, -1, 0);
    return p == MAP_FAILED ? nullptr : p;
}

// Largest power-of-two reservation (from 64 MB) that succeeds, plus the first failure's errno.
std::string probe(char const* strategy, unsigned max_gb)
{
    size_t const mb = 1 << 20;
    size_t ok = 0;
    int err = 0;
    for (size_t sz = 64 * mb; sz <= static_cast<size_t>(max_gb) * 1024 * mb; sz *= 2) {
        void* p = map(strategy, sz);
        if (!p) {
            err = errno;
            break;
        }
        munmap(p, sz);
        ok = sz;
    }
    return "{\"strategy\":\"" + std::string(strategy) + "\",\"max_ok_mb\":" + std::to_string(ok / mb) +
           ",\"first_fail\":" + json_str(err ? strerror(err) : "none") + "}";
}

// Reserve 4x the touch size, touch `touch_mb`, report RSS. Only touched pages should count.
std::string touch(size_t touch_mb)
{
    size_t const mb = 1 << 20;
    size_t const reserve = touch_mb * 4 * mb;
    char* p = static_cast<char*>(map("noreserve", reserve));
    if (!p) {
        return "{\"error\":\"mmap failed\"}";
    }
    std::string before = read_file("/proc/self/statm");
    long page = sysconf(_SC_PAGESIZE);
    for (size_t i = 0; i < touch_mb * mb; i += static_cast<size_t>(page)) {
        p[i] = 1;
    }
    std::string after = read_file("/proc/self/statm");
    // Give it back. The arena does this on reset past its high-water threshold.
    madvise(p, touch_mb * mb, MADV_DONTNEED);
    std::string released = read_file("/proc/self/statm");
    munmap(p, reserve);
    return "{\"reserved_mb\":" + std::to_string(reserve / mb) + ",\"touched_mb\":" + std::to_string(touch_mb) +
           ",\"page_size\":" + std::to_string(page) + ",\"statm_before\":" + json_str(before) +
           ",\"statm_touched\":" + json_str(after) + ",\"statm_after_madvise\":" + json_str(released) + "}";
}

std::string report(size_t touch_mb, unsigned max_gb)
{
    char const* fn_mem = getenv("AWS_LAMBDA_FUNCTION_MEMORY_SIZE");
    std::string o = "{";
    o += "\"function_memory_mb\":" + json_str(fn_mem ? fn_mem : "n/a");
    o += ",\"overcommit_memory\":" + json_str(read_file("/proc/sys/vm/overcommit_memory"));
    o += ",\"overcommit_ratio\":" + json_str(read_file("/proc/sys/vm/overcommit_ratio"));
    o += ",\"MemTotal\":" + json_str(meminfo("MemTotal"));
    o += ",\"CommitLimit\":" + json_str(meminfo("CommitLimit"));
    o += ",\"Committed_AS\":" + json_str(meminfo("Committed_AS"));
    o += ",\"SwapTotal\":" + json_str(meminfo("SwapTotal"));
    o += ",\"rlimit_as\":" + json_str(rlimit_str(RLIMIT_AS));
    o += ",\"rlimit_data\":" + json_str(rlimit_str(RLIMIT_DATA));
    o += ",\"cgroup_v2_memory_max\":" + json_str(read_file("/sys/fs/cgroup/memory.max"));
    o += ",\"cgroup_v1_limit\":" + json_str(read_file("/sys/fs/cgroup/memory/memory.limit_in_bytes"));
    o += ",\"max_map_count\":" + json_str(read_file("/proc/sys/vm/max_map_count"));
    o += ",\"probes\":[" + probe("rw", max_gb) + "," + probe("noreserve", max_gb) + "," + probe("prot_none", max_gb) +
         "]";
    if (touch_mb) {
        o += ",\"touch\":" + touch(touch_mb);
    }
    return o + "}";
}

} // namespace

int main(int argc, char** argv)
{
    size_t touch_mb = 0;
    unsigned max_gb = 1024;
    bool lambda = false;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--touch") && i + 1 < argc) {
            touch_mb = strtoul(argv[++i], nullptr, 10);
        }
        else if (!strcmp(argv[i], "--max-gb") && i + 1 < argc) {
            max_gb = static_cast<unsigned>(atoi(argv[++i]));
        }
        else if (!strcmp(argv[i], "--lambda")) {
            lambda = true;
        }
    }
    // Inside Lambda (or the emulator) the Runtime API is there. Serve it.
    if (getenv("AWS_LAMBDA_RUNTIME_API")) {
        lambda = true;
    }
    if (!lambda) {
        puts(report(touch_mb, max_gb).c_str());
        return 0;
    }
    using namespace aws::lambda_runtime;
    run_handler([max_gb](invocation_request const& req) {
        size_t t = 0;
        auto k = req.payload.find("\"touch_mb\"");
        if (k != std::string::npos) {
            auto c = req.payload.find(':', k);
            if (c != std::string::npos) {
                t = strtoul(req.payload.c_str() + c + 1, nullptr, 10);
            }
        }
        return invocation_response::success(report(t, max_gb), "application/json");
    });
    return 0;
}

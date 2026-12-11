#pragma once
// Bench handlers. Same work in each API flavour.
//   noop: constant response. Isolates the runtime.
//   echo: returns the request payload.
//   work: tokenizes the payload, counts tokens in a hash map, serializes the counts.

#include <aws/lambda-runtime/runtime.h>

#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

namespace bench {

using legacy_fn =
    std::function<aws::lambda_runtime::invocation_response(aws::lambda_runtime::invocation_request const&)>;

inline aws::lambda_runtime::invocation_response legacy_work(aws::lambda_runtime::invocation_request const& req)
{
    std::string const& p = req.payload;
    std::vector<std::string> tokens;
    size_t start = 0;
    for (size_t i = 0; i <= p.size(); i++) {
        if (i == p.size() || p[i] == ' ') {
            if (i > start) {
                tokens.emplace_back(p, start, i - start);
            }
            start = i + 1;
        }
    }
    std::unordered_map<std::string, int> counts;
    for (auto const& t : tokens) {
        ++counts[t];
    }
    std::string out = "{\"count\":" + std::to_string(tokens.size()) + ",\"tokens\":{";
    for (auto const& t : tokens) {
        out += '"';
        out += t;
        out += "\":";
        out += std::to_string(counts[t]);
        out += ',';
    }
    out.back() = '}';
    out += '}';
    return aws::lambda_runtime::invocation_response::success(std::move(out), "application/json");
}

inline legacy_fn legacy_handler(std::string const& name)
{
    using namespace aws::lambda_runtime;
    if (name == "noop") {
        return [](invocation_request const&) { return invocation_response::success("ok", "application/json"); };
    }
    if (name == "echo") {
        return
            [](invocation_request const& req) { return invocation_response::success(req.payload, "application/json"); };
    }
    if (name == "work") {
        return legacy_work;
    }
    fprintf(stderr, "unknown handler %s\n", name.c_str());
    exit(2);
}

#ifdef AWS_LAMBDA_RUNTIME_HAS_ARENA
using arena_fn = std::function<aws::lambda_runtime::arena_invocation_response(
    aws::lambda_runtime::arena_invocation_request const&,
    aws::lambda_runtime::arena&)>;

// Mode 1: arena API, heap inside the handler. Result is copied into the arena to outlive the handler.
inline aws::lambda_runtime::arena_invocation_response heap_work(
    aws::lambda_runtime::arena_invocation_request const& req,
    aws::lambda_runtime::arena& a)
{
    using namespace aws::lambda_runtime;
    char const* p = req.payload.data();
    size_t const n = req.payload.size();
    std::vector<std::string> tokens;
    size_t start = 0;
    for (size_t i = 0; i <= n; i++) {
        if (i == n || p[i] == ' ') {
            if (i > start) {
                tokens.emplace_back(p + start, i - start);
            }
            start = i + 1;
        }
    }
    std::unordered_map<std::string, int> counts;
    for (auto const& t : tokens) {
        ++counts[t];
    }
    std::string out = "{\"count\":" + std::to_string(tokens.size()) + ",\"tokens\":{";
    for (auto const& t : tokens) {
        out += '"';
        out += t;
        out += "\":";
        out += std::to_string(counts[t]);
        out += ',';
    }
    out.back() = '}';
    out += '}';
    return arena_invocation_response::success(arena_string::copy(a, out.data(), out.size()), "application/json");
}

// Mode 2: same work, every allocation in the arena.
inline aws::lambda_runtime::arena_invocation_response arena_work(
    aws::lambda_runtime::arena_invocation_request const& req,
    aws::lambda_runtime::arena& a)
{
    using namespace aws::lambda_runtime;
    using pair_alloc = arena_allocator<std::pair<arena_string const, int>>;
    char const* p = req.payload.data();
    size_t const n = req.payload.size();
    std::vector<arena_string, arena_allocator<arena_string>> tokens{arena_allocator<arena_string>(a)};
    size_t start = 0;
    for (size_t i = 0; i <= n; i++) {
        if (i == n || p[i] == ' ') {
            if (i > start) {
                // Owned copy, like std::string. Not a view.
                tokens.push_back(arena_string::copy(a, p + start, i - start));
            }
            start = i + 1;
        }
    }
    std::unordered_map<arena_string, int, arena_string_hash, std::equal_to<arena_string>, pair_alloc> counts(
        0, arena_string_hash(), std::equal_to<arena_string>(), pair_alloc(a));
    for (auto const& t : tokens) {
        ++counts[t];
    }
    arena_string_builder out(a);
    out.append("{\"count\":");
    out.append_uint(tokens.size());
    out.append(",\"tokens\":{");
    for (auto const& t : tokens) {
        out.push_back('"');
        out.append(t);
        out.append("\":");
        out.append_uint(static_cast<uint64_t>(counts[t]));
        out.push_back(',');
    }
    if (out.failed()) {
        return arena_invocation_response::failure(a, "arena exhausted", "Bench.ArenaExhausted");
    }
    out.data()[out.size() - 1] = '}';
    out.push_back('}');
    return arena_invocation_response::success(out.str(), "application/json");
}

inline arena_fn arena_handler(std::string const& name)
{
    using namespace aws::lambda_runtime;
    if (name == "noop") {
        return [](arena_invocation_request const&, arena&) {
            return arena_invocation_response::success("ok", "application/json");
        };
    }
    if (name == "echo") {
        // Zero copy: the response views the request payload.
        return [](arena_invocation_request const& req, arena&) {
            return arena_invocation_response::success(req.payload, "application/json");
        };
    }
    if (name == "work") {
        return heap_work;
    }
    if (name == "work_arena") {
        return arena_work;
    }
    fprintf(stderr, "unknown handler %s\n", name.c_str());
    exit(2);
}
#endif

} // namespace bench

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

using legacy_fn = std::function<aws::lambda_runtime::invocation_response(aws::lambda_runtime::invocation_request const&)>;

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
        return [](invocation_request const& req) {
            return invocation_response::success(req.payload, "application/json");
        };
    }
    if (name == "work") {
        return legacy_work;
    }
    fprintf(stderr, "unknown handler %s\n", name.c_str());
    exit(2);
}

} // namespace bench

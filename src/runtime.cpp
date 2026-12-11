/*
 * Copyright 2018-present Amazon.com, Inc. or its affiliates. All Rights Reserved.
 *
 * Licensed under the Apache License, Version 2.0 (the "License").
 * You may not use this file except in compliance with the License.
 * A copy of the License is located at
 *
 *  http://aws.amazon.com/apache2.0
 *
 * or in the "license" file accompanying this file. This file is distributed
 * on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either
 * express or implied. See the License for the specific language governing
 * permissions and limitations under the License.
 */

#include "aws/lambda-runtime/runtime.h"
#include "aws/lambda-runtime/version.h"
#include "aws/lambda-runtime/outcome.h"
#include "aws/logging/logging.h"
#include "aws/http/response.h"

#include <curl/curl.h>
#include <curl/curlver.h>
#include <climits> // for ULONG_MAX
#include <cassert>
#include <chrono>
#include <array>
#include <iterator>
#include <cstdlib> // for strtoul
#include <cinttypes>

#define AWS_LAMBDA_RUNTIME_API __attribute__((visibility("default")))

namespace aws {
namespace lambda_runtime {

static constexpr auto LOG_TAG = "LAMBDA_RUNTIME";
static constexpr auto REQUEST_ID_HEADER = "lambda-runtime-aws-request-id";
static constexpr auto TRACE_ID_HEADER = "lambda-runtime-trace-id";
static constexpr auto CLIENT_CONTEXT_HEADER = "lambda-runtime-client-context";
static constexpr auto COGNITO_IDENTITY_HEADER = "lambda-runtime-cognito-identity";
static constexpr auto DEADLINE_MS_HEADER = "lambda-runtime-deadline-ms";
static constexpr auto FUNCTION_ARN_HEADER = "lambda-runtime-invoked-function-arn";
static constexpr auto TENANT_ID_HEADER = "lambda-runtime-aws-tenant-id";
struct curl_handle_wrapper {
    CURL* handle;
    curl_handle_wrapper() : handle(curl_easy_init()) {}
    ~curl_handle_wrapper()
    {
        if (handle) {
            curl_easy_cleanup(handle);
        }
    }
    curl_handle_wrapper(curl_handle_wrapper const&) = delete;
    curl_handle_wrapper& operator=(curl_handle_wrapper const&) = delete;
};

thread_local static curl_handle_wrapper m_curl_handle_wrapper;
thread_local static CURL*& m_curl_handle = m_curl_handle_wrapper.handle;

enum Endpoints {
    INIT,
    NEXT,
    RESULT,
};

static bool is_success(aws::http::response_code httpcode)
{
    constexpr auto http_first_success_error_code = 200;
    constexpr auto http_last_success_error_code = 299;
    auto const code = static_cast<int>(httpcode);
    return code >= http_first_success_error_code && code <= http_last_success_error_code;
}

static size_t write_data(char* ptr, size_t size, size_t nmemb, void* userdata)
{
    if (!ptr) {
        return 0;
    }

    auto* const resp = static_cast<http::response*>(userdata);
    assert(size == 1);
    (void)size; // avoid warning in release builds
    assert(resp);
    resp->append_body(ptr, nmemb);
    return nmemb;
}

// std::isspace has a few edge cases that would trigger UB. In particular, the documentation says:
// "The behavior is undefined if the value of the input is not representable as unsigned char and is not equal to EOF."
// So, this function does the simple obvious thing instead.
static inline bool is_whitespace(int ch)
{
    constexpr int space = 0x20;           // space (0x20, ' ')
    constexpr int form_feed = 0x0c;       // form feed (0x0c, '\f')
    constexpr int line_feed = 0x0a;       // line feed (0x0a, '\n')
    constexpr int carriage_return = 0x0d; // carriage return (0x0d, '\r')
    constexpr int horizontal_tab = 0x09;  // horizontal tab (0x09, '\t')
    constexpr int vertical_tab = 0x0b;    // vertical tab (0x0b, '\v')
    switch (ch) {
        case space:
        case form_feed:
        case line_feed:
        case carriage_return:
        case horizontal_tab:
        case vertical_tab:
            return true;
        default:
            return false;
    }
}

static inline std::string trim(std::string s)
{
    // trim right
    s.erase(std::find_if(s.rbegin(), s.rend(), [](int ch) { return !is_whitespace(ch); }).base(), s.end());
    // trim left
    s.erase(s.begin(), std::find_if(s.begin(), s.end(), [](int ch) { return !is_whitespace(ch); }));
    return s;
}

static size_t write_header(char* ptr, size_t size, size_t nmemb, void* userdata)
{
    if (!ptr) {
        return 0;
    }

#if AWS_LAMBDA_LOG >= 2
    logging::log_debug(LOG_TAG, "received header: %s", std::string(ptr, nmemb).c_str());
#endif

    auto* const resp = static_cast<http::response*>(userdata);
    assert(resp);
    for (size_t i = 0; i < nmemb; i++) {
        if (ptr[i] != ':') {
            continue;
        }
        resp->add_header(trim({ptr, i}), trim({ptr + i + 1, nmemb - i - 1}));
        break;
    }
    return size * nmemb;
}

static size_t read_data(char* buffer, size_t size, size_t nitems, void* userdata)
{
    auto const limit = size * nitems;
    auto* ctx = static_cast<std::pair<std::string const&, size_t>*>(userdata);
    assert(ctx);
    auto const unread = ctx->first.length() - ctx->second;
    if (0 == unread) {
        return 0;
    }

    if (unread <= limit) {
        auto from = ctx->first.begin();
        std::advance(from, ctx->second);
        std::copy_n(from, unread, buffer);
        ctx->second += unread;
        return unread;
    }

    auto from = ctx->first.begin();
    std::advance(from, ctx->second);
    std::copy_n(from, limit, buffer);
    ctx->second += limit;
    return limit;
}

// Arena flavour of http::response. Headers and body live in the arena. No heap.
struct arena_http_response {
    explicit arena_http_response(arena& a) : mem(a), body(a) {}

    struct header {
        arena_string name;
        arena_string value;
    };
    static constexpr size_t max_headers = 32;

    arena& mem;
    header headers[max_headers];
    size_t header_count = 0;
    arena_string_builder body;
    bool out_of_memory = false;

    arena_string find(char const* lower_name) const
    {
        size_t const n = strlen(lower_name);
        for (size_t i = 0; i < header_count; i++) {
            if (headers[i].name.size() == n && memcmp(headers[i].name.data(), lower_name, n) == 0) {
                return headers[i].value;
            }
        }
        return {};
    }
};

static size_t arena_write_data(char* ptr, size_t size, size_t nmemb, void* userdata)
{
    if (!ptr) {
        return 0;
    }
    auto* const resp = static_cast<arena_http_response*>(userdata);
    size_t const n = size * nmemb;
    // Keep draining when full. get_next reports it once the transfer ends.
    if (!resp->out_of_memory && !resp->body.append(ptr, n)) {
        resp->out_of_memory = true;
    }
    return n;
}

static size_t arena_write_header(char* ptr, size_t size, size_t nmemb, void* userdata)
{
    if (!ptr) {
        return 0;
    }
    size_t const n = size * nmemb;
    auto* const resp = static_cast<arena_http_response*>(userdata);
    char const* colon = static_cast<char const*>(memchr(ptr, ':', n));
    if (!colon || resp->header_count == arena_http_response::max_headers) {
        return n; // status line, blank line, or too many headers
    }
    // Trim in place. No temporaries.
    char const* nb = ptr;
    char const* ne = colon;
    char const* vb = colon + 1;
    char const* ve = ptr + n;
    while (nb < ne && is_whitespace(*nb)) {
        ++nb;
    }
    while (ne > nb && is_whitespace(ne[-1])) {
        --ne;
    }
    while (vb < ve && is_whitespace(*vb)) {
        ++vb;
    }
    while (ve > vb && is_whitespace(ve[-1])) {
        --ve;
    }
    size_t const name_len = static_cast<size_t>(ne - nb);
    char* name = static_cast<char*>(resp->mem.allocate(name_len + 1, 1));
    arena_string value = arena_string::copy(resp->mem, vb, static_cast<size_t>(ve - vb));
    if (!name || (value.empty() && ve != vb)) {
        resp->out_of_memory = true;
        return n;
    }
    for (size_t i = 0; i < name_len; i++) {
        char const c = nb[i];
        name[i] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    }
    name[name_len] = '\0';
    resp->headers[resp->header_count++] = {arena_string(name, name_len), value};
    return n;
}

struct arena_read_ctx {
    char const* data;
    size_t size;
    size_t offset;
};

static size_t arena_read_data(char* buffer, size_t size, size_t nitems, void* userdata)
{
    auto* ctx = static_cast<arena_read_ctx*>(userdata);
    size_t const n = std::min(size * nitems, ctx->size - ctx->offset);
    memcpy(buffer, ctx->data + ctx->offset, n);
    ctx->offset += n;
    return n;
}

#ifndef NDEBUG
static int rt_curl_debug_callback(CURL* handle, curl_infotype type, char* data, size_t size, void* userdata)
{
    (void)handle;
    (void)type;
    (void)userdata;
    const std::string s(data, size);
    logging::log_debug(LOG_TAG, "CURL DBG: %s", s.c_str());
    return 0;
}
#endif

runtime::runtime(std::string const& endpoint) : runtime(endpoint, "AWS_Lambda_Cpp/" + std::string(get_version())) {}

runtime::runtime(std::string const& endpoint, std::string const& user_agent)
    : m_user_agent_header("User-Agent: " + user_agent), m_endpoints{
                                                            {endpoint + "/2018-06-01/runtime/init/error",
                                                             endpoint + "/2018-06-01/runtime/invocation/next",
                                                             endpoint + "/2018-06-01/runtime/invocation/"}}
{
    if (!lambda_runtime::m_curl_handle) {
        logging::log_error(LOG_TAG, "Failed to acquire curl easy handle for next.");
    }
}

runtime::~runtime() = default;

void runtime::set_curl_next_options()
{
    // lambda freezes the container when no further tasks are available. The freezing period could be longer than the
    // request timeout, which causes the following get_next request to fail with a timeout error.
    curl_easy_reset(lambda_runtime::m_curl_handle);
    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_TIMEOUT, 0L);
    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_CONNECTTIMEOUT, 1L);
    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_TCP_NODELAY, 1L);
    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);

    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_HTTPGET, 1L);
    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_URL, m_endpoints[Endpoints::NEXT].c_str());

    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_WRITEFUNCTION, write_data);
    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_HEADERFUNCTION, write_header);

    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_PROXY, "");

#ifndef NDEBUG
    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_VERBOSE, 1);
    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_DEBUGFUNCTION, rt_curl_debug_callback);
#endif
}

void runtime::set_curl_post_result_options()
{
    curl_easy_reset(lambda_runtime::m_curl_handle);
    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_TIMEOUT, 0L);
    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_CONNECTTIMEOUT, 1L);
    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_TCP_NODELAY, 1L);
    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);

    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_POST, 1L);
    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_READFUNCTION, read_data);
    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_WRITEFUNCTION, write_data);
    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_HEADERFUNCTION, write_header);

    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_PROXY, "");

#ifndef NDEBUG
    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_VERBOSE, 1);
    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_DEBUGFUNCTION, rt_curl_debug_callback);
#endif
}

runtime::next_outcome runtime::get_next()
{
    http::response resp;
    set_curl_next_options();
    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_WRITEDATA, &resp);
    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_HEADERDATA, &resp);

    curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, m_user_agent_header.c_str());
    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_HTTPHEADER, headers);

    logging::log_debug(LOG_TAG, "Making request to %s", m_endpoints[Endpoints::NEXT].c_str());
    const CURLcode curl_code = curl_easy_perform(lambda_runtime::m_curl_handle);
    logging::log_debug(LOG_TAG, "Completed request to %s", m_endpoints[Endpoints::NEXT].c_str());
    curl_slist_free_all(headers);

    if (curl_code != CURLE_OK) {
        logging::log_debug(LOG_TAG, "CURL returned error code %d - %s", curl_code, curl_easy_strerror(curl_code));
        logging::log_error(
            LOG_TAG,
            "Failed to get next invocation. No Response from endpoint \"%s\"",
            m_endpoints[Endpoints::NEXT].c_str());
        return aws::http::response_code::REQUEST_NOT_MADE;
    }

    {
        long resp_code;
        curl_easy_getinfo(lambda_runtime::m_curl_handle, CURLINFO_RESPONSE_CODE, &resp_code);
        resp.set_response_code(static_cast<aws::http::response_code>(resp_code));
    }

    {
        char* content_type = nullptr;
        curl_easy_getinfo(lambda_runtime::m_curl_handle, CURLINFO_CONTENT_TYPE, &content_type);
        resp.set_content_type(content_type ? content_type : "");
    }

    if (!is_success(resp.get_response_code())) {
        logging::log_error(
            LOG_TAG,
            "Failed to get next invocation. Http Response code: %d",
            static_cast<int>(resp.get_response_code()));
        return resp.get_response_code();
    }

    auto out = resp.get_header(REQUEST_ID_HEADER);
    if (!out.is_success()) {
        logging::log_error(LOG_TAG, "Failed to find header %s in response", REQUEST_ID_HEADER);
        return aws::http::response_code::REQUEST_NOT_MADE;
    }
    invocation_request req;
    req.payload = resp.get_body();
    req.request_id = std::move(out).get_result();
    req.content_type = resp.get_content_type();

    out = resp.get_header(TRACE_ID_HEADER);
    if (out.is_success()) {
        req.xray_trace_id = std::move(out).get_result();
    }

    out = resp.get_header(CLIENT_CONTEXT_HEADER);
    if (out.is_success()) {
        req.client_context = std::move(out).get_result();
    }

    out = resp.get_header(COGNITO_IDENTITY_HEADER);
    if (out.is_success()) {
        req.cognito_identity = std::move(out).get_result();
    }

    out = resp.get_header(FUNCTION_ARN_HEADER);
    if (out.is_success()) {
        req.function_arn = std::move(out).get_result();
    }

    out = resp.get_header(TENANT_ID_HEADER);
    if (out.is_success()) {
        req.tenant_id = std::move(out).get_result();
    }

    out = resp.get_header(DEADLINE_MS_HEADER);
    if (out.is_success()) {
        auto const& deadline_string = std::move(out).get_result();
        constexpr int base = 10;
        const unsigned long ms = strtoul(deadline_string.c_str(), nullptr, base);
        assert(ms > 0);
        assert(ms < ULONG_MAX);
        req.deadline += std::chrono::milliseconds(ms);
        logging::log_info(
            LOG_TAG,
            "Received payload: %s\nTime remaining: %" PRId64,
            req.payload.c_str(),
            static_cast<int64_t>(req.get_time_remaining().count()));
    }
    return {req};
}

runtime::post_outcome runtime::post_success(std::string const& request_id, invocation_response const& handler_response)
{
    std::string const url = m_endpoints[Endpoints::RESULT] + request_id + "/response";
    return do_post(
        url, handler_response.get_content_type(), handler_response.get_payload(), handler_response.get_xray_response());
}

runtime::post_outcome runtime::post_failure(std::string const& request_id, invocation_response const& handler_response)
{
    std::string const url = m_endpoints[Endpoints::RESULT] + request_id + "/error";
    return do_post(
        url, handler_response.get_content_type(), handler_response.get_payload(), handler_response.get_xray_response());
}

runtime::post_outcome runtime::post_init_error(runtime_response const& init_error_response)
{
    std::string const url = m_endpoints[Endpoints::INIT];
    return do_post(
        url,
        init_error_response.get_content_type(),
        init_error_response.get_payload(),
        init_error_response.get_xray_response());
}

runtime::post_outcome runtime::do_post(
    std::string const& url,
    std::string const& content_type,
    std::string const& payload,
    std::string const& xray_response)
{
    set_curl_post_result_options();
    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_URL, url.c_str());
    logging::log_info(LOG_TAG, "Making request to %s", url.c_str());

    curl_slist* headers = nullptr;
    if (content_type.empty()) {
        headers = curl_slist_append(headers, "content-type: text/html");
    }
    else {
        headers = curl_slist_append(headers, ("content-type: " + content_type).c_str());
    }

    headers = curl_slist_append(headers, ("lambda-runtime-function-xray-error-cause: " + xray_response).c_str());
    headers = curl_slist_append(headers, "Expect:");
    headers = curl_slist_append(headers, "transfer-encoding:");
    headers = curl_slist_append(headers, m_user_agent_header.c_str());

    logging::log_debug(
        LOG_TAG, "calculating content length... %s", ("content-length: " + std::to_string(payload.length())).c_str());
    headers = curl_slist_append(headers, ("content-length: " + std::to_string(payload.length())).c_str());

    std::pair<std::string const&, size_t> ctx{payload, 0};
    aws::http::response resp;
    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_WRITEDATA, &resp);
    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_HEADERDATA, &resp);
    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_READDATA, &ctx);
    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_HTTPHEADER, headers);
    const CURLcode curl_code = curl_easy_perform(lambda_runtime::m_curl_handle);
    curl_slist_free_all(headers);

    if (curl_code != CURLE_OK) {
        logging::log_debug(
            LOG_TAG,
            "CURL returned error code %d - %s, when calling %s",
            curl_code,
            curl_easy_strerror(curl_code),
            url.c_str());
        return aws::http::response_code::REQUEST_NOT_MADE;
    }

    long http_response_code;
    curl_easy_getinfo(lambda_runtime::m_curl_handle, CURLINFO_RESPONSE_CODE, &http_response_code);

    if (!is_success(aws::http::response_code(http_response_code))) {
        logging::log_error(
            LOG_TAG,
            "Failed to post handler success response. Http response code: %ld. %s",
            http_response_code,
            resp.get_body().c_str());
        return aws::http::response_code(http_response_code);
    }

    return post_outcome(no_result{});
}

runtime::arena_next_outcome runtime::get_next(arena& a)
{
    arena_http_response resp(a);
    set_curl_next_options();
    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_WRITEFUNCTION, arena_write_data);
    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_HEADERFUNCTION, arena_write_header);
    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_WRITEDATA, &resp);
    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_HEADERDATA, &resp);

    // curl only reads the list. A stack node saves curl_slist_append's two mallocs.
    curl_slist ua{const_cast<char*>(m_user_agent_header.c_str()), nullptr};
    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_HTTPHEADER, &ua);

    logging::log_debug(LOG_TAG, "Making request to %s", m_endpoints[Endpoints::NEXT].c_str());
    const CURLcode curl_code = curl_easy_perform(lambda_runtime::m_curl_handle);
    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_HTTPHEADER, nullptr);

    if (curl_code != CURLE_OK) {
        logging::log_debug(LOG_TAG, "CURL returned error code %d - %s", curl_code, curl_easy_strerror(curl_code));
        logging::log_error(
            LOG_TAG,
            "Failed to get next invocation. No Response from endpoint \"%s\"",
            m_endpoints[Endpoints::NEXT].c_str());
        return aws::http::response_code::REQUEST_NOT_MADE;
    }

    long resp_code;
    curl_easy_getinfo(lambda_runtime::m_curl_handle, CURLINFO_RESPONSE_CODE, &resp_code);
    auto const code = static_cast<aws::http::response_code>(resp_code);
    if (!is_success(code)) {
        logging::log_error(LOG_TAG, "Failed to get next invocation. Http Response code: %d", static_cast<int>(code));
        return code;
    }

    if (resp.out_of_memory) {
        logging::log_error(
            LOG_TAG,
            "Invocation does not fit in the runtime arena (%zu bytes). Raise AWS_LAMBDA_CPP_ARENA_BYTES.",
            a.capacity());
        return aws::http::response_code::REQUEST_ENTITY_TOO_LARGE;
    }

    arena_invocation_request req;
    req.request_id = resp.find(REQUEST_ID_HEADER);
    if (req.request_id.empty()) {
        logging::log_error(LOG_TAG, "Failed to find header %s in response", REQUEST_ID_HEADER);
        return aws::http::response_code::REQUEST_NOT_MADE;
    }
    req.payload = resp.body.str();
    {
        char* content_type = nullptr;
        curl_easy_getinfo(lambda_runtime::m_curl_handle, CURLINFO_CONTENT_TYPE, &content_type);
        if (content_type) {
            req.content_type = arena_string::copy(a, content_type, strlen(content_type));
        }
    }
    req.xray_trace_id = resp.find(TRACE_ID_HEADER);
    req.client_context = resp.find(CLIENT_CONTEXT_HEADER);
    req.cognito_identity = resp.find(COGNITO_IDENTITY_HEADER);
    req.function_arn = resp.find(FUNCTION_ARN_HEADER);
    req.tenant_id = resp.find(TENANT_ID_HEADER);
    arena_string const deadline = resp.find(DEADLINE_MS_HEADER);
    if (!deadline.empty()) {
        constexpr int base = 10;
        const unsigned long ms = strtoul(deadline.c_str(), nullptr, base);
        assert(ms > 0);
        assert(ms < ULONG_MAX);
        req.deadline += std::chrono::milliseconds(ms);
        logging::log_info(
            LOG_TAG,
            "Received payload: %.*s\nTime remaining: %" PRId64,
            static_cast<int>(req.payload.size()),
            req.payload.data(),
            static_cast<int64_t>(req.get_time_remaining().count()));
    }
    return {req};
}

runtime::post_outcome runtime::post_success(
    arena& a,
    arena_string request_id,
    arena_invocation_response const& handler_response)
{
    return do_post(
        a,
        "/response",
        request_id,
        handler_response.get_content_type(),
        handler_response.get_payload(),
        handler_response.get_xray_response());
}

runtime::post_outcome runtime::post_failure(
    arena& a,
    arena_string request_id,
    arena_invocation_response const& handler_response)
{
    return do_post(
        a,
        "/error",
        request_id,
        handler_response.get_content_type(),
        handler_response.get_payload(),
        handler_response.get_xray_response());
}

runtime::post_outcome runtime::do_post(
    arena& a,
    arena_string url_suffix,
    arena_string request_id,
    arena_string content_type,
    arena_string payload,
    arena_string xray_response)
{
    // Scratch strings in the arena. The handler may have filled it: fall back to the heap path.
    arena_string_builder url(a);
    url.append(m_endpoints[Endpoints::RESULT].data(), m_endpoints[Endpoints::RESULT].size());
    url.append(request_id);
    url.append(url_suffix);
    arena_string_builder ct(a);
    ct.append("content-type: ");
    ct.append(content_type.empty() ? arena_string("text/html") : content_type);
    arena_string_builder xray(a);
    xray.append("lambda-runtime-function-xray-error-cause: ");
    xray.append(xray_response);
    arena_string_builder cl(a);
    cl.append("content-length: ");
    cl.append_uint(payload.size());
    if (url.failed() || ct.failed() || xray.failed() || cl.failed()) {
        logging::log_info(LOG_TAG, "Arena full. Posting the response through the heap.");
        return do_post(
            m_endpoints[Endpoints::RESULT] + request_id.to_string() + url_suffix.to_string(),
            content_type.to_string(),
            payload.to_string(),
            xray_response.to_string());
    }

    set_curl_post_result_options();
    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_URL, url.data());
    logging::log_info(LOG_TAG, "Making request to %s", url.data());

    // Same headers, same order as the heap path. Stack nodes; curl only reads them.
    char expect[] = "Expect:";
    char transfer_encoding[] = "transfer-encoding:";
    curl_slist headers[6];
    char* lines[6] = {
        ct.data(), xray.data(), expect, transfer_encoding, const_cast<char*>(m_user_agent_header.c_str()), cl.data()};
    for (size_t i = 0; i < 6; i++) {
        headers[i].data = lines[i];
        headers[i].next = i + 1 < 6 ? &headers[i + 1] : nullptr;
    }

    arena_read_ctx ctx{payload.data(), payload.size(), 0};
    arena_http_response resp(a);
    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_READFUNCTION, arena_read_data);
    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_WRITEFUNCTION, arena_write_data);
    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_HEADERFUNCTION, arena_write_header);
    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_WRITEDATA, &resp);
    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_HEADERDATA, &resp);
    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_READDATA, &ctx);
    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_HTTPHEADER, headers);
    const CURLcode curl_code = curl_easy_perform(lambda_runtime::m_curl_handle);
    curl_easy_setopt(lambda_runtime::m_curl_handle, CURLOPT_HTTPHEADER, nullptr);

    if (curl_code != CURLE_OK) {
        logging::log_debug(
            LOG_TAG,
            "CURL returned error code %d - %s, when calling %s",
            curl_code,
            curl_easy_strerror(curl_code),
            url.data());
        return aws::http::response_code::REQUEST_NOT_MADE;
    }

    long http_response_code;
    curl_easy_getinfo(lambda_runtime::m_curl_handle, CURLINFO_RESPONSE_CODE, &http_response_code);
    if (!is_success(aws::http::response_code(http_response_code))) {
        logging::log_error(
            LOG_TAG,
            "Failed to post handler success response. Http response code: %ld. %.*s",
            http_response_code,
            static_cast<int>(resp.body.size()),
            resp.body.data());
        return aws::http::response_code(http_response_code);
    }
    return post_outcome(no_result{});
}

static bool handle_post_outcome(runtime::post_outcome const& o, std::string const& request_id)
{
    if (o.is_success()) {
        return true;
    }

    if (o.get_failure() == aws::http::response_code::REQUEST_NOT_MADE) {
        logging::log_error(LOG_TAG, "Failed to send HTTP request for invocation %s.", request_id.c_str());
        return false;
    }

    logging::log_info(
        LOG_TAG,
        "HTTP Request for invocation %s was not successful. HTTP response code: %d.",
        request_id.c_str(),
        static_cast<int>(o.get_failure()));
    return false;
}

// Heap loop. Used when no arena can be reserved.
static void run_handler_heap(runtime& rt, std::function<invocation_response(invocation_request const&)> const& handler)
{
    size_t retries = 0;
    size_t const max_retries = 3;

    while (retries < max_retries) {
        auto next_outcome = rt.get_next();
        if (!next_outcome.is_success()) {
            if (next_outcome.get_failure() == aws::http::response_code::REQUEST_NOT_MADE) {
                ++retries;
                continue;
            }

            logging::log_info(
                LOG_TAG,
                "HTTP request was not successful. HTTP response code: %d. Retrying..",
                static_cast<int>(next_outcome.get_failure()));
            ++retries;
            continue;
        }

        retries = 0;

        auto const req = std::move(next_outcome).get_result();
        logging::log_info(LOG_TAG, "Invoking user handler");
        const invocation_response res = handler(req);
        logging::log_info(LOG_TAG, "Invoking user handler completed.");

        if (res.is_success()) {
            const auto post_outcome = rt.post_success(req.request_id, res);
            if (!handle_post_outcome(post_outcome, req.request_id)) {
                return; // TODO: implement a better retry strategy
            }
        }
        else {
            const auto post_outcome = rt.post_failure(req.request_id, res);
            if (!handle_post_outcome(post_outcome, req.request_id)) {
                return; // TODO: implement a better retry strategy
            }
        }
    }

    if (retries == max_retries) {
        logging::log_error(
            LOG_TAG, "Exhausted all retries. This is probably a bug in libcurl v" LIBCURL_VERSION " Exiting!");
    }
}

static std::string runtime_endpoint()
{
    std::string endpoint("http://");
    if (auto* ep = std::getenv("AWS_LAMBDA_RUNTIME_API")) {
        assert(ep);
        logging::log_debug(LOG_TAG, "LAMBDA_SERVER_ADDRESS defined in environment as: %s", ep);
        endpoint += ep;
    }
    return endpoint;
}

// 6 MB sync payloads must always fit, with room for headers and the response scratch.
static constexpr size_t min_arena_bytes = 16u << 20;
static constexpr size_t default_arena_bytes = 64u << 20;

// Address space only. Halves on failure, down to the floor. May come back invalid.
// AWS_LAMBDA_CPP_ARENA_BYTES=0 turns it off: the std::string API then runs on the heap.
static arena make_runtime_arena()
{
    size_t want = default_arena_bytes;
    if (char const* env = std::getenv("AWS_LAMBDA_CPP_ARENA_BYTES")) {
        constexpr int base = 10;
        size_t const v = strtoull(env, nullptr, base);
        if (v == 0 && env[0] == '0') {
            logging::log_info(LOG_TAG, "Runtime arena disabled.");
            return arena(0);
        }
        if (v > 0) {
            want = v < min_arena_bytes ? min_arena_bytes : v;
        }
    }
    for (size_t sz = want; sz >= min_arena_bytes; sz /= 2) {
        arena a(sz);
        if (a.valid()) {
            logging::log_debug(LOG_TAG, "Runtime arena: %zu bytes", sz);
            return a;
        }
    }
    logging::log_error(LOG_TAG, "Could not reserve the runtime arena. Using the heap.");
    return arena(0);
}

// One turn shape for both flavours: reset, next, call, post.
template <typename Call>
static void run_arena_loop(runtime& rt, arena& a, Call const& call)
{
    size_t retries = 0;
    size_t const max_retries = 3;

    while (retries < max_retries) {
        // Everything from the last turn dies here.
        a.reset();
        auto next_outcome = rt.get_next(a);
        if (!next_outcome.is_success()) {
            if (next_outcome.get_failure() != aws::http::response_code::REQUEST_NOT_MADE) {
                logging::log_info(
                    LOG_TAG,
                    "HTTP request was not successful. HTTP response code: %d. Retrying..",
                    static_cast<int>(next_outcome.get_failure()));
            }
            ++retries;
            continue;
        }

        retries = 0;

        auto const& req = next_outcome.get_result();
        if (!call(req)) {
            return; // TODO: implement a better retry strategy
        }
    }

    if (retries == max_retries) {
        logging::log_error(
            LOG_TAG, "Exhausted all retries. This is probably a bug in libcurl v" LIBCURL_VERSION " Exiting!");
    }
}

static bool post_arena_response(
    runtime& rt,
    arena& a,
    arena_invocation_request const& req,
    arena_invocation_response const& res)
{
    auto const post_outcome = res.is_success() ? rt.post_success(a, req.request_id, res)
                                               : rt.post_failure(a, req.request_id, res);
    return handle_post_outcome(post_outcome, req.request_id.to_string());
}

AWS_LAMBDA_RUNTIME_API
void run_handler(std::function<invocation_response(invocation_request const&)> const& handler)
{
    logging::log_info(LOG_TAG, "Initializing the C++ Lambda Runtime version %s", aws::lambda_runtime::get_version());
    runtime rt(runtime_endpoint());

    arena a = make_runtime_arena();
    if (!a.valid()) {
        run_handler_heap(rt, handler);
        return;
    }

    // The arena stays inside the runtime. The handler sees std::string copies.
    run_arena_loop(rt, a, [&](arena_invocation_request const& areq) {
        invocation_request req;
        req.payload.assign(areq.payload.data(), areq.payload.size());
        req.request_id.assign(areq.request_id.data(), areq.request_id.size());
        req.xray_trace_id.assign(areq.xray_trace_id.data(), areq.xray_trace_id.size());
        req.client_context.assign(areq.client_context.data(), areq.client_context.size());
        req.cognito_identity.assign(areq.cognito_identity.data(), areq.cognito_identity.size());
        req.function_arn.assign(areq.function_arn.data(), areq.function_arn.size());
        req.content_type.assign(areq.content_type.data(), areq.content_type.size());
        req.tenant_id.assign(areq.tenant_id.data(), areq.tenant_id.size());
        req.deadline = areq.deadline;

        logging::log_info(LOG_TAG, "Invoking user handler");
        const invocation_response res = handler(req);
        logging::log_info(LOG_TAG, "Invoking user handler completed.");

        // Views of res. It outlives the post.
        arena_invocation_response const ares(
            arena_string::view(res.get_payload()),
            arena_string::view(res.get_content_type()),
            res.is_success(),
            arena_string::view(res.get_xray_response()));
        return post_arena_response(rt, a, areq, ares);
    });
}

AWS_LAMBDA_RUNTIME_API
void run_handler(std::function<arena_invocation_response(arena_invocation_request const&, arena&)> const& handler)
{
    logging::log_info(LOG_TAG, "Initializing the C++ Lambda Runtime version %s", aws::lambda_runtime::get_version());
    runtime rt(runtime_endpoint());

    arena a = make_runtime_arena();
    if (!a.valid()) {
        logging::log_error(LOG_TAG, "The arena handler needs an arena. Exiting!");
        return;
    }

    run_arena_loop(rt, a, [&](arena_invocation_request const& req) {
        logging::log_info(LOG_TAG, "Invoking user handler");
        arena_invocation_response const res = handler(req, a);
        logging::log_info(LOG_TAG, "Invoking user handler completed.");
        return post_arena_response(rt, a, req, res);
    });
}

template <typename Out>
static void json_escape_into(Out& out, char const* in, size_t len)
{
    constexpr char last_non_printable_character = 31;
    for (size_t i = 0; i < len; i++) {
        const char ch = in[i];
        if (ch > last_non_printable_character && ch != '\"' && ch != '\\') {
            out.push_back(ch);
        }
        else {
            out.push_back('\\');
            switch (ch) {
                case '\\':
                    out.push_back('\\');
                    break;
                case '"':
                    out.push_back('"');
                    break;
                case '\b':
                    out.push_back('b');
                    break;
                case '\f':
                    out.push_back('f');
                    break;
                case '\n':
                    out.push_back('n');
                    break;
                case '\r':
                    out.push_back('r');
                    break;
                case '\t':
                    out.push_back('t');
                    break;
                default:
                    // escape and print as unicode codepoint
                    constexpr int printed_unicode_length = 6; // 4 hex + letter 'u' + \0
                    std::array<char, printed_unicode_length> buf;
                    snprintf(buf.data(), buf.size(), "u%04x", ch);
                    out.append(buf.data(), buf.size() - 1); // add only five, discarding the null terminator.
                    break;
            }
        }
    }
}

static std::string json_escape(std::string const& in)
{
    std::string out;
    out.reserve(in.length()); // most strings will end up identical
    json_escape_into(out, in.data(), in.size());
    return out;
}

AWS_LAMBDA_RUNTIME_API
arena_invocation_response arena_invocation_response::failure(
    arena& a,
    arena_string error_message,
    arena_string error_type)
{
    arena_string_builder out(a);
    out.reserve(error_message.size() + error_type.size() + 64);
    out.append(R"({"errorMessage":")");
    json_escape_into(out, error_message.data(), error_message.size());
    out.append(R"(","errorType":")");
    json_escape_into(out, error_type.data(), error_type.size());
    out.append(R"(","stackTrace":[]})");
    if (out.failed()) {
        return failure_with_payload(R"({"errorType":"Runtime.ArenaExhausted","stackTrace":[]})", "application/json");
    }
    return failure_with_payload(out.str(), "application/json");
}

AWS_LAMBDA_RUNTIME_API
invocation_response invocation_response::success(std::string payload, std::string content_type)
{
    invocation_response r;
    r.m_success = true;
    r.m_content_type = std::move(content_type);
    r.m_payload = std::move(payload);
    return r;
}

AWS_LAMBDA_RUNTIME_API
invocation_response invocation_response::failure(std::string const& error_message, std::string const& error_type)
{
    return failure(error_message, error_type, "");
}

AWS_LAMBDA_RUNTIME_API
invocation_response invocation_response::failure(
    std::string const& error_message,
    std::string const& error_type,
    std::string const& xray_response)
{
    invocation_response r;
    r.m_success = false;
    r.m_content_type = "application/json";
    r.m_payload = R"({"errorMessage":")" + json_escape(error_message) + R"(","errorType":")" + json_escape(error_type) +
                  R"(","stackTrace":[]})";
    r.m_xray_response = xray_response;
    return r;
}

} // namespace lambda_runtime
} // namespace aws

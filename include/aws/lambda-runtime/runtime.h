#pragma once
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

#include <array>
#include <chrono>
#include <string>
#include <functional>
#include <curl/curl.h>
#include "aws/lambda-runtime/outcome.h"
#include "aws/lambda-runtime/arena.h"
#include "aws/http/response.h"

namespace aws {
namespace lambda_runtime {

struct invocation_request {
    /**
     * The user's payload represented as a UTF-8 string.
     */
    std::string payload;

    /**
     * An identifier unique to the current invocation.
     */
    std::string request_id;

    /**
     * X-Ray tracing ID of the current invocation.
     */
    std::string xray_trace_id;

    /**
     * Information about the client application and device when invoked through the AWS Mobile SDK.
     */
    std::string client_context;

    /**
     * Information about the Amazon Cognito identity provider when invoked through the AWS Mobile SDK.
     */
    std::string cognito_identity;

    /**
     * The ARN requested. This can be different in each invoke that executes the same version.
     */
    std::string function_arn;

    /**
     * The Content-type of the current invocation.
     */
    std::string content_type;

    /**
     * Function execution deadline counted in milliseconds since the Unix epoch.
     */
    std::chrono::time_point<std::chrono::system_clock> deadline;

    /**
     * The Tenant ID of the current invocation.
     */
    std::string tenant_id;

    /**
     * The number of milliseconds left before lambda terminates the current execution.
     */
    inline std::chrono::milliseconds get_time_remaining() const;
};

class runtime_response {
protected:
    /**
     * The response payload from the runtime.
     */
    std::string m_payload;

    /**
     * The MIME type of the payload.
     */
    std::string m_content_type;

    /**
     * The serialized XRay response header.
     */
    std::string m_xray_response;

    /**
     * Instantiate an empty response.
     */
    runtime_response() = default;

public:
    /* Create a runtime response with the given payload, content type and xray response. This can be used for
     * constructing an initialization error response. For invocation success and failure response, see
     * invocation_response.
     */
    runtime_response(std::string const& payload, std::string const& content_type, std::string const& xray_response)
        : m_payload(payload), m_content_type(content_type), m_xray_response(xray_response)
    {
    }

    /**
     * Get the payload string. The string is assumed to be UTF-8 encoded.
     */
    std::string const& get_payload() const { return m_payload; }

    /**
     * Get the MIME type of the payload.
     */
    std::string const& get_content_type() const { return m_content_type; }

    /**
     * Get the XRay response string. The string is assumed to be UTF-8 encoded.
     */
    std::string const& get_xray_response() const { return m_xray_response; }
};

class invocation_response : public runtime_response {
private:
    /**
     * Flag to distinguish if the contents are for successful or unsuccessful invocations.
     */
    bool m_success;

    /**
     * Instantiate an empty response. Used by the static functions 'success' and 'failure' to create a populated
     * invocation_response
     */
    invocation_response() = default;

public:
    // Create a success or failure response. Typically, you should use the static functions invocation_response::success
    // and invocation_response::failure, however, invocation_response::failure doesn't allow for arbitrary payloads.
    // To support clients that need to control the entire error response body (e.g. adding a stack trace), this
    // constructor should be used instead.
    // Note: adding an overload to invocation_response::failure is not feasible since the parameter types are the same.
    invocation_response(std::string const& payload, std::string const& content_type, bool success)
        : runtime_response(payload, content_type, ""), m_success(success)
    {
    }

    invocation_response(
        std::string const& payload,
        std::string const& content_type,
        bool success,
        std::string const& xray_response)
        : runtime_response(payload, content_type, xray_response), m_success(success)
    {
    }

    /**
     * Create a successful invocation response with the given payload and content-type.
     */
    static invocation_response success(std::string payload, std::string content_type);

    /**
     * Create a failure response with the given error message and error type.
     * The content-type is always set to application/json in this case.
     */
    static invocation_response failure(std::string const& error_message, std::string const& error_type);

    static invocation_response failure(
        std::string const& error_message,
        std::string const& error_type,
        std::string const& xray_response);

    /**
     * Returns true if the payload and content-type are set. Returns false if the error message and error types are set.
     */
    bool is_success() const { return m_success; }
};

/**
 * Arena flavour of invocation_request. Every field views memory in the runtime's arena.
 * All of it dies when the response is posted. Copy out anything you need to keep.
 * Strings are NUL-terminated.
 */
struct arena_invocation_request {
    arena_string payload;
    arena_string request_id;
    arena_string xray_trace_id;
    arena_string client_context;
    arena_string cognito_identity;
    arena_string function_arn;
    arena_string content_type;
    std::chrono::time_point<std::chrono::system_clock> deadline;
    arena_string tenant_id;

    inline std::chrono::milliseconds get_time_remaining() const;
};

/**
 * Arena flavour of invocation_response. Holds views only.
 * The viewed bytes must live until the runtime posts the response:
 * the arena, static storage, or memory the handler owns past its return.
 */
class arena_invocation_response {
public:
    arena_invocation_response() = default;
    arena_invocation_response(
        arena_string payload,
        arena_string content_type,
        bool success,
        arena_string xray_response = arena_string())
        : m_payload(payload), m_content_type(content_type), m_xray_response(xray_response), m_success(success)
    {
    }

    static arena_invocation_response success(arena_string payload, arena_string content_type)
    {
        arena_invocation_response r;
        r.m_payload = payload;
        r.m_content_type = content_type;
        r.m_success = true;
        return r;
    }

    /**
     * Builds the standard error JSON in the arena.
     */
    static arena_invocation_response failure(arena& a, arena_string error_message, arena_string error_type);

    /**
     * Full control over the error body, like the matching invocation_response constructor.
     */
    static arena_invocation_response failure_with_payload(
        arena_string payload,
        arena_string content_type,
        arena_string xray_response = arena_string())
    {
        arena_invocation_response r;
        r.m_payload = payload;
        r.m_content_type = content_type;
        r.m_xray_response = xray_response;
        r.m_success = false;
        return r;
    }

    arena_string get_payload() const { return m_payload; }
    arena_string get_content_type() const { return m_content_type; }
    arena_string get_xray_response() const { return m_xray_response; }
    bool is_success() const { return m_success; }

private:
    arena_string m_payload;
    arena_string m_content_type;
    arena_string m_xray_response;
    bool m_success = false;
};

struct no_result {};

class runtime {
public:
    using next_outcome = aws::lambda_runtime::outcome<invocation_request, aws::http::response_code>;
    using post_outcome = aws::lambda_runtime::outcome<no_result, aws::http::response_code>;
    using arena_next_outcome = aws::lambda_runtime::outcome<arena_invocation_request, aws::http::response_code>;

    runtime(std::string const& endpoint, std::string const& user_agent);
    runtime(std::string const& endpoint);
    ~runtime();

    /**
     * Ask lambda for an invocation.
     */
    next_outcome get_next();

    /**
     * Tells lambda that the function has succeeded.
     */
    post_outcome post_success(std::string const& request_id, invocation_response const& handler_response);

    /**
     * Tells lambda that the function has failed.
     */
    post_outcome post_failure(std::string const& request_id, invocation_response const& handler_response);

    /**
     * Tells lambda that the runtime has failed during initialization.
     */
    post_outcome post_init_error(runtime_response const& init_error_response);

    /**
     * Arena flavour of get_next. Headers and payload land in `a`, without copies.
     * The result views `a`. It is valid until `a` is reset.
     */
    arena_next_outcome get_next(arena& a);

    /**
     * Arena flavour of post_success and post_failure. Scratch space (URL, headers) comes from `a`.
     */
    post_outcome post_success(arena& a, arena_string request_id, arena_invocation_response const& handler_response);
    post_outcome post_failure(arena& a, arena_string request_id, arena_invocation_response const& handler_response);

private:
    void set_curl_next_options();
    static void set_curl_post_result_options();
    post_outcome do_post(
        std::string const& url,
        std::string const& content_type,
        std::string const& payload,
        std::string const& xray_response);
    post_outcome do_post(
        arena& a,
        arena_string url_suffix,
        arena_string request_id,
        arena_string content_type,
        arena_string payload,
        arena_string xray_response);
    std::string const m_user_agent_header;
    std::array<std::string const, 3> const m_endpoints;
};

inline std::chrono::milliseconds invocation_request::get_time_remaining() const
{
    using namespace std::chrono;
    return duration_cast<milliseconds>(deadline - system_clock::now());
}

inline std::chrono::milliseconds arena_invocation_request::get_time_remaining() const
{
    using namespace std::chrono;
    return duration_cast<milliseconds>(deadline - system_clock::now());
}

// Entry method
void run_handler(std::function<invocation_response(invocation_request const&)> const& handler);

/**
 * Entry method, arena flavour. Advanced use.
 * The handler gets the runtime's arena. It may allocate from it freely.
 * After each response is posted, the arena is reset: the request, the response
 * and everything the handler allocated from the arena are gone.
 * Do not keep pointers into the arena across invocations or hand them to other threads.
 *
 * Arena size: AWS_LAMBDA_CPP_ARENA_BYTES, default 64 MiB of address space, 16 MiB floor.
 * Only touched pages use memory. The std::string run_handler uses the same arena internally;
 * AWS_LAMBDA_CPP_ARENA_BYTES=0 turns that off. This overload needs the arena and exits without it.
 */
void run_handler(std::function<arena_invocation_response(arena_invocation_request const&, arena&)> const& handler);

} // namespace lambda_runtime
} // namespace aws

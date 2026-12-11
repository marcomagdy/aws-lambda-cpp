#pragma once
// Minimal mock of the Lambda Runtime API. Single client, keep-alive, HTTP/1.1.
// Serves `count` invocations, then answers /next with 500 so run_handler exits.
// Runs in its own process. Keeps its CPU and allocations out of the numbers.

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

namespace bench {

// Payload shaped like JSON. Body is space-separated words, so handlers can tokenize it.
inline std::string make_payload(size_t n)
{
    std::string const head = "{\"text\":\"";
    std::string const tail = "\"}";
    std::string out;
    out.reserve(n);
    out += head;
    char word[32];
    for (unsigned i = 0; out.size() + tail.size() < n; i++) {
        int len = snprintf(word, sizeof word, "word%u ", i);
        size_t room = n - tail.size() - out.size();
        out.append(word, std::min(room, static_cast<size_t>(len)));
    }
    out += tail;
    if (out.size() > n) {
        out.resize(n); // tiny payloads: just truncate
    }
    return out;
}

// Listen on 127.0.0.1, ephemeral port when port == 0.
inline int listen_loopback(int port, int* bound_port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        perror("socket");
        return -1;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<uint16_t>(port));
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) < 0 || listen(fd, 16) < 0) {
        perror("bind/listen");
        close(fd);
        return -1;
    }
    socklen_t len = sizeof addr;
    getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len);
    *bound_port = ntohs(addr.sin_port);
    return fd;
}

inline bool write_all(int fd, iovec* iov, int cnt)
{
    while (cnt > 0) {
        ssize_t n = writev(fd, iov, cnt);
        if (n < 0) {
            return false;
        }
        while (cnt > 0 && static_cast<size_t>(n) >= iov->iov_len) {
            n -= static_cast<ssize_t>(iov->iov_len);
            ++iov;
            --cnt;
        }
        if (cnt > 0) {
            iov->iov_base = static_cast<char*>(iov->iov_base) + n;
            iov->iov_len -= static_cast<size_t>(n);
        }
    }
    return true;
}

static size_t find_content_length(char const* hdr, size_t len)
{
    static char const key[] = "content-length:";
    size_t const klen = sizeof key - 1;
    for (size_t i = 0; i + klen <= len; i++) {
        if (strncasecmp(hdr + i, key, klen) == 0) {
            return strtoul(hdr + i + klen, nullptr, 10);
        }
    }
    return 0;
}

struct serve_result {
    long posted = 0;
    long errors = 0; // bad path, wrong request id, or echo mismatch
};

// Serve one connection at a time until `count` invocations are posted and the client leaves.
// verify_echo: every posted body must equal the payload.
inline serve_result serve(int listen_fd, std::string const& payload, long count, bool verify_echo = false)
{
    serve_result result;
    char expect_path[160];
    std::vector<char> buf(1 << 20);
    long served = 0;
    int failed = 0;
    char head[1024];

    for (;;) {
        int c = accept(listen_fd, nullptr, nullptr);
        if (c < 0) {
            return result;
        }
        int one = 1;
        setsockopt(c, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        size_t have = 0;
        for (;;) {
            // Read until end of headers.
            char* end = nullptr;
            while (!(end = static_cast<char*>(memmem(buf.data(), have, "\r\n\r\n", 4)))) {
                if (have == buf.size()) {
                    buf.resize(buf.size() * 2);
                }
                ssize_t n = read(c, buf.data() + have, buf.size() - have);
                if (n <= 0) {
                    goto closed;
                }
                have += static_cast<size_t>(n);
            }
            size_t hdr_len = static_cast<size_t>(end - buf.data()) + 4;
            size_t body_len = find_content_length(buf.data(), hdr_len);
            bool is_get = memcmp(buf.data(), "GET ", 4) == 0;
            bool check_body = false;
            if (!is_get) {
                // The post must name the invocation we just served.
                int pl = snprintf(
                    expect_path,
                    sizeof expect_path,
                    "POST /2018-06-01/runtime/invocation/8476a536-e9f4-11e8-9739-%012ld/response ",
                    served - 1);
                if (memcmp(buf.data(), expect_path, static_cast<size_t>(pl)) != 0) {
                    ++result.errors;
                }
                check_body = verify_echo;
                if (check_body && body_len != payload.size()) {
                    ++result.errors;
                    check_body = false;
                }
            }

            // Read past the body, checking it if asked. It may sit partly in the buffer already.
            size_t in_buf = have - hdr_len;
            size_t take = std::min(in_buf, body_len);
            if (check_body && memcmp(buf.data() + hdr_len, payload.data(), take) != 0) {
                ++result.errors;
                check_body = false;
            }
            size_t got = take;
            size_t left = body_len - take;
            while (left > 0) {
                ssize_t n = read(c, buf.data(), std::min(left, buf.size()));
                if (n <= 0) {
                    goto closed;
                }
                size_t const un = static_cast<size_t>(n);
                if (check_body && memcmp(buf.data(), payload.data() + got, un) != 0) {
                    ++result.errors;
                    check_body = false;
                }
                got += un;
                left -= un;
            }
            // Keep anything past this request.
            size_t consumed = hdr_len + take;
            if (consumed < have) {
                memmove(buf.data(), buf.data() + consumed, have - consumed);
                have -= consumed;
            }
            else {
                have = 0;
            }

            if (is_get) {
                if (served >= count) {
                    static char const fail[] = "HTTP/1.1 500 Internal Server Error\r\nContent-Type: "
                                               "text/plain\r\nContent-Length: 0\r\n\r\n";
                    iovec v{const_cast<char*>(fail), sizeof fail - 1};
                    if (!write_all(c, &v, 1)) {
                        goto closed;
                    }
                    // run_handler gives up after 3 failed polls. Then we are done.
                    if (++failed >= 3) {
                        goto closed;
                    }
                    continue;
                }
                long long deadline = std::chrono::duration_cast<std::chrono::milliseconds>(
                                         std::chrono::system_clock::now().time_since_epoch())
                                         .count() +
                                     900000;
                int hl = snprintf(
                    head,
                    sizeof head,
                    "HTTP/1.1 200 OK\r\n"
                    "Content-Type: application/json\r\n"
                    "Lambda-Runtime-Aws-Request-Id: 8476a536-e9f4-11e8-9739-%012ld\r\n"
                    "Lambda-Runtime-Deadline-Ms: %lld\r\n"
                    "Lambda-Runtime-Invoked-Function-Arn: "
                    "arn:aws:lambda:us-west-2:123456789012:function:bench-function\r\n"
                    "Lambda-Runtime-Trace-Id: "
                    "Root=1-5bef4de7-ad49b0e87f6ef6c87fc2e700;Parent=9a9197af755a6419;Sampled=1\r\n"
                    "Lambda-Runtime-Client-Context: {\"client\":{\"app_title\":\"bench\"}}\r\n"
                    "Lambda-Runtime-Cognito-Identity: {\"cognitoIdentityId\":\"us-west-2:abc\"}\r\n"
                    "Lambda-Runtime-Aws-Tenant-Id: tenant-0001\r\n"
                    "Date: Thu, 11 Dec 2026 00:00:00 GMT\r\n"
                    "Content-Length: %zu\r\n"
                    "\r\n",
                    served,
                    deadline,
                    payload.size());
                iovec v[2] = {{head, static_cast<size_t>(hl)}, {const_cast<char*>(payload.data()), payload.size()}};
                ++served;
                if (!write_all(c, v, 2)) {
                    goto closed;
                }
            }
            else {
                ++result.posted;
                static char const ok[] = "HTTP/1.1 202 Accepted\r\nContent-Type: application/json\r\nContent-Length: "
                                         "16\r\n\r\n"
                                         "{\"status\":\"OK\"}\n";
                iovec v{const_cast<char*>(ok), sizeof ok - 1};
                if (!write_all(c, &v, 1)) {
                    goto closed;
                }
            }
        }
    closed:
        close(c);
        if (served >= count) {
            return result;
        }
    }
}

} // namespace bench

// Standalone mock Runtime API. Point any runtime at it with AWS_LAMBDA_RUNTIME_API.
#include "mock_runtime_api.h"

int main(int argc, char** argv)
{
    size_t payload_bytes = 128;
    long count = 1000;
    int port = 9001;
    bool verify_echo = false;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--verify-echo")) {
            verify_echo = true;
            continue;
        }
        if (i + 1 >= argc) {
            break;
        }
        if (!strcmp(argv[i], "--payload-bytes")) {
            payload_bytes = strtoul(argv[i + 1], nullptr, 10);
        }
        else if (!strcmp(argv[i], "--count")) {
            count = strtol(argv[i + 1], nullptr, 10);
        }
        else if (!strcmp(argv[i], "--port")) {
            port = atoi(argv[i + 1]);
        }
        ++i;
    }
    int bound = 0;
    int fd = bench::listen_loopback(port, &bound);
    if (fd < 0) {
        return 1;
    }
    fprintf(
        stderr, "mock runtime api on 127.0.0.1:%d, %zu byte payload, %ld invocations\n", bound, payload_bytes, count);
    bench::serve_result r = bench::serve(fd, bench::make_payload(payload_bytes), count, verify_echo);
    fprintf(stderr, "posted %ld responses, %ld errors\n", r.posted, r.errors);
    return r.errors ? 1 : 0;
}

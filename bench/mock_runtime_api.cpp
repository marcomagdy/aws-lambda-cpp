// Standalone mock Runtime API. Point any runtime at it with AWS_LAMBDA_RUNTIME_API.
#include "mock_runtime_api.h"

int main(int argc, char** argv)
{
    size_t payload_bytes = 128;
    long count = 1000;
    int port = 9001;
    for (int i = 1; i + 1 < argc; i += 2) {
        if (!strcmp(argv[i], "--payload-bytes")) {
            payload_bytes = strtoul(argv[i + 1], nullptr, 10);
        }
        else if (!strcmp(argv[i], "--count")) {
            count = strtol(argv[i + 1], nullptr, 10);
        }
        else if (!strcmp(argv[i], "--port")) {
            port = atoi(argv[i + 1]);
        }
    }
    int bound = 0;
    int fd = bench::listen_loopback(port, &bound);
    if (fd < 0) {
        return 1;
    }
    fprintf(stderr, "mock runtime api on 127.0.0.1:%d, %zu byte payload, %ld invocations\n", bound, payload_bytes, count);
    long posted = 0;
    bench::serve(fd, bench::make_payload(payload_bytes), count, &posted);
    fprintf(stderr, "posted %ld responses\n", posted);
    return 0;
}

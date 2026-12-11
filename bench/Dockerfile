# Benchmark image. Amazon Linux 2023, like provided.al2023.
#   docker build -f bench/Dockerfile -t lambda-cpp-bench .
#   docker run --rm -v "$PWD/bench/results:/src/bench/results" lambda-cpp-bench            # matrix
#   docker run --rm --memory=128m --memory-swap=128m --entrypoint build/bench/arena_probe \
#       lambda-cpp-bench --touch 64                                                         # mmap probe
FROM public.ecr.aws/amazonlinux/amazonlinux:2023

RUN dnf install -y cmake ninja-build gcc-c++ libcurl-devel git python3 && dnf clean all

WORKDIR /src
COPY . .

RUN cmake -S . -B build -GNinja -DCMAKE_BUILD_TYPE=Release -DENABLE_BENCHMARKS=ON && ninja -C build

ENTRYPOINT ["bench/run.sh", "build"]
CMD ["docker", "heap", "legacy", "arena"]

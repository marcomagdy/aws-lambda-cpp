# Benchmarks. Release builds give meaningful numbers.
add_executable(bench_runtime bench_runtime.cpp alloc_counter.cpp)
target_link_libraries(bench_runtime PRIVATE aws-lambda-runtime)

add_executable(mock_runtime_api mock_runtime_api.cpp)

# Reports how much virtual memory can be reserved. Also runs as a Lambda (--lambda).
add_executable(arena_probe arena_probe.cpp)
target_link_libraries(arena_probe PRIVATE aws-lambda-runtime)

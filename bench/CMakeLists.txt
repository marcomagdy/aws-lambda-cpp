# Benchmarks. Release builds give meaningful numbers.
add_executable(bench_runtime bench_runtime.cpp alloc_counter.cpp)
target_link_libraries(bench_runtime PRIVATE aws-lambda-runtime)

add_executable(mock_runtime_api mock_runtime_api.cpp)

# Reports how much virtual memory can be reserved. Also runs as a Lambda (--lambda).
add_executable(arena_probe arena_probe.cpp)
target_link_libraries(arena_probe PRIVATE aws-lambda-runtime)

# Benchmark function for real Lambda. Handler setting "<api>.<handler>" picks the variant.
add_executable(bench_lambda bench_lambda.cpp alloc_counter.cpp)
target_link_libraries(bench_lambda PRIVATE aws-lambda-runtime)

# Lambda zips: bench_lambda.zip and arena_probe.zip in the build's bench/ folder.
foreach(fn bench_lambda arena_probe)
    add_custom_target(package-${fn}
        COMMAND "${CMAKE_SOURCE_DIR}/packaging/packager" "${CMAKE_CURRENT_BINARY_DIR}/${fn}"
        WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}"
        DEPENDS ${fn})
endforeach()

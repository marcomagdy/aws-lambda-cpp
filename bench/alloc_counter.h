#pragma once
// Counts every malloc-family call in the process. glibc only.
#include <atomic>
#include <cstdint>

namespace bench {
struct alloc_stats {
    uint64_t count;
    uint64_t bytes;
};
extern std::atomic<uint64_t> g_alloc_count;
extern std::atomic<uint64_t> g_alloc_bytes;

inline alloc_stats alloc_snapshot()
{
    return {g_alloc_count.load(std::memory_order_relaxed), g_alloc_bytes.load(std::memory_order_relaxed)};
}
} // namespace bench

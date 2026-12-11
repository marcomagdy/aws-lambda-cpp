// The executable's malloc wins symbol lookup over libc's. Count, then forward.
#include "alloc_counter.h"
#include <cerrno>
#include <cstddef>

namespace bench {
std::atomic<uint64_t> g_alloc_count{0};
std::atomic<uint64_t> g_alloc_bytes{0};
} // namespace bench

#if defined(__GLIBC__)
extern "C" {
void* __libc_malloc(size_t);
void* __libc_calloc(size_t, size_t);
void* __libc_realloc(void*, size_t);
void* __libc_memalign(size_t, size_t);
void __libc_free(void*);

static inline void note(size_t n)
{
    bench::g_alloc_count.fetch_add(1, std::memory_order_relaxed);
    bench::g_alloc_bytes.fetch_add(n, std::memory_order_relaxed);
}

void* malloc(size_t n)
{
    note(n);
    return __libc_malloc(n);
}
void* calloc(size_t a, size_t b)
{
    note(a * b);
    return __libc_calloc(a, b);
}
void* realloc(void* p, size_t n)
{
    note(n);
    return __libc_realloc(p, n);
}
void free(void* p)
{
    __libc_free(p);
}
void* memalign(size_t al, size_t n)
{
    note(n);
    return __libc_memalign(al, n);
}
void* aligned_alloc(size_t al, size_t n)
{
    note(n);
    return __libc_memalign(al, n);
}
int posix_memalign(void** out, size_t al, size_t n)
{
    note(n);
    void* p = __libc_memalign(al, n);
    if (!p) {
        return ENOMEM;
    }
    *out = p;
    return 0;
}
}
#endif

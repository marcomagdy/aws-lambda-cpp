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

// A simple bump arena. One region, reserved up front. It never chains.
// The runtime resets it after each response is posted.
// Anything allocated from it dies at that reset.

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>

#if defined(__has_feature)
#    if __has_feature(address_sanitizer)
#        define AWS_LAMBDA_ARENA_ASAN 1
#    endif
#endif
#if defined(__SANITIZE_ADDRESS__)
#    define AWS_LAMBDA_ARENA_ASAN 1
#endif
#ifdef AWS_LAMBDA_ARENA_ASAN
#    include <sanitizer/asan_interface.h>
#endif

#define AWS_LAMBDA_RUNTIME_HAS_ARENA 1

namespace aws {
namespace lambda_runtime {

class arena {
public:
    // Reserves `capacity` bytes of address space. Pages are committed when first touched.
    // On failure the arena is empty: valid() is false and every allocation fails.
    explicit arena(size_t capacity);
    ~arena();

    arena(arena&& other) noexcept;
    arena& operator=(arena&& other) noexcept;
    arena(arena const&) = delete;
    arena& operator=(arena const&) = delete;

    // Returns nullptr when full. Never falls back to the heap.
    inline void* allocate(size_t n, size_t align = alignof(std::max_align_t)) noexcept;

    // Grows the most recent allocation in place. False if `p` is not the last one or no room.
    inline bool try_extend(void* p, size_t old_n, size_t new_n) noexcept;

    // Frees everything at once. Returns pages above the keep threshold to the OS.
    void reset() noexcept;

    bool valid() const noexcept { return m_base != nullptr; }
    size_t used() const noexcept { return m_offset; }
    size_t capacity() const noexcept { return m_capacity; }
    size_t high_water() const noexcept { return m_high_water; }
    bool owns(void const* p) const noexcept { return p >= m_base && static_cast<char const*>(p) < m_base + m_capacity; }

    // Bytes kept committed across resets. Pages above it are released with madvise.
    void set_keep_bytes(size_t n) noexcept { m_keep = n; }

private:
    char* m_base = nullptr;
    size_t m_capacity = 0;
    size_t m_offset = 0;
    size_t m_last = 0; // start of the most recent allocation
    size_t m_high_water = 0;
    size_t m_keep = 8u << 20;
};

inline void* arena::allocate(size_t n, size_t align) noexcept
{
    size_t const start = (m_offset + align - 1) & ~(align - 1);
    if (start > m_capacity || n > m_capacity - start) {
        return nullptr;
    }
    m_last = start;
    m_offset = start + n;
    if (m_offset > m_high_water) {
        m_high_water = m_offset;
    }
#ifdef AWS_LAMBDA_ARENA_ASAN
    ASAN_UNPOISON_MEMORY_REGION(m_base + start, n);
#endif
    return m_base + start;
}

inline bool arena::try_extend(void* p, size_t old_n, size_t new_n) noexcept
{
    if (static_cast<char*>(p) != m_base + m_last || m_last + old_n != m_offset) {
        return false;
    }
    if (new_n > m_capacity - m_last) {
        return false;
    }
    m_offset = m_last + new_n;
    if (m_offset > m_high_water) {
        m_high_water = m_offset;
    }
#ifdef AWS_LAMBDA_ARENA_ASAN
    ASAN_UNPOISON_MEMORY_REGION(m_base + m_last, new_n);
#endif
    return true;
}

// Immutable view: pointer and length. Trivially copyable. Owns nothing.
// Strings the runtime hands out are NUL-terminated, so c_str() is safe on them.
class arena_string {
public:
    arena_string() noexcept = default;
    arena_string(char const* p, size_t n) noexcept : m_data(p), m_size(n) {}
    // Literals only. Use the (pointer, size) form for runtime strings.
    template <size_t N>
    arena_string(char const (&lit)[N]) noexcept : m_data(lit), m_size(N - 1)
    {
    }
    // Views a std::string. The std::string must outlive the view.
    static arena_string view(std::string const& s) noexcept { return {s.data(), s.size()}; }

    // Copies into the arena, NUL-terminated. Empty view if the arena is full.
    static arena_string copy(arena& a, char const* p, size_t n) noexcept
    {
        char* d = static_cast<char*>(a.allocate(n + 1, 1));
        if (!d) {
            return {};
        }
        if (n) {
            memcpy(d, p, n);
        }
        d[n] = '\0';
        return {d, n};
    }

    char const* data() const noexcept { return m_data; }
    // Only for NUL-terminated strings: those from the runtime, copy() or arena_string_builder.
    char const* c_str() const noexcept { return m_data; }
    size_t size() const noexcept { return m_size; }
    size_t length() const noexcept { return m_size; }
    bool empty() const noexcept { return m_size == 0; }
    char const* begin() const noexcept { return m_data; }
    char const* end() const noexcept { return m_data + m_size; }
    char operator[](size_t i) const noexcept { return m_data[i]; }

    std::string to_string() const { return {m_data, m_size}; }

    bool operator==(arena_string o) const noexcept
    {
        return m_size == o.m_size && (m_size == 0 || memcmp(m_data, o.m_data, m_size) == 0);
    }
    bool operator!=(arena_string o) const noexcept { return !(*this == o); }

private:
    char const* m_data = "";
    size_t m_size = 0;
};

// FNV-1a. For hash containers keyed by arena_string.
struct arena_string_hash {
    size_t operator()(arena_string s) const noexcept
    {
        uint64_t h = 14695981039346656037ull;
        for (char c : s) {
            h ^= static_cast<unsigned char>(c);
            h *= 1099511628211ull;
        }
        return static_cast<size_t>(h);
    }
};

// Growable string in the arena. Appends extend in place while it is the last allocation.
// Otherwise it moves, and the old bytes stay dead in the arena until reset.
class arena_string_builder {
public:
    explicit arena_string_builder(arena& a) noexcept : m_arena(&a) {}

    bool reserve(size_t n) noexcept
    {
        if (n + 1 <= m_cap) {
            return true;
        }
        return grow(n + 1);
    }

    bool append(char const* p, size_t n) noexcept
    {
        // Invariant: m_size < m_cap once m_data is set. Room for n bytes plus the NUL.
        if (n >= m_cap - m_size) {
            if (n > (SIZE_MAX >> 2) || !grow(m_size + n + 1)) {
                m_failed = true;
                return false;
            }
        }
        memcpy(m_data + m_size, p, n);
        m_size += n;
        m_data[m_size] = '\0';
        return true;
    }
    bool append(arena_string s) noexcept { return append(s.data(), s.size()); }
    template <size_t N>
    bool append(char const (&lit)[N]) noexcept
    {
        return append(lit, N - 1);
    }
    bool push_back(char c) noexcept { return append(&c, 1); }
    bool append_uint(uint64_t v) noexcept
    {
        char tmp[24];
        size_t i = sizeof tmp;
        do {
            tmp[--i] = static_cast<char>('0' + v % 10);
            v /= 10;
        } while (v);
        return append(tmp + i, sizeof tmp - i);
    }

    // Sticky: true once any append ran out of arena.
    bool failed() const noexcept { return m_failed; }
    size_t size() const noexcept { return m_size; }
    char* data() noexcept { return m_data ? m_data : const_cast<char*>(""); }
    arena_string str() const noexcept { return m_data ? arena_string(m_data, m_size) : arena_string(); }

private:
    bool grow(size_t need) noexcept
    {
        size_t cap = m_cap ? m_cap : 64;
        while (cap < need) {
            cap *= 2;
        }
        if (m_data && m_arena->try_extend(m_data, m_cap, cap)) {
            m_cap = cap;
            return true;
        }
        // Can't extend. Take a fresh block; ask only for what is needed if the doubled size won't fit.
        char* d = static_cast<char*>(m_arena->allocate(cap, 1));
        if (!d) {
            cap = need;
            d = static_cast<char*>(m_arena->allocate(cap, 1));
        }
        if (!d) {
            m_failed = true;
            return false;
        }
        if (m_size) {
            memcpy(d, m_data, m_size);
        }
        m_data = d;
        m_cap = cap;
        return true;
    }

    arena* m_arena;
    char* m_data = nullptr;
    size_t m_size = 0;
    size_t m_cap = 0;
    bool m_failed = false;
};

// Standard allocator over an arena. deallocate is a no-op; reset frees all.
// Throws std::bad_alloc when full (aborts when built without exceptions).
template <typename T>
class arena_allocator {
public:
    using value_type = T;

    explicit arena_allocator(arena& a) noexcept : m_arena(&a) {}
    template <typename U>
    arena_allocator(arena_allocator<U> const& o) noexcept : m_arena(o.get_arena())
    {
    }

    T* allocate(size_t n)
    {
        void* p = n <= SIZE_MAX / sizeof(T) ? m_arena->allocate(n * sizeof(T), alignof(T)) : nullptr;
        if (!p) {
#if defined(__cpp_exceptions) || defined(__EXCEPTIONS)
            throw std::bad_alloc();
#else
            std::abort();
#endif
        }
        return static_cast<T*>(p);
    }
    // Memory comes back at reset. Under ASan, touching it before then is reported.
    void deallocate(T* p, size_t n) noexcept
    {
#ifdef AWS_LAMBDA_ARENA_ASAN
        ASAN_POISON_MEMORY_REGION(p, n * sizeof(T));
#else
        (void)p;
        (void)n;
#endif
    }

    arena* get_arena() const noexcept { return m_arena; }

    template <typename U>
    bool operator==(arena_allocator<U> const& o) const noexcept
    {
        return m_arena == o.get_arena();
    }
    template <typename U>
    bool operator!=(arena_allocator<U> const& o) const noexcept
    {
        return m_arena != o.get_arena();
    }

private:
    arena* m_arena;
};

} // namespace lambda_runtime
} // namespace aws

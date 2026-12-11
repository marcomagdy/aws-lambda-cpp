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

#include "aws/lambda-runtime/arena.h"

#include <sys/mman.h>
#include <unistd.h>

#define AWS_LAMBDA_RUNTIME_API __attribute__((visibility("default")))

namespace aws {
namespace lambda_runtime {

static size_t page_size()
{
    static size_t const ps = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    return ps;
}

static size_t round_up(size_t n, size_t to)
{
    return (n + to - 1) / to * to;
}

AWS_LAMBDA_RUNTIME_API
arena::arena(size_t capacity)
{
    if (capacity == 0) {
        return;
    }
    size_t const cap = round_up(capacity, page_size());
    // NORESERVE: address space only. Pages count against memory when touched.
    void* p = mmap(nullptr, cap, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (p == MAP_FAILED) {
        return;
    }
    m_base = static_cast<char*>(p);
    m_capacity = cap;
#ifdef AWS_LAMBDA_ARENA_ASAN
    ASAN_POISON_MEMORY_REGION(m_base, m_capacity);
#endif
}

AWS_LAMBDA_RUNTIME_API
arena::~arena()
{
    if (m_base) {
#ifdef AWS_LAMBDA_ARENA_ASAN
        ASAN_UNPOISON_MEMORY_REGION(m_base, m_capacity);
#endif
        munmap(m_base, m_capacity);
    }
}

AWS_LAMBDA_RUNTIME_API
arena::arena(arena&& o) noexcept
    : m_base(o.m_base), m_capacity(o.m_capacity), m_offset(o.m_offset), m_last(o.m_last), m_high_water(o.m_high_water),
      m_keep(o.m_keep)
{
    o.m_base = nullptr;
    o.m_capacity = o.m_offset = o.m_last = o.m_high_water = 0;
}

AWS_LAMBDA_RUNTIME_API
arena& arena::operator=(arena&& o) noexcept
{
    if (this != &o) {
        this->~arena();
        new (this) arena(static_cast<arena&&>(o));
    }
    return *this;
}

AWS_LAMBDA_RUNTIME_API
void arena::reset() noexcept
{
    if (!m_base) {
        return;
    }
#ifdef AWS_LAMBDA_ARENA_ASAN
    // Alignment gaps are still poisoned. Open the whole used range for the fill.
    ASAN_UNPOISON_MEMORY_REGION(m_base, m_offset);
#endif
#ifndef NDEBUG
    // Make use-after-reset loud in debug builds.
    memset(m_base, 0xDD, m_offset);
#endif
    if (m_high_water > m_keep) {
        size_t const keep = round_up(m_keep, page_size());
        if (m_high_water > keep) {
            madvise(m_base + keep, m_high_water - keep, MADV_DONTNEED);
            m_high_water = keep;
        }
    }
    m_offset = 0;
    m_last = 0;
#ifdef AWS_LAMBDA_ARENA_ASAN
    ASAN_POISON_MEMORY_REGION(m_base, m_capacity);
#endif
}

} // namespace lambda_runtime
} // namespace aws

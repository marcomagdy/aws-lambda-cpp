#include <aws/lambda-runtime/arena.h>
#include <aws/lambda-runtime/runtime.h>
#include "gtest/gtest.h"

#include <string>
#include <unordered_map>
#include <vector>

using namespace aws::lambda_runtime;

TEST(ArenaTest, allocates_aligned_and_bumps)
{
    arena a(1 << 20);
    ASSERT_TRUE(a.valid());
    void* p1 = a.allocate(3, 1);
    void* p2 = a.allocate(8, 16);
    ASSERT_NE(nullptr, p1);
    ASSERT_NE(nullptr, p2);
    EXPECT_EQ(0u, reinterpret_cast<uintptr_t>(p2) % 16);
    EXPECT_GT(p2, p1);
    EXPECT_TRUE(a.owns(p1));
    EXPECT_EQ(24u, a.used()); // 3, padded to 16, plus 8
}

TEST(ArenaTest, returns_null_when_full)
{
    arena a(4096);
    EXPECT_NE(nullptr, a.allocate(4000, 1));
    EXPECT_EQ(nullptr, a.allocate(200, 1));
    EXPECT_EQ(nullptr, a.allocate(SIZE_MAX, 1));
    EXPECT_NE(nullptr, a.allocate(96, 1)); // what is left still works
}

TEST(ArenaTest, zero_capacity_is_invalid)
{
    arena a(0);
    EXPECT_FALSE(a.valid());
    EXPECT_EQ(nullptr, a.allocate(1, 1));
}

TEST(ArenaTest, extends_only_the_last_allocation)
{
    arena a(1 << 20);
    void* p1 = a.allocate(16, 1);
    EXPECT_TRUE(a.try_extend(p1, 16, 64));
    EXPECT_EQ(64u, a.used());
    void* p2 = a.allocate(16, 1);
    EXPECT_FALSE(a.try_extend(p1, 64, 128));
    EXPECT_TRUE(a.try_extend(p2, 16, 32));
    EXPECT_FALSE(a.try_extend(p2, 32, 2u << 20)); // past capacity
}

TEST(ArenaTest, reset_reuses_memory)
{
    arena a(1 << 20);
    void* p1 = a.allocate(100, 1);
    a.reset();
    EXPECT_EQ(0u, a.used());
    EXPECT_EQ(p1, a.allocate(100, 1));
}

TEST(ArenaTest, reset_releases_above_keep_threshold)
{
    arena a(64u << 20);
    a.set_keep_bytes(1u << 20);
    char* p = static_cast<char*>(a.allocate(16u << 20, 1));
    ASSERT_NE(nullptr, p);
    memset(p, 1, 16u << 20);
    EXPECT_EQ(16u << 20, a.high_water());
    a.reset();
    EXPECT_EQ(1u << 20, a.high_water());
}

TEST(ArenaTest, move_transfers_ownership)
{
    arena a(1 << 20);
    void* p = a.allocate(10, 1);
    arena b(std::move(a));
    EXPECT_FALSE(a.valid());
    EXPECT_TRUE(b.owns(p));
    EXPECT_EQ(10u, b.used());
}

TEST(ArenaStringTest, copy_is_nul_terminated)
{
    arena a(1 << 20);
    char const src[] = {'a', 'b', 'c'};
    arena_string s = arena_string::copy(a, src, 3);
    EXPECT_EQ(3u, s.size());
    EXPECT_STREQ("abc", s.c_str());
    EXPECT_TRUE(a.owns(s.data()));
}

TEST(ArenaStringTest, compares_by_value)
{
    arena a(1 << 20);
    arena_string lit("hello");
    arena_string copy = arena_string::copy(a, "hello", 5);
    EXPECT_EQ(lit, copy);
    EXPECT_NE(lit, arena_string("hell"));
    EXPECT_EQ(arena_string(), arena_string(""));
    EXPECT_EQ("hello", copy.to_string());
}

TEST(ArenaStringBuilderTest, grows_in_place_when_last)
{
    arena a(1 << 20);
    arena_string_builder b(a);
    b.append("x");
    char* first = b.data();
    std::string expect = "x";
    for (int i = 0; i < 1000; i++) {
        b.append("abcdefgh");
        expect += "abcdefgh";
    }
    EXPECT_EQ(first, b.data()); // never moved
    EXPECT_EQ(expect, b.str().to_string());
    EXPECT_EQ('\0', b.data()[b.size()]);
}

TEST(ArenaStringBuilderTest, moves_when_not_last)
{
    arena a(1 << 20);
    arena_string_builder b(a);
    b.append("abc");
    a.allocate(1, 1); // b is no longer last
    std::string big(1000, 'z');
    EXPECT_TRUE(b.append(big.data(), big.size()));
    EXPECT_EQ("abc" + big, b.str().to_string());
}

TEST(ArenaStringBuilderTest, failure_is_sticky)
{
    arena a(4096);
    arena_string_builder b(a);
    std::string big(8192, 'z');
    EXPECT_FALSE(b.append(big.data(), big.size()));
    EXPECT_TRUE(b.failed());
    EXPECT_TRUE(b.append("ok"));
    EXPECT_TRUE(b.failed());
}

TEST(ArenaStringBuilderTest, appends_numbers)
{
    arena a(1 << 20);
    arena_string_builder b(a);
    b.append_uint(0);
    b.push_back(',');
    b.append_uint(18446744073709551615ull);
    EXPECT_EQ("0,18446744073709551615", b.str().to_string());
}

TEST(ArenaAllocatorTest, works_with_std_containers)
{
    arena a(1 << 20);
    std::vector<int, arena_allocator<int>> v{arena_allocator<int>(a)};
    for (int i = 0; i < 1000; i++) {
        v.push_back(i);
    }
    EXPECT_EQ(999, v.back());
    EXPECT_TRUE(a.owns(v.data()));

    using pair_alloc = arena_allocator<std::pair<arena_string const, int>>;
    std::unordered_map<arena_string, int, arena_string_hash, std::equal_to<arena_string>, pair_alloc> m(
        0, arena_string_hash(), std::equal_to<arena_string>(), pair_alloc(a));
    m[arena_string("a")] = 1;
    m[arena_string::copy(a, "a", 1)] += 1;
    EXPECT_EQ(1u, m.size());
    EXPECT_EQ(2, m[arena_string("a")]);
}

TEST(ArenaInvocationResponseTest, failure_matches_heap_failure)
{
    arena a(1 << 20);
    char const* msg = "bad \"quote\" \\ and\nnewline\x01";
    char const* type = "Error\tType";
    auto heap = invocation_response::failure(msg, type);
    auto ar = arena_invocation_response::failure(a, arena_string(msg, strlen(msg)), arena_string(type, strlen(type)));
    EXPECT_FALSE(ar.is_success());
    EXPECT_EQ(heap.get_payload(), ar.get_payload().to_string());
    EXPECT_EQ(heap.get_content_type(), ar.get_content_type().to_string());
}

TEST(ArenaInvocationResponseTest, failure_when_arena_full_still_reports)
{
    arena a(4096);
    a.allocate(4096, 1);
    auto ar = arena_invocation_response::failure(a, "boom", "Error");
    EXPECT_FALSE(ar.is_success());
    EXPECT_NE(std::string::npos, ar.get_payload().to_string().find("Runtime.ArenaExhausted"));
}

#ifdef AWS_LAMBDA_ARENA_ASAN
TEST(ArenaAsanTest, use_after_reset_is_reported)
{
    EXPECT_DEATH(
        {
            arena a(1 << 20);
            char* p = static_cast<char*>(a.allocate(16, 1));
            a.reset();
            p[0] = 'x';
        },
        "use-after-poison");
}
#endif

// The bench handlers must do the same work in each flavour. Otherwise the numbers lie.
#include "../../bench/handlers.h"
#include "../../bench/mock_runtime_api.h"

TEST(BenchHandlersTest, work_output_is_identical_across_flavours)
{
    for (size_t n : {1u, 64u, 4096u, 100000u}) {
        std::string const payload = bench::make_payload(n);
        invocation_request req;
        req.payload = payload;
        std::string const expect = bench::legacy_work(req).get_payload();

        arena a(64u << 20);
        arena_invocation_request areq;
        areq.payload = arena_string::copy(a, payload.data(), payload.size());
        EXPECT_EQ(expect, bench::heap_work(areq, a).get_payload().to_string()) << n;
        EXPECT_EQ(expect, bench::arena_work(areq, a).get_payload().to_string()) << n;
    }
}

// SPDX-License-Identifier: Apache-2.0
#include <Pace/Platform/AllocatorPolicy.hpp>

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstring>
#include <fstream>
#include <memory>
#include <ranges>
#include <vector>

#if defined(__has_feature)
    #if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
        #define PACE_ALLOCATOR_REPLACED 1
    #endif
#endif
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    #define PACE_ALLOCATOR_REPLACED 1
#endif

#if defined(__GLIBC__) && !defined(PACE_ALLOCATOR_REPLACED)
    #include <unistd.h>

namespace
{

/// @return This process's resident bytes, from `/proc/self/statm`; zero where it cannot be read.
[[nodiscard]] std::size_t ResidentBytes()
{
    std::ifstream statm { "/proc/self/statm" };
    std::size_t sizePages = 0;
    std::size_t residentPages = 0;
    statm >> sizePages >> residentPages;
    return residentPages * static_cast<std::size_t>(sysconf(_SC_PAGESIZE));
}

} // namespace
#endif

TEST_CASE("A pinned large-allocation threshold gives a freed cache value's pages back at once", "[platform][allocator]")
{
#if !defined(__GLIBC__) || defined(PACE_ALLOCATOR_REPLACED)
    SKIP("the policy is glibc's, and a sanitizer replaces glibc's allocator");
#else
    REQUIRE(Pace::PinLargeAllocationThreshold().has_value());

    // A cache's churn in miniature: values of a MiB, each evicted while its neighbours stay. glibc's DYNAMIC
    // threshold moved every value after the first freed one into an arena, where an evicted value between two live
    // ones is a hole the arena keeps -- resident, and charged to nobody.
    constexpr std::size_t Value = std::size_t { 1024 } * 1024;
    constexpr std::size_t Pairs = 64;
    std::vector<std::unique_ptr<std::byte[]>> evicted;
    std::vector<std::unique_ptr<std::byte[]>> kept;
    for ([[maybe_unused]] auto const pair: std::views::iota(std::size_t { 0 }, Pairs))
    {
        evicted.push_back(std::make_unique<std::byte[]>(Value));
        kept.push_back(std::make_unique<std::byte[]>(Value));
        std::memset(evicted.back().get(), 1, Value);
        std::memset(kept.back().get(), 1, Value);
    }
    auto const before = ResidentBytes();
    REQUIRE(before > 0);
    evicted.clear();
    auto const after = ResidentBytes();

    INFO("resident before " << before << ", after evicting " << Pairs << " MiB: " << after);
    CHECK(before - after >= Pairs * Value * 3 / 4);
#endif
}

TEST_CASE("Every allocator policy fault is described", "[platform][allocator]")
{
    for (auto const fault: { Pace::AllocatorPolicyFault::NotGlibc, Pace::AllocatorPolicyFault::Refused })
        CHECK_FALSE(Pace::DescribeAllocatorPolicyFault(fault).empty());
}

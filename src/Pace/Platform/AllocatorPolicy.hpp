// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstddef>
#include <cstdint>
#include <expected>
#include <string>

namespace Pace
{

/// The size from which every heap block gets a mapping of its own, so freeing it returns its pages to the
/// operating system at once: 256 KiB.
///
/// **Why a long-running node pins it.** glibc's malloc serves a block at or above `M_MMAP_THRESHOLD` from its own
/// mapping, but by default it RAISES that threshold to the size of every such block freed (up to 32 MiB), so after
/// the first cached object is evicted every later one comes from a heap arena instead -- and an arena returns
/// memory only from its top. A cache that churns objects of a few hundred KiB to a few MiB across reactor threads
/// then keeps the holes: measured with 16 threads churning a 1 GiB LRU of such values, 2.2 GiB resident by default,
/// 1.04 GiB with the threshold pinned here. A node with an 8 GiB memory tier read 12.3 GiB resident after a day.
///
/// Setting the threshold explicitly also turns off glibc's dynamic adjustment of it and of the trim threshold, which
/// is the point. Below 256 KiB the arenas keep serving the many small allocations, where a mapping each would cost.
inline constexpr std::size_t LargeAllocationThresholdBytes = std::size_t { 256 } * 1024;

/// Why the allocator policy could not be applied.
enum class AllocatorPolicyFault : std::uint8_t
{
    NotGlibc, ///< The allocator is not glibc's, which has its own return policy (or none to set).
    Refused,  ///< glibc refused the setting.
};

/// Pin glibc's large-allocation threshold at `LargeAllocationThresholdBytes` for the whole process.
///
/// Process-wide, so it belongs to an executable's `main`, before its threads start; idempotent.
/// @return Nothing on success, or why it was not applied -- never fatal: the process only keeps more memory.
[[nodiscard]] std::expected<void, AllocatorPolicyFault> PinLargeAllocationThreshold() noexcept;

/// @param fault A fault `PinLargeAllocationThreshold` returned.
/// @return A sentence saying what it means for the process.
[[nodiscard]] std::string DescribeAllocatorPolicyFault(AllocatorPolicyFault fault);

} // namespace Pace

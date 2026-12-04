// SPDX-License-Identifier: Apache-2.0
#include <Pace/Platform/AllocatorPolicy.hpp>

#if defined(__GLIBC__)
    #include <malloc.h>
#endif

#include <limits>

namespace Pace
{

std::expected<void, AllocatorPolicyFault> PinLargeAllocationThreshold() noexcept
{
#if defined(__GLIBC__)
    static_assert(LargeAllocationThresholdBytes <= static_cast<std::size_t>(std::numeric_limits<int>::max()));
    if (mallopt(M_MMAP_THRESHOLD, static_cast<int>(LargeAllocationThresholdBytes)) != 1)
        return std::unexpected(AllocatorPolicyFault::Refused);
    return {};
#else
    return std::unexpected(AllocatorPolicyFault::NotGlibc);
#endif
}

std::string DescribeAllocatorPolicyFault(AllocatorPolicyFault fault)
{
    switch (fault)
    {
        case AllocatorPolicyFault::NotGlibc:
            return "this allocator is not glibc's, so its return policy is left as it is";
        case AllocatorPolicyFault::Refused:
            return "glibc refused to pin its large-allocation threshold, so freed cache values may stay resident";
    }
    return "unknown allocator policy fault";
}

} // namespace Pace

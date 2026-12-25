// Copyright 2024 The TCMalloc Authors
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     https://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#ifndef TCMALLOC_INTERNAL_MEMORY_TAG_H_
#define TCMALLOC_INTERNAL_MEMORY_TAG_H_

#include <algorithm>
#include <cstdint>

#include "absl/strings/string_view.h"
#include "tcmalloc/internal/config.h"
#include "tcmalloc/internal/logging.h"

GOOGLE_MALLOC_SECTION_BEGIN
namespace tcmalloc::tcmalloc_internal {

enum class MemoryTag : uint8_t {
  // Sampled (infrequently allocated) and cold (infrequently accessed) memory
  kSampledOrCold = 0x0,
  kSampledOrColdP1 = kSanitizerAddressSpace ? 0xf8 : 0x1,
  // Normal memory, NUMA or security partition 0
  kNormalP0 = kSanitizerAddressSpace ? 0x1 : 0x4,
  // Normal memory, NUMA or security partition 1
  kNormalP1 = kSanitizerAddressSpace ? 0xff : 0x6,
  // Normal memory
  kNormal = kNormalP0,
  // GWP-ASan guarded allocations.  Only the guarded page pool uses this tag,
  // so the sized-free fast path excludes guarded pointers, which may be
  // right-aligned in their page, with the tag check alone.
  kGuarded = 0x2,
  // Metadata
  kMetadata = 0x3,
};

inline constexpr uintptr_t kTagShift = std::min(kAddressBits - 4, 42);
inline constexpr uintptr_t kTagMask =
    uintptr_t{kSanitizerAddressSpace ? 0x3 : 0x7} << kTagShift;
inline constexpr uintptr_t kNormalTagMask =
    uintptr_t{kSanitizerAddressSpace ? 0x3 : 0x5} << kTagShift;
// The tag bits set in kSampledOrCold or kSampledOrColdP1. A pointer has one of
// the two tags iff it has no other tag bits set, which holds because
// kSampledOrCold is 0 and the two tags differ in at most one tag bit.
inline constexpr uintptr_t kSampledOrColdTagBits =
    ((static_cast<uintptr_t>(MemoryTag::kSampledOrCold) |
      static_cast<uintptr_t>(MemoryTag::kSampledOrColdP1))
     << kTagShift) &
    kTagMask;
static_assert(static_cast<uintptr_t>(MemoryTag::kSampledOrCold) == 0);
static_assert((kSampledOrColdTagBits & (kSampledOrColdTagBits - 1)) == 0);

// Linux/AArch64 kernels built with CONFIG_ARM64_VA_BITS=39 or 42 have no
// addresses at or above 2^kTagShift, so the tag is in lower bits there.  On
// kernels with more address bits, SystemAllocator only uses addresses at or
// above 2^kTagShift.  This way, the address itself tells where its tag is.
#if defined(__aarch64__)
inline constexpr bool kLowTagsSupported = !kSanitizerAddressSpace;
#else
inline constexpr bool kLowTagsSupported = false;
#endif
inline constexpr uintptr_t kLowTagShift = 36;
static_assert(!kLowTagsSupported ||
              (kTagMask >> (kTagShift - kLowTagShift)) < uintptr_t{1} << 39);

[[nodiscard]] constexpr bool HasLowTag(uintptr_t addr) {
  return kLowTagsSupported && (addr >> kTagShift) == 0;
}

// Copies the tag of a low address to the kTagMask bits, which are 0 there.
// Returns all other addresses as is.
[[nodiscard]] constexpr uintptr_t WithHighTag(uintptr_t addr) {
  if (HasLowTag(addr)) addr |= (addr << (kTagShift - kLowTagShift)) & kTagMask;
  return addr;
}

[[nodiscard]] inline MemoryTag GetMemoryTag(const void* ptr) {
  return static_cast<MemoryTag>(
      (WithHighTag(reinterpret_cast<uintptr_t>(ptr)) & kTagMask) >> kTagShift);
}

[[nodiscard]] inline bool IsNormalMemory(const void* ptr) {
  // This is slightly faster than checking kNormalP0/P1 separately.
  static_assert((static_cast<uint8_t>(MemoryTag::kNormalP0) &
                 (static_cast<uint8_t>(MemoryTag::kSampledOrCold) |
                  static_cast<uint8_t>(MemoryTag::kSampledOrColdP1))) == 0);
  bool res = (WithHighTag(reinterpret_cast<uintptr_t>(ptr)) & kNormalTagMask) ==
             (static_cast<uintptr_t>(MemoryTag::kNormal) << kTagShift);
  TC_ASSERT(res == (GetMemoryTag(ptr) == MemoryTag::kNormalP0 ||
                    GetMemoryTag(ptr) == MemoryTag::kNormalP1),
            "ptr=%p res=%d tag=%d", ptr, res,
            static_cast<int>(GetMemoryTag(ptr)));
  return res;
}

[[nodiscard]] inline bool IsSampledOrColdMemory(MemoryTag tag) {
  return tag == MemoryTag::kSampledOrCold || tag == MemoryTag::kSampledOrColdP1;
}

[[nodiscard]] inline bool IsSampledOrColdMemory(const void* ptr) {
  // This is slightly faster than checking kSampledOrCold/P1 separately.
  bool res = (WithHighTag(reinterpret_cast<uintptr_t>(ptr)) & kTagMask &
              ~kSampledOrColdTagBits) == 0;
  TC_ASSERT(res == IsSampledOrColdMemory(GetMemoryTag(ptr)),
            "ptr=%p res=%d tag=%d", ptr, res,
            static_cast<int>(GetMemoryTag(ptr)));
  return res;
}

[[nodiscard]] inline bool IsGuardedMemory(const void* ptr) {
  return GetMemoryTag(ptr) == MemoryTag::kGuarded;
}

// The bit tests in IsNormalMemory() and IsSampledOrColdMemory() must reject
// kGuarded.
static_assert((static_cast<uint8_t>(MemoryTag::kGuarded) &
               static_cast<uint8_t>(MemoryTag::kNormal)) == 0);
static_assert((static_cast<uint8_t>(MemoryTag::kGuarded) &
               ~static_cast<uint8_t>(MemoryTag::kSampledOrColdP1)) != 0);

[[nodiscard]] absl::string_view MemoryTagToLabel(MemoryTag tag);

}  // namespace tcmalloc::tcmalloc_internal
GOOGLE_MALLOC_SECTION_END

#endif  // TCMALLOC_INTERNAL_MEMORY_TAG_H_

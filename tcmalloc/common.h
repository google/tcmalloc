// Copyright 2019 The TCMalloc Authors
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
//
// Common definitions for tcmalloc code.

#ifndef TCMALLOC_COMMON_H_
#define TCMALLOC_COMMON_H_

#include <stddef.h>
#include <stdint.h>

#include <algorithm>
#include <cerrno>
#include <limits>
#include <new>
#include <type_traits>

#include "absl/base/internal/spinlock.h"
#include "absl/base/optimization.h"
#include "absl/numeric/bits.h"
#include "absl/strings/string_view.h"
#include "tcmalloc/internal/config.h"
#include "tcmalloc/internal/delay_injection.h"
#include "tcmalloc/internal/logging.h"
#include "tcmalloc/internal/memory_tag.h"
#include "tcmalloc/internal/optimization.h"
#include "tcmalloc/internal/range_tracker.h"
#include "tcmalloc/malloc_extension.h"

GOOGLE_MALLOC_SECTION_BEGIN
namespace tcmalloc {
namespace tcmalloc_internal {

static_assert(sizeof(void*) == 8);

//-------------------------------------------------------------------
// Configuration
//-------------------------------------------------------------------

// There are four different models for tcmalloc which are created by defining a
// set of constant variables differently:
//
// DEFAULT:
//   The default configuration strives for good performance while trying to
//   minimize fragmentation.  It uses a smaller page size to reduce
//   fragmentation, but allocates per-thread and per-cpu capacities similar to
//   TCMALLOC_INTERNAL_32K_PAGES / TCMALLOC_INTERNAL_256K_PAGES.
//
// TCMALLOC_INTERNAL_32K_PAGES:
//   Larger page sizes (32KB) increase the bookkeeping granularity used by
//   TCMalloc for its allocations.  This can reduce PageMap size and traffic to
//   the innermost cache (the page heap), but can increase memory footprints. As
//   TCMalloc will not reuse a page for a different allocation size until the
//   entire page is deallocated, this can be a source of increased memory
//   fragmentation.
//
//   Historically, larger page sizes improved lookup performance for the
//   pointer-to-size lookup in the PageMap that was part of the critical path.
//   With most deallocations leveraging C++14's sized delete feature
//   (https://isocpp.org/files/papers/n3778.html), this optimization is less
//   significant.
//
// TCMALLOC_INTERNAL_256K_PAGES
//   This configuration uses an even larger page size (256KB) as the unit of
//   accounting granularity.
//
// TCMALLOC_INTERNAL_SMALL_BUT_SLOW:
//   Used for situations where minimizing the memory footprint is the most
//   desirable attribute, even at the cost of performance.
//
// The constants that vary between models are:
//
//   kPageShift - Shift amount used to compute the page size.
//   kNumBaseClasses - Number of size classes serviced by bucket allocators
//   kMaxSize - Maximum size serviced by bucket allocators (thread/cpu/central)
//   kMinThreadCacheSize - The minimum size in bytes of each ThreadCache.
//   kMaxThreadCacheSize - The maximum size in bytes of each ThreadCache.
//   kDefaultOverallThreadCacheSize - The maximum combined size in bytes of all
//     ThreadCaches for an executable.
//   kStealAmount - The number of bytes one ThreadCache will steal from another
//     when the first ThreadCache is forced to Scavenge(), delaying the next
//     call to Scavenge for this thread.
//   kDefaultProfileSamplingInterval - Bytes between sampled allocations.

// Older configurations had their own customized macros.  Convert them into
// a page-shift parameter that is checked below.

#ifndef TCMALLOC_PAGE_SHIFT
#ifdef TCMALLOC_INTERNAL_SMALL_BUT_SLOW
#define TCMALLOC_PAGE_SHIFT 12
#elif defined(TCMALLOC_INTERNAL_256K_PAGES)
#define TCMALLOC_PAGE_SHIFT 18
#elif defined(TCMALLOC_INTERNAL_32K_PAGES)
#define TCMALLOC_PAGE_SHIFT 15
#else
#define TCMALLOC_PAGE_SHIFT 13
#endif
#else
#error "TCMALLOC_PAGE_SHIFT is an internal macro!"
#endif

#if defined(TCMALLOC_INTERNAL_SMALL_BUT_SLOW) + \
        defined(TCMALLOC_INTERNAL_8K_PAGES) +   \
        defined(TCMALLOC_INTERNAL_256K_PAGES) + \
        defined(TCMALLOC_INTERNAL_32K_PAGES) >  \
    1
#error "At most 1 variant configuration must be used."
#endif

#if TCMALLOC_PAGE_SHIFT == 12
inline constexpr size_t kPageShift = 12;
#if defined(__cpp_aligned_new) && __STDCPP_DEFAULT_NEW_ALIGNMENT__ <= 8
inline constexpr size_t kNumBaseClasses = 80;
#else
inline constexpr size_t kNumBaseClasses = 68;
#endif
inline constexpr bool kHasColdClasses = false;
inline constexpr size_t kMaxSize = 8 << 10;
inline constexpr int64_t kMinThreadCacheSize = 4 * 1024;
inline constexpr size_t kMaxThreadCacheSize = 64 * 1024;
inline constexpr size_t kMaxCpuCacheSize = 10 * 1024;
inline constexpr size_t kDefaultOverallThreadCacheSize = kMaxThreadCacheSize;
inline constexpr size_t kStealAmount = kMinThreadCacheSize;
#elif TCMALLOC_PAGE_SHIFT == 15
inline constexpr size_t kPageShift = 15;
inline constexpr size_t kNumBaseClasses = 85;
inline constexpr bool kHasColdClasses = true;
inline constexpr size_t kMaxSize = 256 * 1024;
inline constexpr int64_t kMinThreadCacheSize = kMaxSize * 2;
inline constexpr size_t kMaxThreadCacheSize = 4 << 20;
inline constexpr size_t kMaxCpuCacheSize = 1.5 * 1024 * 1024;
inline constexpr size_t kDefaultOverallThreadCacheSize =
    8u * kMaxThreadCacheSize;
inline constexpr size_t kStealAmount = 1 << 16;
#elif TCMALLOC_PAGE_SHIFT == 18
inline constexpr size_t kPageShift = 18;
inline constexpr size_t kNumBaseClasses = 85;
inline constexpr bool kHasColdClasses = true;
inline constexpr size_t kMaxSize = 256 * 1024;
inline constexpr int64_t kMinThreadCacheSize = kMaxSize * 2;
inline constexpr size_t kMaxThreadCacheSize = 4 << 20;
inline constexpr size_t kMaxCpuCacheSize = 1.5 * 1024 * 1024;
inline constexpr size_t kDefaultOverallThreadCacheSize =
    8u * kMaxThreadCacheSize;
inline constexpr size_t kStealAmount = 1 << 16;
#elif TCMALLOC_PAGE_SHIFT == 13
inline constexpr size_t kPageShift = 13;
inline constexpr size_t kNumBaseClasses = 85;
inline constexpr bool kHasColdClasses = true;
inline constexpr size_t kMaxSize = 256 * 1024;
inline constexpr int64_t kMinThreadCacheSize = kMaxSize * 2;
inline constexpr size_t kMaxThreadCacheSize = 4 << 20;
inline constexpr size_t kMaxCpuCacheSize = 1.5 * 1024 * 1024;
inline constexpr size_t kDefaultOverallThreadCacheSize =
    8u * kMaxThreadCacheSize;
inline constexpr size_t kStealAmount = 1 << 16;
#else
#error "Unsupported TCMALLOC_PAGE_SHIFT value!"
#endif

inline constexpr size_t kDefaultProfileSamplingInterval = 2 << 20;

// Disable NUMA awareness under Sanitizers to avoid failing to mmap memory.
#if defined(TCMALLOC_INTERNAL_NUMA_AWARE)
inline constexpr size_t kNumaPartitions = kSanitizerAddressSpace ? 1 : 2;
inline constexpr size_t kSecurityPartitions = 1;
#else
inline constexpr size_t kNumaPartitions = 1;
inline constexpr size_t kSecurityPartitions = kSanitizerAddressSpace ? 1 : 2;
#endif

inline constexpr size_t kNormalPartitions =
    kNumaPartitions * kSecurityPartitions;
static_assert(kNormalPartitions <= 2,
              "Error: There can be at most 2 normal partitions.");

// We have copies of kNumBaseClasses size classes for each NUMA node or
// security partition, followed by any cold classes.
inline constexpr size_t kColdClassesStart = kNumBaseClasses * kNormalPartitions;
inline constexpr size_t kNumClasses =
    kColdClassesStart + (kHasColdClasses ? kNumBaseClasses : 0);

// Size classes are often stored as uint32_t values, but there are some
// situations where we need to store a size class with as compact a
// representation as possible (e.g. in PageMap). We make sure that we
// don't choose so many size classes that we need to go to uint16_t
// (which would bloat the PageMap leaf by ~10%).
constexpr size_t kMaxClass = kNumClasses - 1;
using CompactSizeClass = uint8_t;
static_assert(kMaxClass <= std::numeric_limits<CompactSizeClass>::max());

// Minimum/maximum number of batches in TransferCache per size class.
// Actual numbers depends on a number of factors, see TransferCache::Init
// for details.
inline constexpr size_t kMinObjectsToMove = 2;
inline constexpr size_t kMaxObjectsToMove = 128;

inline constexpr size_t kPageSize = 1 << kPageShift;
using PageBitmap = Bitmap<kHugePageSize / kPageSize>;

inline constexpr std::align_val_t kAlignment{8};
// log2 (kAlignment)
inline constexpr size_t kAlignmentShift =
    absl::bit_width(static_cast<size_t>(kAlignment) - 1u);

// The number of times that a deallocation can cause a freelist to
// go over its max_length() before shrinking max_length().
inline constexpr int kMaxOverages = 3;

// Maximum length we allow a per-thread free-list to have before we
// move objects from it into the corresponding transfer cache.  We
// want this big to avoid locking the transfer cache too often.  It
// should not hurt to make this list somewhat big because the
// scavenging code will shrink it down when its contents are not in use.
inline constexpr size_t kMaxDynamicFreeListLength = 8192;

// TODO: b/529739215 - After merging cold and sampled heaps, this can be
// removed.
[[nodiscard]] constexpr bool ColdFeatureActive() { return kHasColdClasses; }

[[nodiscard]] constexpr bool IsColdSizeClass(unsigned size_class) {
  return kHasColdClasses && (size_class >= kColdClassesStart);
}

#if !defined(TCMALLOC_INTERNAL_SMALL_BUT_SLOW)
inline constexpr size_t kMinMmapAlloc = 1 << 30;  // mmap() in 1GiB ranges.
#else
// mmap() in units of 32MiB. This is a multiple of huge page size for
// both x86 (2MiB) and Power (16MiB)
inline constexpr size_t kMinMmapAlloc = 32 << 20;
#endif

static_assert(
    kMinMmapAlloc % kHugePageSize == 0,
    "Minimum mmap allocation size is not a multiple of the huge page size");

enum class AllocationAccess {
  kHot,
  kCold,
};

// new[] allocations are indistinguishable from new allocations at
// deallocation (operator delete[] aliases operator delete) and are treated
// identically everywhere except in profiles.
[[nodiscard]] constexpr bool IsNew(AllocationType type) {
  return type == AllocationType::New || type == AllocationType::NewArray;
}

[[nodiscard]] inline MemoryTag MultiNormalTag(size_t partition) {
  switch (partition) {
    case 0:
      return MemoryTag::kNormalP0;
    case 1:
      return MemoryTag::kNormalP1;
    default:
      ASSUME(false);
      __builtin_unreachable();
  }
}

[[nodiscard]] inline size_t PartitionFromPointer(const void* ptr) {
  if constexpr (kNormalPartitions == 1) {
    return 0;
  }

  switch (GetMemoryTag(ptr)) {
    case MemoryTag::kNormalP1:
      return 1;
    case MemoryTag::kSampledOrColdP1:
      // Only sampled allocations of security partition 1 under kFull heap
      // partitioning are tagged kSampledOrColdP1.
      return 1;
    default:
      return 0;
  }
}

// TODO: b/470136917 - Investigate if we can beautify this by avoiding two
// PartitionFromPointer functions.
[[nodiscard]] inline size_t PartitionFromPointerFast(void* ptr) {
  TC_ASSERT(GetMemoryTag(ptr) == MemoryTag::kNormal ||
            GetMemoryTag(ptr) == MemoryTag::kNormalP1);
  static_assert((static_cast<uint8_t>(MemoryTag::kNormal) & 2) == 0);
  static_assert((static_cast<uint8_t>(MemoryTag::kNormalP1) & 2) == 2);
  if constexpr (kNormalPartitions == 1) {
    return 0;
  }
  // Pointers with low tags don't get to the deallocation fast path.
  const uintptr_t uptr = reinterpret_cast<uintptr_t>(ptr);
  TC_ASSERT(!HasLowTag(uptr));
  const auto tag = static_cast<MemoryTag>((uptr & kTagMask) >> kTagShift);
  return !!(static_cast<size_t>(tag) & 2);
}

// Linker initialized, so this lock can be accessed at any time.
// Note: `CpuCache::ResizeInfo::lock` must be taken before the `pageheap_lock`
// if both are going to be held simultaneously.
#ifndef TCMALLOC_INTERNAL_LEGACY_LOCKING2
ABSL_CACHELINE_ALIGNED
#endif
extern absl::base_internal::SpinLock pageheap_lock;

class ABSL_SCOPED_LOCKABLE PageHeapSpinLockHolder {
 public:
  // TODO(b/29448043): Remove latency injection.
  PageHeapSpinLockHolder() ABSL_EXCLUSIVE_LOCK_FUNCTION(pageheap_lock) {
#ifdef TCMALLOC_INTERNAL_LATENCY_INJECTION
    ScopedDelay delay(ScopedDelay::page_heap_delay);
#endif
  }
  ~PageHeapSpinLockHolder() ABSL_UNLOCK_FUNCTION() = default;

 private:
  AllocationGuardSpinLockHolder lock_{pageheap_lock};
};

// Evaluates a/b, avoiding division by zero.
[[nodiscard]] inline double safe_div(double a, double b) {
  if (b == 0) {
    return 0.;
  } else {
    return a / b;
  }
}

}  // namespace tcmalloc_internal
}  // namespace tcmalloc
GOOGLE_MALLOC_SECTION_END

#endif  // TCMALLOC_COMMON_H_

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

#ifndef TCMALLOC_PAGE_ALLOCATOR_H_
#define TCMALLOC_PAGE_ALLOCATOR_H_

#include <stddef.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <utility>

#include "absl/base/attributes.h"
#include "absl/base/nullability.h"
#include "absl/base/thread_annotations.h"
#include "absl/strings/string_view.h"
#include "absl/time/time.h"
#include "absl/types/span.h"
#include "tcmalloc/common.h"
#include "tcmalloc/huge_page_aware_allocator.h"
#include "tcmalloc/internal/allocation_guard.h"
#include "tcmalloc/internal/config.h"
#include "tcmalloc/internal/logging.h"
#include "tcmalloc/internal/memory_tag.h"
#include "tcmalloc/internal/optimization.h"
#include "tcmalloc/internal/page_allocator_hooks.h"
#include "tcmalloc/internal/pageflags.h"
#include "tcmalloc/internal/residency.h"
#include "tcmalloc/page_allocator_interface.h"
#include "tcmalloc/pages.h"
#include "tcmalloc/parameters.h"
#include "tcmalloc/span.h"
#include "tcmalloc/static_forwarder.h"
#include "tcmalloc/stats.h"

GOOGLE_MALLOC_SECTION_BEGIN
namespace tcmalloc {
namespace tcmalloc_internal {

// Hoisted out of PageAllocatorImpl so that TCMallocStats can name it without
// instantiating PageAllocatorImpl<StaticForwarder<...>>.
struct PageAllocatorPeakStats {
  size_t backed_bytes;
  size_t sampled_application_bytes;
};

// PageAllocatorImpl is templated on its Forwarder so that its inline members,
// which instantiate HugePageAwareAllocator<Forwarder>, are only instantiated
// where they are used.  StaticForwarder's members dereference Static, which is
// incomplete in this header.
//
// The out-of-line members are explicitly instantiated in page_allocator.cc for
// StaticForwarder.  Their declarations carry GOOGLE_MALLOC_SECTION:  neither
// GOOGLE_MALLOC_SECTION_BEGIN's `#pragma clang section` nor a section attribute
// on the out-of-line definition reaches the explicitly instantiated members.
// There is deliberately no matching `extern template`:  an explicit
// instantiation declaration marks HugePageAwareAllocator's vtable used,
// instantiating its virtual members (and StaticForwarder's) here.
template <typename Forwarder>
class PageAllocatorImpl {
 public:
  GOOGLE_MALLOC_SECTION PageAllocatorImpl();
  ~PageAllocatorImpl() = default;
  // Allocate a run of at least "n" pages.  The actual allocated page count is
  // returned in `AllocationState::r.n` and must be preserved for `Delete`.
  // Returns zero if out of memory.  Caller should not pass "n == 0" -- instead,
  // n should have been rounded up already.
  //
  // Any address in the returned range is guaranteed to satisfy
  // GetMemoryTag(addr) == "tag".
  using AllocationState = PageAllocatorInterface::AllocationState;
  [[nodiscard]] AllocationState New(Length n, SpanAllocInfo span_alloc_info,
                                    MemoryTag tag)
      ABSL_LOCKS_EXCLUDED(pageheap_lock);

  // As New, but the returned span is aligned to a <align>-page boundary.
  // <align> must be a power of two.
  [[nodiscard]] AllocationState NewAligned(Length n, Length align,
                                           SpanAllocInfo span_alloc_info,
                                           MemoryTag tag)
      ABSL_LOCKS_EXCLUDED(pageheap_lock);

  // Returns the number of pages that a request of `n` pages will actually
  // allocate, accounting for any page-heap rounding policy.  Does not take a
  // MemoryTag because all partitions share the same rounding policy.
  [[nodiscard]] Length AllocatedPages(Length n) const;

  // Delete the span "[p, p+n-1]".
  // REQUIRES: span was returned by earlier call to New() with the same value of
  //           "tag" and has not yet been deleted.
  void Delete(PageAllocatorInterface::AllocationState s, MemoryTag tag,
              SpanAllocInfo span_alloc_info)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);

  [[nodiscard]] BackingStats stats() const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);

  void GetSmallSpanStats(SmallSpanStats* result) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);

  void GetLargeSpanStats(LargeSpanStats* result) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);

  // Try to release at least num_pages for reuse by the OS.  Returns
  // the actual number of pages released, which may be less than
  // num_pages if there weren't enough pages to release. The result
  // may also be larger than num_pages since page_heap might decide to
  // release one large range instead of fragmenting it into two
  // smaller released and unreleased ranges.
  [[nodiscard]] Length ReleaseAtLeastNPages(Length num_pages,
                                            PageReleaseReason reason)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);

  // Returns the number of pages that have been released, combined across all
  // child PageAllocatorInterface implementations.
  [[nodiscard]] PageReleaseStats GetReleaseStats() const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);

  [[nodiscard]] std::optional<HugePageAllocationStatus> GetPageAllocationStatus(
      HugePage hp, MemoryTag tag) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock) {
    switch (tag) {
      case MemoryTag::kNormalP1:
        if (active_partitions() <= 1) {
          return std::nullopt;
        }
        ABSL_FALLTHROUGH_INTENDED;
      case MemoryTag::kSampledOrColdP1:
        if (tag == MemoryTag::kSampledOrColdP1 && !sampled_partition_active_) {
          return std::nullopt;
        }
        ABSL_FALLTHROUGH_INTENDED;
      case MemoryTag::kNormal:
      case MemoryTag::kSampledOrCold:
        return impl(tag)->GetPageAllocationStatus(hp);
      case MemoryTag::kGuarded:
      case MemoryTag::kMetadata:
        return std::nullopt;
    }
    return std::nullopt;
  }

  // Prints stats about the page heap to *out.
  void Print(Printer& out, MemoryTag tag, PageFlagsBase& pageflags)
      ABSL_LOCKS_EXCLUDED(pageheap_lock);
  void PrintInPbtxt(PbtxtRegion& region, MemoryTag tag,
                    PageFlagsBase& pageflags)
      ABSL_LOCKS_EXCLUDED(pageheap_lock);

  enum LimitKind { kSoft, kHard, kNumLimits };
  void set_limit(size_t limit, LimitKind limit_kind)
      ABSL_LOCKS_EXCLUDED(pageheap_lock);
  [[nodiscard]] int64_t limit(LimitKind limit_kind) const
      ABSL_LOCKS_EXCLUDED(pageheap_lock) {
    TC_ASSERT_LT(limit_kind, kNumLimits);
    PageHeapSpinLockHolder h;
    return limits_[limit_kind];
  }

  [[nodiscard]] int64_t limit_hits(LimitKind limit_kind) const
      ABSL_LOCKS_EXCLUDED(pageheap_lock);

  [[nodiscard]] int64_t successful_shrinks_after_limit_hit(
      LimitKind limit_kind) const ABSL_LOCKS_EXCLUDED(pageheap_lock);

  struct LimitStats {
    size_t soft_limit_bytes;
    size_t hard_limit_bytes;
    int64_t soft_limit_hits;
    int64_t hard_limit_hits;
    int64_t successful_shrinks_after_soft_limit_hit;
    int64_t successful_shrinks_after_hard_limit_hit;
  };
  [[nodiscard]] LimitStats GetLimitStats() const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock) {
    return LimitStats{
        .soft_limit_bytes = limits_[kSoft],
        .hard_limit_bytes = limits_[kHard],
        .soft_limit_hits = limit_hits_[kSoft],
        .hard_limit_hits = limit_hits_[kHard],
        .successful_shrinks_after_soft_limit_hit =
            successful_shrinks_after_limit_hit_[kSoft],
        .successful_shrinks_after_hard_limit_hit =
            successful_shrinks_after_limit_hit_[kHard],
    };
  }

  // If we have a usage limit set, ensure we're not violating it from our latest
  // allocation.
  void ShrinkToUsageLimit(Length n, bool may_have_grown)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock) {
#if !defined(NDEBUG)
    const bool check_stats = true;
#else
    const bool check_stats = may_have_grown || over_limit_;
#endif

    if (!check_stats) {
      return;
    }

    ShrinkToUsageLimitSlow(n);
  }

  void TreatHugepageTrackers(EnableCollapse enable_collapse,
                             PageFlagsBase* pageflags, Residency* residency)
      ABSL_LOCKS_EXCLUDED(pageheap_lock);

  [[nodiscard]] const PageAllocInfo& info(MemoryTag tag) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);

  static void InvokeNewHook(AllocationState res, Length n, Length align,
                            SpanAllocInfo span_alloc_info, MemoryTag tag) {
    if (ABSL_PREDICT_TRUE(page_allocator_new_hooks.empty())) {
      return;
    }
    InvokeNewHookSlow(res, n, align, span_alloc_info, tag);
  }

  static void InvokeDeleteHook(PageId start_page, Length n,
                               SpanAllocInfo span_alloc_info, MemoryTag tag) {
    if (ABSL_PREDICT_TRUE(page_allocator_delete_hooks.empty())) {
      return;
    }
    InvokeDeleteHookSlow(start_page, n, span_alloc_info, tag);
  }

  static void InvokeReleaseHook(Length num_pages, Length released,
                                PageReleaseReason reason) {
    if (ABSL_PREDICT_TRUE(page_allocator_release_hooks.empty())) {
      return;
    }
    InvokeReleaseHookSlow(num_pages, released, reason);
  }

  enum Algorithm {
    PAGE_HEAP = 0,
    HPAA = 1,
  };

  using PeakStats = PageAllocatorPeakStats;

  [[nodiscard]] PeakStats peak_stats() const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock) {
    return PeakStats{peak_backed_bytes_, peak_sampled_application_bytes_};
  }

 private:
  GOOGLE_MALLOC_SECTION static void InvokeNewHookSlow(
      AllocationState res, Length n, Length align,
      SpanAllocInfo span_alloc_info, MemoryTag tag);
  GOOGLE_MALLOC_SECTION static void InvokeDeleteHookSlow(
      PageId start_page, Length n, SpanAllocInfo span_alloc_info,
      MemoryTag tag);
  GOOGLE_MALLOC_SECTION static void InvokeReleaseHookSlow(
      Length num_pages, Length released, PageReleaseReason reason);
  [[nodiscard]] GOOGLE_MALLOC_SECTION size_t current_backed() const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);
  GOOGLE_MALLOC_SECTION ABSL_ATTRIBUTE_NOINLINE void ShrinkToUsageLimitSlow(
      Length n) ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);
  [[nodiscard]] GOOGLE_MALLOC_SECTION bool ShrinkHardBy(Length page,
                                                        LimitKind limit_kind)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);

  using Interface =
      huge_page_allocator_internal::HugePageAwareAllocator<Forwarder>;

  [[nodiscard]] ABSL_ATTRIBUTE_RETURNS_NONNULL Interface* impl(
      MemoryTag tag) const;

  [[nodiscard]] GOOGLE_MALLOC_SECTION size_t active_partitions() const;

  static constexpr size_t kNumHeaps =
      2;  // 2 heaps: normal, cold (including sampled).

  union Choices {
    Choices() : dummy(0) {}
    ~Choices() {}
    int dummy;
    Interface hpaa;
  } choices_[kNumHeaps];
  std::array<Interface*, kNormalPartitions> normal_impl_{};
  // Combined sampled and cold heaps to save memory. This works because they're
  // both largely marked MADV_NOHUGEPAGE. See b/529739215 for more information.
  std::array<Interface*, kSecurityPartitions> sampled_or_cold_impl_{};
  // All heaps, sampled/cold then normal.
  std::array<Interface*, kNormalPartitions + kSecurityPartitions> all_heaps_{};
  absl::Span<Interface* const> heaps_;
  Algorithm alg_;
  bool sampled_partition_active_;
  bool over_limit_ ABSL_GUARDED_BY(pageheap_lock) = false;

  // Max size of backed spans we will attempt to maintain.
  // Crash if we can't maintain below limits_[kHard], which is guaranteed to be
  // higher than limits_[kSoft].
  size_t limits_[kNumLimits] = {std::numeric_limits<size_t>::max(),
                                std::numeric_limits<size_t>::max()};

  // The number of times the limit has been hit.
  int64_t limit_hits_[kNumLimits]{0};
  // Number of times we succeeded in shrinking the memory usage to be less than
  // or at the limit.
  int64_t successful_shrinks_after_limit_hit_[kNumLimits]{0};

  // peak_backed_bytes_ tracks the maximum number of pages backed (with physical
  // memory) in the page heap and metadata.
  //
  // peak_sampled_application_bytes_ is a snapshot of
  // tc_globals.sampled_objects_size_ at the time of the most recent
  // peak_backed_bytes_ high water mark.  While this is an estimate of true
  // in-use by application demand, it is generally accurate at scale and
  // requires minimal work to compute.
  size_t peak_backed_bytes_{0};
  size_t peak_sampled_application_bytes_{0};
};

template <typename Forwarder>
inline typename PageAllocatorImpl<Forwarder>::Interface*
PageAllocatorImpl<Forwarder>::impl(MemoryTag tag) const {
  switch (tag) {
    case MemoryTag::kNormalP0:
      return normal_impl_[0];
    case MemoryTag::kNormalP1:
      return normal_impl_[1];
    case MemoryTag::kSampledOrCold:
      return sampled_or_cold_impl_[0];
    case MemoryTag::kSampledOrColdP1:
      return sampled_or_cold_impl_[1];
    default:
      ASSUME(false);
      __builtin_unreachable();
  }
}

template <typename Forwarder>
inline PageAllocatorInterface::AllocationState
PageAllocatorImpl<Forwarder>::New(Length n, SpanAllocInfo span_alloc_info,
                                  MemoryTag tag) {
  AllocationState res = impl(tag)->New(n, span_alloc_info);
  // Unaligned page heap allocations are aligned to a 1-page boundary.
  InvokeNewHook(res, res ? res.r.n : n, Length(1), span_alloc_info, tag);
  return res;
}

template <typename Forwarder>
inline PageAllocatorInterface::AllocationState
PageAllocatorImpl<Forwarder>::NewAligned(Length n, Length align,
                                         SpanAllocInfo span_alloc_info,
                                         MemoryTag tag) {
  AllocationState res = impl(tag)->NewAligned(n, align, span_alloc_info);
  InvokeNewHook(res, res ? res.r.n : n, align, span_alloc_info, tag);
  return res;
}

template <typename Forwarder>
inline Length PageAllocatorImpl<Forwarder>::AllocatedPages(Length n) const {
  // Rounding is shared across all partitions, so querying normal_impl_[0]
  // covers every MemoryTag rather than dispatching per partition.
  return normal_impl_[0]->AllocatedPages(n);
}

template <typename Forwarder>
inline void PageAllocatorImpl<Forwarder>::Delete(
    PageAllocatorInterface::AllocationState s, MemoryTag tag,
    SpanAllocInfo span_alloc_info) {
  if (s) {
    InvokeDeleteHook(s.r.p, s.r.n, span_alloc_info, tag);
  }
  impl(tag)->Delete(s, span_alloc_info);
}

template <typename Forwarder>
inline BackingStats PageAllocatorImpl<Forwarder>::stats() const {
  BackingStats ret;
  for (const auto* heap : heaps_) {
    ret += heap->stats();
  }
  return ret;
}

template <typename Forwarder>
inline void PageAllocatorImpl<Forwarder>::GetSmallSpanStats(
    SmallSpanStats* result) const {
  SmallSpanStats stats;
  for (auto* heap : heaps_) {
    SmallSpanStats part_stats;
    heap->GetSmallSpanStats(&part_stats);
    stats += part_stats;
  }
  *result = stats;
}

template <typename Forwarder>
inline void PageAllocatorImpl<Forwarder>::GetLargeSpanStats(
    LargeSpanStats* result) const {
  LargeSpanStats stats;
  for (auto* heap : heaps_) {
    LargeSpanStats part_stats;
    heap->GetLargeSpanStats(&part_stats);
    stats += part_stats;
  }
  *result = stats;
}

template <typename Forwarder>
inline void PageAllocatorImpl<Forwarder>::TreatHugepageTrackers(
    EnableCollapse enable_collapse, PageFlagsBase* pageflags,
    Residency* residency) {
  sampled_or_cold_impl_[0]->TreatHugepageTrackers(EnableCollapse::kDisabled,
                                                  pageflags, residency);
  if (sampled_partition_active_) {
    sampled_or_cold_impl_[1]->TreatHugepageTrackers(EnableCollapse::kDisabled,
                                                    pageflags, residency);
  }

  for (int partition = 0; partition < active_partitions(); partition++) {
    normal_impl_[partition]->TreatHugepageTrackers(enable_collapse, pageflags,
                                                   residency);
  }
}

template <typename Forwarder>
inline Length PageAllocatorImpl<Forwarder>::ReleaseAtLeastNPages(
    Length num_pages, PageReleaseReason reason) {
  // TODO(ckennelly): Refine this policy.  Cold data should be the most
  // resilient to not being on huge pages.
  Length released = Length(0);
  for (auto* heap : heaps_) {
    released += heap->ReleaseAtLeastNPages(
        num_pages > released ? num_pages - released : Length(0), reason);
  }

  InvokeReleaseHook(num_pages, released, reason);
  return released;
}

template <typename Forwarder>
inline PageReleaseStats PageAllocatorImpl<Forwarder>::GetReleaseStats() const {
  PageReleaseStats stats;
  for (const auto* heap : heaps_) {
    stats += heap->GetReleaseStats();
  }
  return stats;
}

template <typename Forwarder>
inline void PageAllocatorImpl<Forwarder>::Print(Printer& out, MemoryTag tag,
                                                PageFlagsBase& pageflags) {
  if (tag == MemoryTag::kSampledOrColdP1 && !sampled_partition_active_) {
    return;
  }

  const absl::string_view label = MemoryTagToLabel(tag);
  if (tag != MemoryTag::kNormal) {
    out.printf("\n>>>>>>> Begin %s page allocator <<<<<<<\n", label);
  }
  impl(tag)->Print(out, pageflags);
  if (tag != MemoryTag::kNormal) {
    out.printf(">>>>>>> End %s page allocator <<<<<<<\n", label);
  }
}

template <typename Forwarder>
inline void PageAllocatorImpl<Forwarder>::PrintInPbtxt(
    PbtxtRegion& region, MemoryTag tag, PageFlagsBase& pageflags) {
  if (tag == MemoryTag::kSampledOrColdP1 && !sampled_partition_active_) {
    return;
  }

  PbtxtRegion pa = region.CreateSubRegion("page_allocator");
  pa.PrintRaw("tag", MemoryTagToLabel(tag));
  impl(tag)->PrintInPbtxt(pa, pageflags);
}

template <typename Forwarder>
inline void PageAllocatorImpl<Forwarder>::set_limit(size_t limit,
                                                    LimitKind limit_kind) {
  TC_ASSERT_LT(limit_kind, kNumLimits);
  PageHeapSpinLockHolder h;
  // Soft limit can not be higher than hard limit.
  if (limit_kind == kSoft) {
    limit = std::min(limit, limits_[kHard]);
  }
  if (limits_[limit_kind] == limit) {
    return;
  }
  limits_[limit_kind] = limit;
  limits_[kSoft] = std::min(limits_[kSoft], limits_[kHard]);
  // Attempt to shed memory to get below the new limit.
  ShrinkToUsageLimit(Length(0), /*may_have_grown=*/true);
}

template <typename Forwarder>
inline int64_t PageAllocatorImpl<Forwarder>::limit_hits(
    LimitKind limit_kind) const {
  TC_ASSERT_LT(limit_kind, kNumLimits);
  PageHeapSpinLockHolder l;
  return limit_hits_[limit_kind];
}

template <typename Forwarder>
inline int64_t PageAllocatorImpl<Forwarder>::successful_shrinks_after_limit_hit(
    LimitKind limit_kind) const {
  TC_ASSERT_LT(limit_kind, kNumLimits);
  PageHeapSpinLockHolder l;
  return successful_shrinks_after_limit_hit_[limit_kind];
}

template <typename Forwarder>
inline const PageAllocInfo& PageAllocatorImpl<Forwarder>::info(
    MemoryTag tag) const {
  return impl(tag)->info();
}

using PageAllocator = PageAllocatorImpl<StaticForwarder<Static, tc_globals>>;

}  // namespace tcmalloc_internal
}  // namespace tcmalloc
GOOGLE_MALLOC_SECTION_END

#endif  // TCMALLOC_PAGE_ALLOCATOR_H_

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

#ifndef TCMALLOC_HUGE_PAGE_FILLER_H_
#define TCMALLOC_HUGE_PAGE_FILLER_H_

#include <stddef.h>
#include <stdint.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <climits>
#include <cstddef>
#include <limits>
#include <optional>

#include "absl/algorithm/container.h"
#include "absl/base/attributes.h"
#include "absl/base/internal/cycleclock.h"
#include "absl/base/nullability.h"
#include "absl/base/optimization.h"
#include "absl/base/thread_annotations.h"
#include "absl/numeric/bits.h"
#include "absl/strings/str_format.h"
#include "absl/strings/string_view.h"
#include "absl/time/time.h"
#include "absl/types/span.h"
#include "tcmalloc/common.h"
#include "tcmalloc/hinted_tracker_lists.h"
#include "tcmalloc/histogram.h"
#include "tcmalloc/huge_cache.h"
#include "tcmalloc/huge_page_options.h"
#include "tcmalloc/huge_page_subrelease.h"
#include "tcmalloc/huge_page_tracker.h"
#include "tcmalloc/huge_page_treatment.h"
#include "tcmalloc/huge_pages.h"
#include "tcmalloc/internal/clock.h"
#include "tcmalloc/internal/config.h"
#include "tcmalloc/internal/exponential_biased.h"
#include "tcmalloc/internal/hardware_pages.h"
#include "tcmalloc/internal/linked_list.h"
#include "tcmalloc/internal/logging.h"
#include "tcmalloc/internal/memory_tag.h"
#include "tcmalloc/internal/optimization.h"
#include "tcmalloc/internal/page_size.h"
#include "tcmalloc/internal/pageflags.h"
#include "tcmalloc/internal/range_tracker.h"
#include "tcmalloc/internal/residency.h"
#include "tcmalloc/internal/system_allocator.h"
#include "tcmalloc/pages.h"
#include "tcmalloc/span.h"
#include "tcmalloc/stats.h"

GOOGLE_MALLOC_SECTION_BEGIN
namespace tcmalloc {
namespace tcmalloc_internal {

// Records number of hugepages in different types of allocs.
//
// We use an additional element in the array to record the total sum of pages
// in kSparse and kDense allocs.
struct HugePageFillerStats {
  // Number of hugepages in fully-released alloc.
  HugeLength n_fully_released[AccessDensityPrediction::kPredictionCounts + 1];
  // Number of hugepages in partially-released alloc.
  HugeLength n_partial_released[AccessDensityPrediction::kPredictionCounts + 1];
  // Total hugepages that are either in fully- or partially-released allocs.
  HugeLength n_released[AccessDensityPrediction::kPredictionCounts + 1];
  // Total hugepages in the filler of a particular object count.
  HugeLength n_total[AccessDensityPrediction::kPredictionCounts + 1];
  // Total hugepages that have been fully allocated.
  HugeLength n_full[AccessDensityPrediction::kPredictionCounts + 1];
  // Number of hugepages in partially allocated (but not released) allocs.
  HugeLength n_partial[AccessDensityPrediction::kPredictionCounts + 1];
};

namespace huge_page_filler_internal {

class UsageInfo {
 public:
  enum Type {
    kSparseRegular,
    kDenseRegular,
    kDonated,
    kSparsePartialReleased,
    kDensePartialReleased,
    kSparseReleased,
    kDenseReleased,
    kNumTypes
  };

  static constexpr size_t kMaxSampledTrackers = 64;

  UsageInfo() = default;

  template <class TrackerType>
  [[nodiscard]] std::optional<bool> IsHugepageBacked(const TrackerType& tracker,
                                                     PageFlagsBase& pageflags) {
    void* addr = tracker.location().start_addr();
    // TODO(b/28093874): Investigate if pageflags may be queried without
    // pageheap_lock.
    return pageflags.IsHugepageBacked(addr);
  }

  // Reports the number of pages that were previously released, but later became
  // full and are hugepage backed.
  [[nodiscard]] HugeLength HugepageBackedPreviouslyReleased() const {
    return hugepage_backed_previously_released_;
  }

  using SampledTrackers = PageTracker::TrackerFeatures[kMaxSampledTrackers];

  struct UsageInfoRecords {
    // nalloc is in [1, kPagesPerHugePage], while free_pages and longest_free
    // are in [0, kPagesPerHugePage - 1].
    PageHistogram<uint32_t, /*kOffset=*/0> free_page_histo;
    PageHistogram<uint32_t, /*kOffset=*/0> longest_free_histo;
    PageHistogram<uint32_t, /*kOffset=*/1> nalloc_histo;
    LifetimeHistogram live_lifetime_histo;
    PageHistogram<uint32_t, /*kOffset=*/1> long_lived_hps_histo;
    LifetimeHistogram low_occupancy_lifetime_histo;
    SampledTrackers sampled_trackers{};
    HardwarePageHistogram unbacked_histo;
    HardwarePageHistogram swapped_histo;
    HardwarePageHistogram free_unbacked_histo;
    HardwarePageHistogram free_swapped_histo;
    HardwarePageHistogram stale_histo;
    HardwarePageHistogram free_stale_histo;

    HugeLength treated_hugepages;
    HugeLength hugepage_backed;
    HugeLength total_hugepages;
    HugeLength collapse_skipped;
    HugeLength collapse_skipped_due_to_backoff;
    Length num_free_non_hugepage_backed;
    Length num_free_hugepage_backed;
    Length num_used_non_hugepage_backed;
    Length num_used_hugepage_backed;
    // HW-level pages.
    HardwareLength num_free_swapped{};
    HardwareLength num_used_swapped{};
    HardwareLength num_free_unbacked{};
    HardwareLength num_used_unbacked{};
    HardwareLength num_free_stale{};
    HardwareLength num_used_stale{};
  };

  template <class TrackerType>
  void Record(const TrackerType& pt, PageFlagsBase& pageflags, double clock_now,
              double clock_frequency, UsageInfoRecords& records,
              size_t& num_selected)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock) {
    const Length free = kPagesPerHugePage - pt.used_pages();
    const Length lf = pt.longest_free_range();
    const size_t nalloc = pt.nallocs();
    records.free_page_histo.Record(free.raw_num());
    records.longest_free_histo.Record(lf.raw_num());
    records.nalloc_histo.Record(nalloc);

    const double elapsed = std::max<double>(clock_now - pt.alloctime(), 0);
    const absl::Duration lifetime =
        absl::Milliseconds(elapsed * 1000 / clock_frequency);
    records.live_lifetime_histo.Record(lifetime);

    if (lifetime >= kLongLivedLifetime) {
      records.long_lived_hps_histo.Record(nalloc);
    }

    if (free >= kLowOccupancyNumFreePages) {
      records.low_occupancy_lifetime_histo.Record(lifetime);
    }

    if (IsHugepageBacked(pt, pageflags).value_or(false)) {
      ++records.hugepage_backed;
      if (pt.was_released()) {
        ++hugepage_backed_previously_released_;
      }
    }
    ++records.total_hugepages;

#ifdef TCMALLOC_INTERNAL_LEGACY_LOCKING2
    PageTracker::HugePageResidencyState hugepage_residency_state =
        pt.GetHugePageResidencyState();
#else
    const PageTracker::HugePageResidencyState& hugepage_residency_state =
        pt.GetHugePageResidencyState();
#endif
    if (hugepage_residency_state.entry_valid) {
      TC_ASSERT_GE(free, pt.released_pages());
      ++records.treated_hugepages;
      if (hugepage_residency_state.collapse_skipped) {
        ++records.collapse_skipped;
      }
      if (hugepage_residency_state.collapse_skipped_due_to_backoff) {
        ++records.collapse_skipped_due_to_backoff;
      }
      if (hugepage_residency_state.maybe_hugepage_backed) {
        records.num_free_hugepage_backed += (free - pt.released_pages());
        records.num_used_hugepage_backed += pt.used_pages();
      } else {
        records.num_free_non_hugepage_backed += (free - pt.released_pages());
        records.num_used_non_hugepage_backed += pt.used_pages();
        PageTracker::HardwarePageResidencyInfo info = pt.CountInfoInHugePage(
            hugepage_residency_state.unbacked, hugepage_residency_state.swapped,
            hugepage_residency_state.stale);

        const HardwareLength unbacked_bits =
            info.n_used_unbacked + info.n_free_unbacked;
        const HardwareLength swapped_bits =
            info.n_used_swapped + info.n_free_swapped;
        const HardwareLength stale_bits = info.n_used_stale + info.n_free_stale;

        records.unbacked_histo.Record(unbacked_bits);
        records.swapped_histo.Record(swapped_bits);
        records.stale_histo.Record(stale_bits);

        records.free_unbacked_histo.Record(info.n_free_unbacked);
        records.free_swapped_histo.Record(info.n_free_swapped);
        records.free_stale_histo.Record(info.n_free_stale);
        records.num_free_swapped += info.n_free_swapped;
        records.num_used_swapped += info.n_used_swapped;
        records.num_free_unbacked += info.n_free_unbacked;
        records.num_used_unbacked += info.n_used_unbacked;
        records.num_free_stale += info.n_free_stale;
        records.num_used_stale += info.n_used_stale;
      }
    }

    PageTracker::TrackerFeatures tracker_features = pt.features();
    PageTracker::TagState tag_state = pt.GetTagState();

    // Selecting the first 64 tagged trackers could yield unrepresentative data
    // if we sample >> kMaxSampledTrackers, we expect this to be fine in the
    // common case, at least for initial exploration.
    if (tag_state.sampled_for_tagging && num_selected < kMaxSampledTrackers) {
      tracker_features.is_valid = true;
      tracker_features.reallocation_time =
          (pt.last_page_allocation_time() - tracker_features.allocation_time) /
          clock_frequency;
      records.sampled_trackers[num_selected] = tracker_features;
      ++num_selected;
    }
  }

  void Print(UsageInfoRecords& records, Type type, Printer& out) {
    TC_ASSERT_LT(type, kNumTypes);
    const absl::string_view type_str = TypeToStr(type);

    records.free_page_histo.Print(out, type_str,
                                  "hps with a<= # of free pages <b");

    // For donated huge pages, number of allocs=1 and longest free range =
    // number of free pages, so it isn't useful to show the next two.
    if (type != kDonated) {
      records.longest_free_histo.Print(out, type_str,
                                       "hps with a<= longest free range <b");
      records.nalloc_histo.Print(out, type_str,
                                 "hps with a<= # of allocations <b");
    }

    records.live_lifetime_histo.Print(out, type_str,
                                      "hps with live lifetime a <= # hps < b");

    out.printf(
        "\nHugePageFiller: # of hps with >= %3zu free pages, with different "
        "lifetimes.",
        kLowOccupancyNumFreePages.raw_num());
    records.low_occupancy_lifetime_histo.Print(
        out, type_str, "hps with lifetime a <= # hps < b");

    out.printf("\nHugePageFiller: # of hps with lifetime >= %3zu ms.",
               absl::ToInt64Milliseconds(kLongLivedLifetime));
    records.long_lived_hps_histo.Print(out, type_str,
                                       "hps with a <= # of allocations < b");

    records.unbacked_histo.Print(out, type_str,
                                 "hps with a <= # of unbacked < b");
    records.swapped_histo.Print(out, type_str,
                                "hps with a <= # of swapped < b");
    records.stale_histo.Print(out, type_str, "hps with a <= # of stale < b");
    records.free_unbacked_histo.Print(
        out, type_str, "hps with a <= # of free AND unbacked < b");
    records.free_swapped_histo.Print(out, type_str,
                                     "hps with a <= # of free AND swapped < b");
    records.free_stale_histo.Print(out, type_str,
                                   "hps with a <= # of free AND stale < b");

    out.printf("\nHugePageFiller: %v of %s free native pages are swapped.",
               records.num_free_swapped, type_str);
    out.printf("\nHugePageFiller: %v of %s used native pages are swapped.",
               records.num_used_swapped, type_str);
    out.printf("\nHugePageFiller: %v of %s free native pages are unbacked.",
               records.num_free_unbacked, type_str);
    out.printf("\nHugePageFiller: %v of %s used native pages are unbacked.",
               records.num_used_unbacked, type_str);
    out.printf("\nHugePageFiller: %v of %s free native pages are stale.",
               records.num_free_stale, type_str);
    out.printf("\nHugePageFiller: %v of %s used native pages are stale.",
               records.num_used_stale, type_str);
    out.printf("\nHugePageFiller: %v of %s pages hugepage backed out of %v.",
               records.hugepage_backed, type_str, records.total_hugepages);
    out.printf(
        "\nHugePageFiller: Of the non-hugepage backed pages of type %s, "
        "%v tcmalloc pages are free, %v tcmalloc pages are used.",
        type_str, records.num_free_non_hugepage_backed,
        records.num_used_non_hugepage_backed);
    out.printf(
        "\nHugePageFiller: Of the hugepage backed pages of type %s, "
        "%v tcmalloc pages are free, %v tcmalloc pages are used.",
        type_str, records.num_free_hugepage_backed,
        records.num_used_hugepage_backed);

    out.printf("\nHugePageFiller: %v of %s pages treated out of %v.",
               records.treated_hugepages, type_str, records.total_hugepages);
    out.printf("\nHugePageFiller: %v of %s pages skipped collapse out of %v.",
               records.collapse_skipped, type_str, records.total_hugepages);
    out.printf(
        "\nHugePageFiller: %v of %s pages skipped collapse due to backoff out "
        "of %v.",
        records.collapse_skipped_due_to_backoff, type_str,
        records.total_hugepages);

    out.printf("\n");
    PrintSampledTrackers(out, type, records);
  }

  void Print(UsageInfoRecords& records, Type type, PbtxtRegion& hpaa) {
    PbtxtRegion scoped = hpaa.CreateSubRegion("filler_tracker");
    scoped.PrintRaw("type", AllocType(type));
    scoped.PrintRaw("objects", ObjectType(type));
    records.free_page_histo.PrintInPbtxt(scoped, "free_pages_histogram");
    records.longest_free_histo.PrintInPbtxt(scoped,
                                            "longest_free_range_histogram");
    records.nalloc_histo.PrintInPbtxt(scoped, "allocations_histogram");
    records.live_lifetime_histo.PrintInPbtxt(scoped, "lifetime_histogram");
    records.low_occupancy_lifetime_histo.PrintInPbtxt(
        scoped, "low_occupancy_lifetime_histogram");
    records.long_lived_hps_histo.PrintInPbtxt(scoped,
                                              "long_lived_hugepages_histogram");
    records.unbacked_histo.PrintInPbtxt(scoped, "unbacked_histogram");
    records.swapped_histo.PrintInPbtxt(scoped, "swapped_histogram");
    records.free_unbacked_histo.PrintInPbtxt(scoped, "free_unbacked_histogram");
    records.free_swapped_histo.PrintInPbtxt(scoped, "free_swapped_histogram");
    records.stale_histo.PrintInPbtxt(scoped, "stale_histogram");
    records.free_stale_histo.PrintInPbtxt(scoped, "free_stale_histogram");
    PrintSampledTrackers(scoped, type, "sampled_trackers", records);
    scoped.PrintI64("total_pages", records.total_hugepages.raw_num());
    scoped.PrintI64("num_pages_hugepage_backed",
                    records.hugepage_backed.raw_num());
    scoped.PrintI64("num_free_pages_non_hugepage_backed",
                    records.num_free_non_hugepage_backed.raw_num());
    scoped.PrintI64("num_used_pages_non_hugepage_backed",
                    records.num_used_non_hugepage_backed.raw_num());
    scoped.PrintI64("num_free_pages_hugepage_backed",
                    records.num_free_hugepage_backed.raw_num());
    scoped.PrintI64("num_used_pages_hugepage_backed",
                    records.num_used_hugepage_backed.raw_num());
    scoped.PrintI64("num_pages_treated", records.treated_hugepages.raw_num());
    scoped.PrintI64("num_pages_collapse_skipped",
                    records.collapse_skipped.raw_num());
    scoped.PrintI64("num_pages_collapse_skipped_due_to_backoff",
                    records.collapse_skipped_due_to_backoff.raw_num());
    scoped.PrintI64("num_pages_free_swapped",
                    records.num_free_swapped.raw_num());
    scoped.PrintI64("num_pages_used_swapped",
                    records.num_used_swapped.raw_num());
    scoped.PrintI64("num_pages_free_unbacked",
                    records.num_free_unbacked.raw_num());
    scoped.PrintI64("num_pages_used_unbacked",
                    records.num_used_unbacked.raw_num());
    scoped.PrintI64("num_pages_free_stale", records.num_free_stale.raw_num());
    scoped.PrintI64("num_pages_used_stale", records.num_used_stale.raw_num());
  }

 private:
  // Threshold for a page to be long-lived, as a lifetime in milliseconds, for
  // telemetry purposes only.
  static constexpr absl::Duration kLongLivedLifetime =
      absl::Milliseconds(100000);
  // Threshold for a hugepage considered to have a low occupancy, for logging
  // lifetime telemetry only.
  static constexpr Length kLowOccupancyNumFreePages =
      Length(kPagesPerHugePage.raw_num() - (kPagesPerHugePage.raw_num() >> 3));

  void PrintSampledTrackers(Printer& out, Type type,
                            UsageInfoRecords& records) {
    out.printf("\nHugePageFiller: Sampled Trackers for %s pages:",
               TypeToStr(type));
    for (size_t i = 0; i < kMaxSampledTrackers; ++i) {
      if (records.sampled_trackers[i].is_valid) {
        out.printf(
            "\nHugePageFiller: Allocations: %d, Longest Free Range: %v, "
            "Objects: %d, Is Hugepage Backed?: %d, Density: %d, "
            "Reallocation Time: %f",
            records.sampled_trackers[i].allocations,
            records.sampled_trackers[i].longest_free_range,
            records.sampled_trackers[i].objects,
            records.sampled_trackers[i].is_hugepage_backed,
            records.sampled_trackers[i].density,
            records.sampled_trackers[i].reallocation_time);
        records.sampled_trackers[i].is_valid = false;
      }
    }
    out.printf("\n");
  }

  void PrintSampledTrackers(PbtxtRegion& hpaa, Type type, absl::string_view key,
                            UsageInfoRecords& records) {
    for (size_t i = 0; i < kMaxSampledTrackers; ++i) {
      if (records.sampled_trackers[i].is_valid) {
        auto sampled_tracker = hpaa.CreateSubRegion(key);
        sampled_tracker.PrintI64("allocations",
                                 records.sampled_trackers[i].allocations);
        sampled_tracker.PrintI64(
            "longest_free_range",
            records.sampled_trackers[i].longest_free_range.raw_num());
        sampled_tracker.PrintI64("objects",
                                 records.sampled_trackers[i].objects);
        sampled_tracker.PrintBool(
            "is_hugepage_backed",
            records.sampled_trackers[i].is_hugepage_backed);
        sampled_tracker.PrintBool("density",
                                  records.sampled_trackers[i].density);
        sampled_tracker.PrintDouble(
            "reallocation_time_sec",
            records.sampled_trackers[i].reallocation_time);
        records.sampled_trackers[i].is_valid = false;
      }
    }
  }

  [[nodiscard]] absl::string_view TypeToStr(Type type) const {
    TC_ASSERT_LT(type, kNumTypes);
    switch (type) {
      case kSparseRegular:
        return "sparsely-accessed regular";
      case kDenseRegular:
        return "densely-accessed regular";
      case kDonated:
        return "donated";
      case kSparsePartialReleased:
        return "sparsely-accessed partial released";
      case kDensePartialReleased:
        return "densely-accessed partial released";
      case kSparseReleased:
        return "sparsely-accessed released";
      case kDenseReleased:
        return "densely-accessed released";
      default:
        TC_BUG("bad type %v", type);
    }
  }

  [[nodiscard]] absl::string_view AllocType(Type type) const {
    TC_ASSERT_LT(type, kNumTypes);
    switch (type) {
      case kSparseRegular:
      case kDenseRegular:
        return "REGULAR";
      case kDonated:
        return "DONATED";
      case kSparsePartialReleased:
      case kDensePartialReleased:
        return "PARTIAL";
      case kSparseReleased:
      case kDenseReleased:
        return "RELEASED";
      default:
        TC_BUG("bad type %v", type);
    }
  }

  [[nodiscard]] absl::string_view ObjectType(Type type) const {
    TC_ASSERT_LT(type, kNumTypes);
    switch (type) {
      case kSparseRegular:
      case kDonated:
      case kSparsePartialReleased:
      case kSparseReleased:
        return "SPARSELY_ACCESSED";
      case kDenseRegular:
      case kDensePartialReleased:
      case kDenseReleased:
        return "DENSELY_ACCESSED";
      default:
        TC_BUG("bad type %v", type);
    }
  }

  HugeLength hugepage_backed_previously_released_;
};
}  // namespace huge_page_filler_internal

// This tracks a set of unfilled hugepages, and fulfills allocations
// with a goal of filling some hugepages as tightly as possible and emptying
// out the remainder.
template <class TrackerType>
class HugePageFiller {
 public:
  explicit HugePageFiller(
      MemoryTag tag,
      MemoryModifyFunction& unback_without_lock ABSL_ATTRIBUTE_LIFETIME_BOUND,
      MemoryModifyFunction& collapse ABSL_ATTRIBUTE_LIFETIME_BOUND,
      MemoryTagFunction& set_anon_vma_name ABSL_ATTRIBUTE_LIFETIME_BOUND,
      SubreleaseUnbackedMode subrelease_unbacked_mode);

  HugePageFiller(
      Clock clock, MemoryTag tag,
      MemoryModifyFunction& unback_without_lock ABSL_ATTRIBUTE_LIFETIME_BOUND,
      MemoryModifyFunction& collapse ABSL_ATTRIBUTE_LIFETIME_BOUND,
      MemoryTagFunction& set_anon_vma_name ABSL_ATTRIBUTE_LIFETIME_BOUND,
      SubreleaseUnbackedMode subrelease_unbacked_mode);

  typedef TrackerType Tracker;

  struct TryGetResult {
    TrackerType* absl_nullable pt;
    PageId page;
    bool from_released;
  };

  // Our API is simple, but note that it does not include an unconditional
  // allocation, only a "try"; we expect callers to allocate new hugepages if
  // needed.  This simplifies using it in a few different contexts (and improves
  // the testing story - no dependencies.)
  //
  // n is the number of TCMalloc pages to be allocated.  num_objects is the
  // number of individual objects that would be allocated on these n pages.
  //
  // On failure, returns nullptr/PageId{0}.
  [[nodiscard]] TryGetResult TryGet(
      Length n, SpanAllocInfo span_alloc_info, PreferBackedPages prefer_backed,
      PreferReleasedOverDonated prefer_released_over_donated)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);

  // Marks r as usable by new allocations into *pt; returns pt if that hugepage
  // is now empty (nullptr otherwise.)
  //
  // append_on_free controls whether pt is re-listed at the back (kEnabled) or
  // the front (kDisabled) of its tracker list; see FillerAppendOnFree.
  //
  // REQUIRES: pt is owned by this object (has been Contribute()), and
  // {pt, Range{p, n}} was the result of a previous TryGet.
  [[nodiscard]] TrackerType* absl_nullable Put(
      TrackerType* absl_nonnull pt, Range r, SpanAllocInfo span_alloc_info,
      FillerAppendOnFree append_on_free)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);

  // Contributes a tracker to the filler. If "donated," then the tracker is
  // marked as having come from the tail of a multi-hugepage allocation, which
  // causes it to be treated slightly differently.
  void Contribute(TrackerType* absl_nonnull pt TCMALLOC_CAPTURED_BY_THIS,
                  bool donated, SpanAllocInfo span_alloc_info);

  // Returns a tracker that became empty while pinned by an operation that had
  // dropped pageheap_lock and whose pins have since all been cleared, or
  // nullptr if there is none.  The caller owns the returned tracker.
  [[nodiscard]] TrackerType* absl_nullable FetchFullyFreedTracker()
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);

  [[nodiscard]] HugeLength size() const { return size_; }
  [[nodiscard]] MemoryTag tag() const { return tag_; }

  // Useful statistics
  [[nodiscard]] Length pages_allocated(AccessDensityPrediction type) const {
    TC_ASSERT_LT(type, AccessDensityPrediction::kPredictionCounts);
    return pages_allocated_[type];
  }
  [[nodiscard]] Length pages_allocated() const {
    return pages_allocated_[AccessDensityPrediction::kSparse] +
           pages_allocated_[AccessDensityPrediction::kDense];
  }
  [[nodiscard]] Length used_pages() const { return pages_allocated(); }
  [[nodiscard]] Length unmapped_pages() const { return unmapped_; }
  [[nodiscard]] Length free_pages() const;
  [[nodiscard]] Length used_pages_in_released() const {
    TC_ASSERT_LE(n_used_released_[AccessDensityPrediction::kSparse],
                 regular_alloc_released_.sparse.size().in_pages());
    TC_ASSERT_LE(n_used_released_[AccessDensityPrediction::kDense],
                 regular_alloc_released_.dense.size().in_pages());
    return n_used_released_[AccessDensityPrediction::kDense] +
           n_used_released_[AccessDensityPrediction::kSparse];
  }
  // Hugepages accounted as partially released: those on
  // regular_alloc_partial_released_ plus those whose release is in flight
  // (ReleaseFreeFromTracker takes the tracker off the lists while it unbacks
  // with pageheap_lock dropped).
  [[nodiscard]] HugeLength partial_released_huge_pages(
      AccessDensityPrediction type) const {
    return (type == AccessDensityPrediction::kSparse
                ? regular_alloc_partial_released_.sparse.size()
                : regular_alloc_partial_released_.dense.size()) +
           NHugePages(n_in_flight_release_[type]);
  }
  [[nodiscard]] Length used_pages_in_partial_released() const {
    TC_ASSERT_LE(n_used_partial_released_[AccessDensityPrediction::kSparse],
                 partial_released_huge_pages(AccessDensityPrediction::kSparse)
                     .in_pages());
    TC_ASSERT_LE(n_used_partial_released_[AccessDensityPrediction::kDense],
                 partial_released_huge_pages(AccessDensityPrediction::kDense)
                     .in_pages());
    return n_used_partial_released_[AccessDensityPrediction::kDense] +
           n_used_partial_released_[AccessDensityPrediction::kSparse];
  }
  [[nodiscard]] Length used_pages_in_any_subreleased() const {
    return used_pages_in_released() + used_pages_in_partial_released();
  }

  [[nodiscard]] HugeLength previously_released_huge_pages() const {
    return NHugePages(n_was_released_[AccessDensityPrediction::kDense]) +
           NHugePages(n_was_released_[AccessDensityPrediction::kSparse]);
  }

  [[nodiscard]] Length FreePagesInPartialAllocs() const;

  // Fraction of used pages that are on non-released hugepages and
  // thus could be backed by kernel hugepages. (Of course, we can't
  // guarantee that the kernel had available 2-mib regions of physical
  // memory--so this being 1 doesn't mean that everything actually
  // *is* hugepage-backed!)
  [[nodiscard]] double hugepage_frac() const;

  // Returns the amount of memory to release if all remaining options of
  // releasing memory involve subreleasing pages. Provided intervals are used
  // for making skip subrelease decisions.
  [[nodiscard]] Length GetDesiredSubreleasePages(
      Length desired, Length total_released, SkipSubreleaseIntervals intervals)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);

  // Tries to release desired pages by iteratively releasing from the emptiest
  // possible hugepage and releasing its free memory to the system. If
  // release_partial_alloc_pages is enabled, it also releases all the free
  // pages from the partial allocs. Note that the number of pages released may
  // be greater than the desired number of pages.
  // Returns the number of pages actually released. The releasing target can be
  // reduced by skip subrelease which is disabled if all intervals are zero.
  static constexpr double kPartialAllocPagesRelease = 0.1;
  Length ReleasePages(Length desired, SkipSubreleaseIntervals intervals,
                      ReleasePartialAllocPages release_partial_alloc_pages,
                      bool hit_limit,
                      MinFreePagesToBreak min_free_pages_to_break,
                      SubreleaseOrderByAllocationTime order_by_allocation_time)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);
  // Number of candidate hugepages selected in each iteration for releasing
  // their free memory.
  static constexpr size_t kCandidatesForReleasingMemory =
      kPagesPerHugePage.raw_num();

  void AddSpanStats(SmallSpanStats* small, LargeSpanStats* large) const;

  [[nodiscard]] BackingStats stats() const;
  [[nodiscard]] SubreleaseStats subrelease_stats() const {
    return subrelease_stats_;
  }
  [[nodiscard]] HugePageTreatmentStats GetHugePageTreatmentStats() const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock) {
    return treatment_stats_;
  };

  [[nodiscard]] HugePageFillerStats GetStats() const;
  void Print(Printer& out, bool everything, PageFlagsBase& pageflags) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);
  void PrintInPbtxt(PbtxtRegion& hpaa, PageFlagsBase& pageflags) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);

  template <typename F>
  void ForEachHugePage(const F& func)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);

  static constexpr int kMaxBackoffDelay = 128;

  // Returns true if we should back off from MADV_COLLAPSE. In case of high
  // collapse latency, this is used to reduce the frequency of collapse
  // attempts.
  [[nodiscard]] bool ShouldBackoffFromCollapse()
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);

  // Based on the <latency>, updates the max backoff delay.
  void UpdateMaxBackoffDelay(absl::Duration latency)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);

  // Iterates through all hugepage trackers and applies different treatments.
  // Treatments applied include:
  // 1. Attempt to collapse eligible memory into hugepages if
  // <enable_collapse> is true. It uses heuristics to determine eligibility of
  // the pages for collapse. It
  // * Attempts to collapse up to kTotalTrackersToScan trackers.
  // * Collapses pages with less than kMaxSwappedPagesForCollapse swapped
  //   pages and kMaxUnbackedPagesForCollapse unbacked pages.
  // 2. Periodically set a name for the allocated region tracked by sampled
  // trackers. Every iteration, it scans up to 64 sampled trackers, records
  // features such as longest free range, nallocs, etc. and encodes them into a
  // string that is used for naming the region. Once set, the tracker is
  // revisited only after five minutes.
  // 3. Attempt to release free/unreleased pages from trackers with a swapped
  // page.
  void TreatHugepageTrackers(
      EnableCollapse enable_collapse,
      EnableUnfilteredCollapse enable_unfiltered_collapse,
      ReleaseStalePages release_stale_pages,
      PreserveDonatedOnCollapse preserve_donated_on_collapse,
      CollapseReleasedHugePages collapse_released,
      ReobserveHugepageBacked reobserve_hugepage_backed,
      PageFlagsBase* pageflags = nullptr, Residency* residency = nullptr)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);

  // Utility function to release free pages from a given `page_tracker`
  // and handle accounting.
  Length HandleReleaseFree(PageTracker* page_tracker)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);

  [[nodiscard]] MemoryModifyStatus Collapse(
      TrackerType* absl_nonnull pt,
      PreserveDonatedOnCollapse preserve_donated_on_collapse,
      CollapseReleasedHugePages collapse_released)
      ABSL_LOCKS_EXCLUDED(pageheap_lock);

  void OnCollapseSuccess(TrackerType* absl_nonnull pt,
                         PreserveDonatedOnCollapse preserve_donated_on_collapse,
                         CollapseReleasedHugePages collapse_released)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);

  // Utility function to handle a non-hugepage backed `page_tracker` and
  // mark its unmapped pages appropriately.
  Length HandleUnbackedHugePage(PageTracker* page_tracker,
                                const PageBitmap& unbacked)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);

 private:
  // This class wraps an array of N TrackerLists and a Bitmap storing which
  // elements are non-empty.
  template <size_t N>
  class PageTrackerLists : public HintedTrackerLists<TrackerType, N> {
   public:
    [[nodiscard]] HugeLength size() const {
      return NHugePages(HintedTrackerLists<TrackerType, N>::size());
    }
  };

  SubreleaseStats subrelease_stats_;

  // We group hugepages first by longest-free (as a measure of fragmentation),
  // then into kChunks chunks inside there by desirability of
  // allocation.
  static constexpr size_t kChunks = 8;
  // Which sub-bucket should this hugepage be in?
  // Computes a logarithmic allocation-count base chunk refined by shattered
  // multi-hole gap and prior-release state, clamped to [0, kChunks - 1].
  [[nodiscard]] size_t IndexFor(const TrackerType& pt) const;
  [[nodiscard]] size_t SparseIndexFor(const TrackerType& pt,
                                      Length longest) const;
  // Returns index in the tracker list for a given page tracker.
  [[nodiscard]] size_t ListFor(const TrackerType& pt) const;
  // Returns index for sparse alloclists.
  [[nodiscard]] size_t SparseListFor(Length longest, size_t chunk) const;
  // Returns index for dense alloclists.
  [[nodiscard]] size_t DenseListFor(size_t nallocs) const;
  static constexpr size_t kNumLists = kPagesPerHugePage.raw_num() * kChunks;

  struct DensityTrackerLists {
    PageTrackerLists<kNumLists> sparse;
    PageTrackerLists<kPagesPerHugePage.raw_num()> dense;
    [[nodiscard]] TrackerType* GetLeast(AccessDensityPrediction type,
                                        size_t listindex) {
      if (type == AccessDensityPrediction::kSparse) {
        return sparse.GetLeast(listindex);
      }
      return dense.GetLeast(listindex);
    }
    // With FillerAppendOnFree::kEnabled, pt goes to the back of its list;
    // otherwise it goes to the front.
    void Add(TrackerType* pt, size_t listindex, AccessDensityPrediction type,
             FillerAppendOnFree append) {
      const bool prepend = append == FillerAppendOnFree::kDisabled;
      if (type == AccessDensityPrediction::kSparse) {
        sparse.Add(pt, listindex, prepend);
      } else {
        dense.Add(pt, listindex, prepend);
      }
    }
    void Remove(TrackerType* pt, size_t listindex,
                AccessDensityPrediction type) {
      if (type == AccessDensityPrediction::kSparse) {
        sparse.Remove(pt, listindex);
      } else {
        dense.Remove(pt, listindex);
      }
    }
    template <typename Functor>
    void Iter(const Functor& func, size_t sparse_start = 0,
              size_t dense_start = 0) const {
      if (sparse.size() > NHugePages(0)) {
        sparse.Iter(func, sparse_start);
      }
      if (dense.size() > NHugePages(0)) {
        dense.Iter(func, dense_start);
      }
    }
  };

  struct RegularDensityTrackerLists {
    enum class WaypointState : uint8_t {
      kEmpty = 0,
      kSingleBucket = 1,
      kInvalid = 2,
    };

    PageTrackerLists<kNumLists> sparse;
    PageTrackerLists<kPagesPerHugePage.raw_num()> dense;
    TrackerType* mid_[7] = {nullptr, nullptr, nullptr, nullptr,
                            nullptr, nullptr, nullptr};
    double wp_min_sampled_time_ = 0.0;
    uint32_t wp_max_nobj_ = 0;
    uint16_t wp_idx_ = 0;
    WaypointState wp_state_ = WaypointState::kInvalid;
    uint8_t wp_sampled_mode_ = 0;

    void InvalidateSparseWaypoints() {
      if (ABSL_PREDICT_FALSE(wp_state_ != WaypointState::kInvalid)) {
        wp_state_ = WaypointState::kInvalid;
        wp_sampled_mode_ = 0;
      }
    }

    [[nodiscard]] bool HasValidWaypoints() const {
      return wp_state_ == WaypointState::kSingleBucket;
    }

    void RecordSparseAllocNObjects(size_t n) {
      if (ABSL_PREDICT_FALSE(n > wp_max_nobj_)) {
        if (ABSL_PREDICT_TRUE(n <= std::numeric_limits<uint32_t>::max())) {
          wp_max_nobj_ = static_cast<uint32_t>(n);
        } else {
          wp_state_ = WaypointState::kInvalid;
          wp_sampled_mode_ = 0;
        }
      }
    }

    [[nodiscard]] size_t wp_max_nobj() const { return wp_max_nobj_; }

    [[nodiscard]] TrackerType* GetLeast(AccessDensityPrediction type,
                                        size_t listindex) {
      if (type == AccessDensityPrediction::kSparse) {
        InvalidateSparseWaypoints();
        return sparse.GetLeast(listindex);
      }
      return dense.GetLeast(listindex);
    }

    void Add(TrackerType* pt, size_t listindex, AccessDensityPrediction type,
             FillerAppendOnFree append) {
      const bool prepend = append == FillerAppendOnFree::kDisabled;
      if (type == AccessDensityPrediction::kSparse) {
        InvalidateSparseWaypoints();
        sparse.Add(pt, listindex, prepend);
      } else {
        dense.Add(pt, listindex, prepend);
      }
    }

    void Remove(TrackerType* pt, size_t listindex,
                AccessDensityPrediction type) {
      if (type == AccessDensityPrediction::kSparse) {
        InvalidateSparseWaypoints();
        sparse.Remove(pt, listindex);
      } else {
        dense.Remove(pt, listindex);
      }
    }

    template <typename Functor>
    void Iter(const Functor& func, size_t sparse_start = 0,
              size_t dense_start = 0) const {
      if (sparse.size() > NHugePages(0)) {
        sparse.Iter(func, sparse_start);
      }
      if (dense.size() > NHugePages(0)) {
        dense.Iter(func, dense_start);
      }
    }

    [[nodiscard]] bool HasWaypointsFor(size_t idx, size_t total) const {
      return wp_state_ == WaypointState::kSingleBucket && wp_idx_ == idx &&
             total >= 32;
    }

    [[nodiscard]] bool SampledGuaranteedFresh(double clock_now,
                                              double interval_cycles) const {
      if (wp_state_ != WaypointState::kSingleBucket) return false;
      if (wp_sampled_mode_ == 1) return true;
      if (wp_sampled_mode_ == 2) {
        return std::max<double>(clock_now - wp_min_sampled_time_, 0.0) <=
               interval_cycles;
      }
      return false;
    }

    void SetWaypoints(size_t idx, TrackerType* const (&m)[7], size_t max_nobj) {
      if (ABSL_PREDICT_FALSE(max_nobj > std::numeric_limits<uint32_t>::max())) {
        wp_state_ = WaypointState::kInvalid;
        wp_sampled_mode_ = 0;
        return;
      }
      for (size_t k = 0; k < 7; ++k) {
        mid_[k] = m[k];
      }
      wp_idx_ = static_cast<uint16_t>(idx);
      wp_max_nobj_ = static_cast<uint32_t>(max_nobj);
      wp_state_ = WaypointState::kSingleBucket;
      wp_sampled_mode_ = 0;
    }

    void RecordSampledScanComplete(bool has_any_sampled,
                                   double min_sampled_rt) {
      if (wp_state_ != WaypointState::kSingleBucket) return;
      if (!has_any_sampled) {
        wp_sampled_mode_ = 1;
      } else {
        wp_min_sampled_time_ = min_sampled_rt;
        wp_sampled_mode_ = 2;
      }
    }

    [[nodiscard]] TrackerType* mid(size_t k) const { return mid_[k]; }
  };

  // List of hugepages from which no pages have been released to the OS.
  RegularDensityTrackerLists regular_alloc_;
  PageTrackerLists<kPagesPerHugePage.raw_num()> donated_alloc_;
  // Partially released ones that we are trying to release.
  //
  // regular_alloc_partial_released_ contains huge pages that are partially
  // allocated, partially free, and partially returned to the OS.
  //
  // regular_alloc_released_:  This list contains huge pages whose pages are
  // either allocated or returned to the OS.  There are no pages that are free,
  // but not returned to the OS.
  DensityTrackerLists regular_alloc_partial_released_;
  DensityTrackerLists regular_alloc_released_;

  // Records a list of fully freed trackers. We might end up with trackers that
  // are fully freed, but not deleted, when: the trackers are being userspace-
  // collapsed, and an intermediate Put operation deallocates all the pages
  // in the tracker. The list temporarily holds these trackers before they are
  // deleted, once the collapse operation completes.
  TList<TrackerType> fully_freed_trackers_;

  HugePageTreatmentStats treatment_stats_ ABSL_GUARDED_BY(pageheap_lock);

  // n_used_released_ contains the number of pages in huge pages that are not
  // free (i.e., allocated).  Only the hugepages in regular_alloc_released_ are
  // considered.
  Length n_used_released_[AccessDensityPrediction::kPredictionCounts];

  uint32_t n_was_released_[AccessDensityPrediction::kPredictionCounts] = {0, 0};

  // RemoveFromFillerList pt from the appropriate PageTrackerList.
  void RemoveFromFillerList(TrackerType* absl_nonnull pt);
  // Put pt in the appropriate PageTrackerList.  With
  // FillerAppendOnFree::kEnabled, pt goes to the back of its list and becomes
  // the last allocation target among hugepages in that list; otherwise it is
  // placed at the front.
  void AddToFillerList(TrackerType* absl_nonnull pt, FillerAppendOnFree append);
  template <typename IterT>
  ABSL_ATTRIBUTE_NOINLINE bool ScanSparseBucketWithSampled(
      IterT& f, IterT& b, SampledTrackerTreatment& sampled,
      HugePageUnbackedTrackerTreatment<TrackerType>& unbacked,
      bool& sampled_not_full) ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);
  template <typename IterT>
  ABSL_ATTRIBUTE_NOINLINE void ScanSparseBucketUnbackedOnly(
      IterT f, IterT b, HugePageUnbackedTrackerTreatment<TrackerType>& unbacked)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);
  [[nodiscard]] static ABSL_ATTRIBUTE_ALWAYS_INLINE bool HasBackedFreeRange(
      const TrackerType* absl_nonnull pt, Length n)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock) {
    if (!pt->released() || (pt->free_pages() - pt->released_pages()) < n) {
      return false;
    }
    if (n == Length(1)) return true;
    const PageBitmap occupied =
        pt->allocated_pages_bitmap() | pt->released_by_page();
    size_t idx = 0;
    size_t pos = 0;
    size_t len = 0;
    while (occupied.NextFreeRange(idx, &pos, &len)) {
      if (len >= n.raw_num()) return true;
      idx = pos + len;
    }
    return false;
  }
  [[nodiscard]] ABSL_ATTRIBUTE_NOINLINE TryGetResult TryGetSlow(
      Length n, SpanAllocInfo span_alloc_info, PreferBackedPages prefer_backed,
      PreferReleasedOverDonated prefer_released_over_donated,
      TrackerType* absl_nullable reg_tracker = nullptr, size_t reg_index = 0)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);
  [[nodiscard]] ABSL_ATTRIBUTE_NOINLINE TrackerType* absl_nullable
  TryPickBackedPartialSparse(Length n, size_t listindex, Length reg_longest)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);
  [[nodiscard]] ABSL_ATTRIBUTE_NOINLINE TrackerType* absl_nullable PutSlow(
      TrackerType* absl_nonnull pt, Range r, SpanAllocInfo span_alloc_info,
      FillerAppendOnFree append_on_free)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);
  // Retires a tracker that has become empty.  Returns pt if the caller now owns
  // it; returns nullptr if pt was parked on fully_freed_trackers_ because a
  // concurrent operation still holds a pointer to it.  May drop and reacquire
  // pageheap_lock.
  [[nodiscard]] ABSL_ATTRIBUTE_NOINLINE TrackerType* absl_nullable
  HandleFullyFreedTracker(TrackerType* absl_nonnull pt, int64_t now)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);
  void UnbackFullyFreedTracker(TrackerType* absl_nonnull pt)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);
  // Like AddToFillerList(), but for use when donating from the tail of a
  // multi-hugepage allocation.
  void DonateToFillerList(TrackerType* absl_nonnull pt);

  void PrintAllocStatsInPbtxt(absl::string_view field, PbtxtRegion& hpaa,
                              const HugePageFillerStats& stats,
                              AccessDensityPrediction count) const;

  void RecordLifetime(const TrackerType* pt, int64_t now);
  // was_released is tracked only for hugepages that are not in the released
  // state.  Clears it, and the count of such hugepages, once pt has been
  // released from again or is being retired.
  void ClearWasReleased(TrackerType* absl_nonnull pt)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);

  // CompareForSubrelease identifies the worse candidate for subrelease, between
  // the choice of huge pages a and b.
  struct CompareForSubrelease {
    SubreleaseOrderByAllocationTime order_by_allocation_time;

    [[nodiscard]] bool operator()(const TrackerType* absl_nonnull a,
                                  const TrackerType* absl_nonnull b) const {
      TC_ASSERT_NE(a, nullptr);
      TC_ASSERT_NE(b, nullptr);

      if (ABSL_PREDICT_FALSE(order_by_allocation_time ==
                             SubreleaseOrderByAllocationTime::kEnabled)) {
        // Group occupancy into 128 KiB bands (1/16th of a 2 MiB hugepage:
        // 32/16/4 pages on 4K/8K/32K builds, and 1 page on 256K builds where a
        // single TCMalloc page is already 256 KiB).
        constexpr Length kOccupancyBand = BytesToLengthCeil(kHugePageSize / 16);
        const size_t bucket_a = a->used_pages() / kOccupancyBand;
        const size_t bucket_b = b->used_pages() / kOccupancyBand;
        if (bucket_a != bucket_b) return bucket_a < bucket_b;
        if (a->HasDenseSpans() != b->HasDenseSpans()) {
          return !a->HasDenseSpans();
        }
        return a->LastAllocationTime() < b->LastAllocationTime();
      }

      if (a->used_pages() != b->used_pages()) {
        return a->used_pages() < b->used_pages();
      }
      // If 'a' has dense spans, then we do not prefer to release from 'a'
      // compared to 'b'.
      if (a->HasDenseSpans() != b->HasDenseSpans()) {
        return !a->HasDenseSpans();
      }
      if (a->donated() != b->donated()) {
        return !a->donated();
      }
      // Protect 1..2-span nearly-drained trackers so they empty whole;
      // otherwise break more shattered (smaller longest_free_range) trackers
      // first.
      const size_t hp_pages = kPagesPerHugePage.raw_num();
      const size_t a_key = a->longest_free_range().raw_num() +
                           (a->nallocs() <= 2 ? hp_pages : 0);
      const size_t b_key = b->longest_free_range().raw_num() +
                           (b->nallocs() <= 2 ? hp_pages : 0);
      return a_key < b_key;
    }
  };

  // SelectCandidates identifies the candidates.size() best candidates in the
  // given tracker list.
  //
  // To support gathering candidates from multiple tracker lists,
  // current_candidates is nonzero.
  template <size_t N>
  [[nodiscard]] static int SelectCandidates(
      absl::Span<TrackerType*> candidates, int current_candidates,
      const PageTrackerLists<N>& tracker_list, size_t tracker_start,
      Length min_free_pages,
      SubreleaseOrderByAllocationTime order_by_allocation_time);

  // Unbacks pt's free pages with pageheap_lock dropped, keeping pt off the
  // filler lists meanwhile.  pt must be pinned (DontFreeTracker) by the caller
  // so that a concurrent Put that empties it parks it on fully_freed_trackers_
  // instead of returning it.  Returns the number of pages released.
  Length ReleaseFreeFromTracker(TrackerType* absl_nonnull pt)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);

  // Release desired pages from the page trackers in candidates.  Returns the
  // number of pages released.  hit_limit is true when the release was
  // triggered by reaching the tcmalloc limit.  Drops and reacquires
  // pageheap_lock while unbacking; every candidate must be pinned
  // (PinForRelease) by SelectCandidates and is unpinned here.
  Length ReleaseCandidates(
      absl::Span<TrackerType* absl_nonnull> candidates, Length target,
      bool hit_limit, MinFreePagesToBreak min_free_pages,
      SubreleaseOrderByAllocationTime order_by_allocation_time)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);

  HugeLength size_;

  Length pages_allocated_[AccessDensityPrediction::kPredictionCounts];
  Length n_used_partial_released_[AccessDensityPrediction::kPredictionCounts];
  Length unmapped_;
  Clock clock_;

  // Functionality related to time series tracking.
  ABSL_ATTRIBUTE_ALWAYS_INLINE void UpdateFillerStatsTracker(int64_t now);
  using StatsTrackerType = SubreleaseStatsTracker<600>;
  StatsTrackerType fillerstats_tracker_;

  // Lifetime tracking for completely-freed hugepages
  LifetimeHistogram lifetime_histo_[AccessDensityPrediction::kPredictionCounts];
  PageHistogram<uint64_t, /*kOffset=*/1> broken_hugepage_freed_pages_histo_
      ABSL_GUARDED_BY(pageheap_lock);

  Length unmapping_unaccounted_;
  uint32_t n_in_flight_release_[AccessDensityPrediction::kPredictionCounts] = {
      0, 0};
  const float ms_per_cycle_;
  const MemoryTag tag_;
  SubreleaseUnbackedMode subrelease_unbacked_mode_;
  uint8_t max_backoff_delay_ ABSL_GUARDED_BY(pageheap_lock) = 1;
  uint8_t current_backoff_delay_ ABSL_GUARDED_BY(pageheap_lock) = 0;
  MemoryModifyFunction& unback_without_lock_;
  MemoryModifyFunction& collapse_;
  MemoryTagFunction& set_anon_vma_name_;
  ExponentialBiased::State rng_{42};
};

template <class TrackerType>
inline HugePageFiller<TrackerType>::HugePageFiller(
    MemoryTag tag, MemoryModifyFunction& unback_without_lock,
    MemoryModifyFunction& collapse, MemoryTagFunction& set_anon_vma_name,
    SubreleaseUnbackedMode subrelease_unbacked_mode)
    : HugePageFiller(Clock{.now = absl::base_internal::CycleClock::Now,
                           .freq = absl::base_internal::CycleClock::Frequency},
                     tag, unback_without_lock, collapse, set_anon_vma_name,
                     subrelease_unbacked_mode) {}

// For testing with mock clock
template <class TrackerType>
inline HugePageFiller<TrackerType>::HugePageFiller(
    Clock clock, MemoryTag tag, MemoryModifyFunction& unback_without_lock,
    MemoryModifyFunction& collapse, MemoryTagFunction& set_anon_vma_name,
    SubreleaseUnbackedMode subrelease_unbacked_mode)
    : size_(NHugePages(0)),
      clock_(clock),
      fillerstats_tracker_(clock, absl::Minutes(10), absl::Minutes(5)),
      ms_per_cycle_(static_cast<float>(1000.0 / clock.freq())),
      tag_(tag),
      subrelease_unbacked_mode_(subrelease_unbacked_mode),
      unback_without_lock_(unback_without_lock),
      collapse_(collapse),
      set_anon_vma_name_(set_anon_vma_name) {}

template <class TrackerType>
ABSL_ATTRIBUTE_ALWAYS_INLINE inline
    typename HugePageFiller<TrackerType>::TryGetResult
    HugePageFiller<TrackerType>::TryGet(
        Length n, SpanAllocInfo span_alloc_info,
        PreferBackedPages prefer_backed,
        PreferReleasedOverDonated prefer_released_over_donated) {
  TC_ASSERT_GT(n, Length(0));
  TC_ASSERT(span_alloc_info.density == AccessDensityPrediction::kSparse ||
            n == Length(1));

  // How do we choose which hugepage to allocate from (among those with
  // a free range of at least n?) Our goal is to be as space-efficient
  // as possible, which leads to two priorities:
  //
  // (1) avoid fragmentation; keep free ranges in a hugepage as long
  //     as possible. This maintains our ability to satisfy large
  //     requests without allocating new hugepages
  // (2) fill mostly-full hugepages more; let mostly-empty hugepages
  //     empty out.  This lets us recover totally empty hugepages (and
  //     return them to the OS.)
  //
  // In practice, avoiding fragmentation is by far more important:
  // space usage can explode if we don't zealously guard large free ranges.
  //
  // Our primary measure of fragmentation of a hugepage by a proxy measure: the
  // longest free range it contains. If this is short, any free space is
  // probably fairly fragmented.  It also allows us to instantly know if a
  // hugepage can support a given allocation.
  //
  // We quantize the number of allocations in a hugepage (chunked
  // logarithmically.) We favor allocating from hugepages with many allocations
  // already present, which helps with (2) above. Note that using the number of
  // allocations works substantially better than the number of allocated pages;
  // to first order allocations of any size are about as likely to be freed, and
  // so (by simple binomial probability distributions) we're more likely to
  // empty out a hugepage with 2 5-page allocations than one with 5 1-pages.
  //
  // The above suggests using the hugepage with the shortest longest empty
  // range, breaking ties in favor of fewest number of allocations. This works
  // well for most workloads but caused bad page heap fragmentation for some:
  // b/63301358 and b/138618726. The intuition for what went wrong is
  // that although the tail of large allocations is donated to the Filler (see
  // HugePageAwareAllocator::AllocRawHugepages) for use, we don't actually
  // want to use them until the regular Filler hugepages are used up. That
  // way, they can be reassembled as a single large hugepage range if the
  // large allocation is freed.
  // Some workloads can tickle this discrepancy a lot, because they have a lot
  // of large, medium-lifetime allocations. To fix this we treat hugepages
  // that are freshly donated as less preferable than hugepages that have been
  // already used for small allocations, regardless of their longest_free_range.
  //
  // Overall our allocation preference is:
  //  - We prefer allocating from used freelists rather than freshly donated
  //  - We prefer donated pages over previously released hugepages ones (unless
  //    prefer_released_over_donated is kEnabled, in which case we search
  //    previously released hugepages before donated ones)
  //  - Among donated freelists we prefer smaller longest_free_range
  //  - Among used freelists we prefer smaller longest_free_range
  //    with ties broken by (quantized) alloc counts
  //
  // We group hugepages by longest_free_range and quantized alloc count and
  // store each group in a TrackerList. All freshly-donated groups are stored
  // in a "donated" array and the groups with (possibly prior) small allocs are
  // stored in a "regular" array. Each of these arrays is encapsulated in a
  // PageTrackerLists object, which stores the array together with a bitmap to
  // quickly find non-empty lists. The lists are ordered to satisfy the
  // following two useful properties:
  //
  // - later (nonempty) freelists can always fulfill requests that
  //   earlier ones could.
  // - earlier freelists, by the above criteria, are preferred targets
  //   for allocation.
  //
  // So all we have to do is find the first nonempty freelist in the regular
  // PageTrackerList that *could* support our allocation, and it will be our
  // best choice. If there is none we repeat with the donated PageTrackerList.
  ASSUME(n < kPagesPerHugePage);
  const AccessDensityPrediction type = span_alloc_info.density;
  if (ABSL_PREDICT_TRUE(type == AccessDensityPrediction::kSparse)) {
    const size_t listindex = SparseListFor(n, /*chunk=*/0);
    const auto reg_peek = regular_alloc_.sparse.PeekLeast(listindex);
    if (ABSL_PREDICT_FALSE(
            reg_peek.tracker == nullptr ||
            (n_used_partial_released_[AccessDensityPrediction::kSparse] >
                 Length(0) &&
             (reg_peek.index / kChunks) >=
                 n.raw_num() + std::max<size_t>(1, n.raw_num() >> 3)))) {
      return TryGetSlow(n, span_alloc_info, prefer_backed,
                        prefer_released_over_donated, reg_peek.tracker,
                        reg_peek.index);
    }
    TrackerType* pt = reg_peek.tracker;
    TC_ASSERT(!pt->donated());
    TC_ASSERT_GE(pt->longest_free_range(), n);
    TC_ASSERT(!pt->BeingReleased());
    TC_ASSERT(!pt->released());
    TC_ASSERT(pt->unbroken() ||
              subrelease_unbacked_mode_ == SubreleaseUnbackedMode::kDisabled);

    const int64_t now = clock_.now();
    if (ABSL_PREDICT_FALSE(pt->GetTagState().sampled_for_tagging)) {
      pt->RecordFeatures();
    }
    pt->SetLastAllocationTime(now);
    const auto page_allocation = pt->Get(n, span_alloc_info, prefer_backed);
    pages_allocated_[AccessDensityPrediction::kSparse] += n;
    const Length longest = pt->longest_free_range();
    const size_t new_index =
        SparseListFor(longest, SparseIndexFor(*pt, longest));
    if (new_index != reg_peek.index) {
      regular_alloc_.InvalidateSparseWaypoints();
      regular_alloc_.sparse.Move(pt, reg_peek.index, new_index,
                                 /*prepend=*/true);
    } else if (ABSL_PREDICT_FALSE(regular_alloc_.HasValidWaypoints())) {
      regular_alloc_.RecordSparseAllocNObjects(pt->nobjects());
    }
    TC_ASSERT(!pt->donated());
    UpdateFillerStatsTracker(now);
    TC_ASSERT_EQ(page_allocation.previously_unbacked, Length(0));
    return {pt, page_allocation.page, /*from_released=*/false};
  }

  if (ABSL_PREDICT_FALSE(
          n_used_partial_released_[AccessDensityPrediction::kDense] >
          Length(0))) {
    return TryGetSlow(n, span_alloc_info, prefer_backed,
                      prefer_released_over_donated);
  }
  const size_t listindex =
      DenseListFor(/*nallocs=*/kPagesPerHugePage.raw_num() - 1);
  const auto dense_peek = regular_alloc_.dense.PeekLeast(listindex);
  TrackerType* pt = dense_peek.tracker;
  if (ABSL_PREDICT_FALSE(pt == nullptr)) {
    return TryGetSlow(n, span_alloc_info, prefer_backed,
                      prefer_released_over_donated);
  }
  TC_ASSERT(!pt->donated());
  TC_ASSERT_GE(pt->longest_free_range(), n);
  TC_ASSERT(pt->HasDenseSpans());
  TC_ASSERT(!pt->BeingReleased());
  TC_ASSERT(!pt->released());
  TC_ASSERT(pt->unbroken() ||
            subrelease_unbacked_mode_ == SubreleaseUnbackedMode::kDisabled);

  const int64_t now = clock_.now();
  if (ABSL_PREDICT_FALSE(pt->GetTagState().sampled_for_tagging)) {
    pt->RecordFeatures();
  }
  pt->SetLastAllocationTime(now);
  const auto page_allocation = pt->Get(n, span_alloc_info, prefer_backed);
  pages_allocated_[AccessDensityPrediction::kDense] += n;
  const size_t new_index = DenseListFor(pt->nallocs());
  if (new_index != dense_peek.index) {
    regular_alloc_.dense.Move(pt, dense_peek.index, new_index,
                              /*prepend=*/true);
  }
  TC_ASSERT(!pt->donated());
  UpdateFillerStatsTracker(now);
  TC_ASSERT_EQ(page_allocation.previously_unbacked, Length(0));
  return {pt, page_allocation.page, /*from_released=*/false};
}

template <class TrackerType>
ABSL_ATTRIBUTE_NOINLINE typename HugePageFiller<TrackerType>::TryGetResult
HugePageFiller<TrackerType>::TryGetSlow(
    Length n, SpanAllocInfo span_alloc_info, PreferBackedPages prefer_backed,
    PreferReleasedOverDonated prefer_released_over_donated,
    TrackerType* absl_nullable reg_tracker, size_t reg_index) {
  ASSUME(n < kPagesPerHugePage);
  TrackerType* pt;
  bool was_released = false;
  bool from_regular_peek = false;
  size_t regular_peek_index = 0;
  PreferBackedPages effective_prefer_backed = prefer_backed;
  const AccessDensityPrediction type = span_alloc_info.density;
  do {
    if (type == AccessDensityPrediction::kSparse) {
      const size_t listindex = SparseListFor(n, /*chunk=*/0);
      if (reg_tracker != nullptr) {
        if (regular_alloc_partial_released_.sparse.size() > NHugePages(0)) {
          if (TrackerType* pt_part = TryPickBackedPartialSparse(
                  n, listindex, Length(reg_index / kChunks));
              pt_part != nullptr) {
            pt = pt_part;
            was_released = pt->released();
            effective_prefer_backed = PreferBackedPages::kEnabled;
            break;
          }
        }
        pt = reg_tracker;
        regular_peek_index = reg_index;
        from_regular_peek = true;
        TC_ASSERT(!pt->donated());
        break;
      }
      if (prefer_released_over_donated ==
              PreferReleasedOverDonated::kDisabled &&
          donated_alloc_.size() > NHugePages(0)) {
        pt = donated_alloc_.GetLeast(n.raw_num());
        if (pt) {
          break;
        }
      }
      if (regular_alloc_partial_released_.sparse.size() > NHugePages(0)) {
        if (regular_alloc_partial_released_.sparse.size() > NHugePages(1)) {
          if (TrackerType* pt_part =
                  TryPickBackedPartialSparse(n, listindex, kPagesPerHugePage);
              pt_part != nullptr) {
            pt = pt_part;
            was_released = pt->released();
            effective_prefer_backed = PreferBackedPages::kEnabled;
            break;
          }
        }
        pt = regular_alloc_partial_released_.sparse.GetLeast(listindex);
        if (pt) {
          TC_ASSERT(!pt->donated());
          was_released = pt->released();
          TC_ASSERT_GE(n_used_partial_released_[type], pt->used_pages());
          n_used_partial_released_[type] -= pt->used_pages();
          break;
        }
      }
      if (regular_alloc_released_.sparse.size() > NHugePages(0)) {
        pt = regular_alloc_released_.sparse.GetLeast(listindex);
        if (pt) {
          TC_ASSERT(!pt->donated());
          was_released = pt->released();
          TC_ASSERT_GE(n_used_released_[type], pt->used_pages());
          n_used_released_[type] -= pt->used_pages();
          break;
        }
      }
      if (prefer_released_over_donated == PreferReleasedOverDonated::kEnabled &&
          donated_alloc_.size() > NHugePages(0)) {
        pt = donated_alloc_.GetLeast(n.raw_num());
        if (pt) {
          break;
        }
      }
    } else {
      const size_t listindex =
          DenseListFor(/*nallocs=*/kPagesPerHugePage.raw_num() - 1);
      if (regular_alloc_partial_released_.dense.size() > NHugePages(0)) {
        const auto dp =
            regular_alloc_partial_released_.dense.PeekLeast(listindex);
        if (dp.tracker != nullptr) {
          TrackerType* cand = nullptr;
          if (dp.tracker->free_pages() > dp.tracker->released_pages()) {
            cand = dp.tracker;
          } else {
            const auto& bkt = regular_alloc_partial_released_.dense[dp.index];
            auto it = bkt.begin();
            ++it;
            if (it != bkt.end() &&
                (*it)->free_pages() > (*it)->released_pages()) {
              cand = *it;
            }
          }
          if (cand != nullptr) {
            pt = cand;
            regular_alloc_partial_released_.dense.Remove(pt, dp.index);
            TC_ASSERT(!pt->donated());
            was_released = true;
            if (regular_alloc_.dense.size() > NHugePages(0) ||
                regular_alloc_partial_released_.dense.size() > NHugePages(0)) {
              effective_prefer_backed = PreferBackedPages::kEnabled;
            }
            TC_ASSERT_GE(n_used_partial_released_[type], pt->used_pages());
            n_used_partial_released_[type] -= pt->used_pages();
            break;
          }
        }
      }
      if (regular_alloc_.dense.size() > NHugePages(0)) {
        pt = regular_alloc_.dense.GetLeast(listindex);
        if (pt) {
          TC_ASSERT(!pt->donated());
          break;
        }
      }
      if (regular_alloc_partial_released_.dense.size() > NHugePages(0)) {
        pt = regular_alloc_partial_released_.dense.GetLeast(listindex);
        if (pt) {
          TC_ASSERT(!pt->donated());
          was_released = true;
          TC_ASSERT_GE(n_used_partial_released_[type], pt->used_pages());
          n_used_partial_released_[type] -= pt->used_pages();
          break;
        }
      }
      if (regular_alloc_released_.dense.size() > NHugePages(0)) {
        pt = regular_alloc_released_.dense.GetLeast(listindex);
        if (pt) {
          TC_ASSERT(!pt->donated());
          was_released = true;
          TC_ASSERT_GE(n_used_released_[type], pt->used_pages());
          n_used_released_[type] -= pt->used_pages();
          break;
        }
      }
    }
    return {nullptr, PageId{0}, false};
  } while (false);

  ASSUME(pt != nullptr);
  TC_ASSERT_GE(pt->longest_free_range(), n);
  TC_ASSERT(type == AccessDensityPrediction::kSparse || pt->HasDenseSpans());

  const int64_t now = clock_.now();
  if (ABSL_PREDICT_FALSE(pt->GetTagState().sampled_for_tagging)) {
    pt->RecordFeatures();
    pt->SetLastAllocationTime(now);
  }
  const auto page_allocation =
      pt->Get(n, span_alloc_info, effective_prefer_backed);
  pages_allocated_[type] += n;

  if (from_regular_peek) {
    TC_ASSERT(!was_released);
    const Length longest = pt->longest_free_range();
    const size_t new_index =
        SparseListFor(longest, SparseIndexFor(*pt, longest));
    if (new_index != regular_peek_index) {
      regular_alloc_.InvalidateSparseWaypoints();
      regular_alloc_.sparse.Move(pt, regular_peek_index, new_index,
                                 /*prepend=*/true);
    } else if (ABSL_PREDICT_FALSE(regular_alloc_.HasValidWaypoints())) {
      regular_alloc_.RecordSparseAllocNObjects(pt->nobjects());
    }
  } else {
    if (ABSL_PREDICT_FALSE(was_released && !pt->released() &&
                           !pt->was_released())) {
      pt->set_was_released(/*status=*/true);
      ++n_was_released_[type];
    }
    AddToFillerList(pt, FillerAppendOnFree::kDisabled);
    TC_ASSERT_GE(unmapped_, page_allocation.previously_unbacked);
    unmapped_ -= page_allocation.previously_unbacked;
  }
  TC_ASSERT(!pt->donated());
  UpdateFillerStatsTracker(now);
  TC_ASSERT(was_released || page_allocation.previously_unbacked == Length(0));
  return {pt, page_allocation.page,
          page_allocation.previously_unbacked > Length(0)};
}

template <class TrackerType>
void HugePageFiller<TrackerType>::RecordLifetime(const TrackerType* pt,
                                                 int64_t now) {
  const double elapsed = std::max<double>(0.0, now - pt->alloctime());
  const absl::Duration duration = absl::Milliseconds(elapsed * ms_per_cycle_);
  if (pt->HasDenseSpans()) {
    lifetime_histo_[AccessDensityPrediction::kDense].Record(duration);
  } else {
    lifetime_histo_[AccessDensityPrediction::kSparse].Record(duration);
  }
}

template <class TrackerType>
inline void HugePageFiller<TrackerType>::ClearWasReleased(TrackerType* pt) {
  if (!pt->was_released()) {
    return;
  }
  pt->set_was_released(/*status=*/false);
  if (pt->HasDenseSpans()) {
    --n_was_released_[AccessDensityPrediction::kDense];
  } else {
    --n_was_released_[AccessDensityPrediction::kSparse];
  }
}

template <class TrackerType>
ABSL_ATTRIBUTE_NOINLINE TrackerType* absl_nullable
HugePageFiller<TrackerType>::TryPickBackedPartialSparse(Length n,
                                                        size_t listindex,
                                                        Length reg_longest) {
  const Length min_slack(std::max<size_t>(1, n.raw_num() >> 3));
  const bool reg_miss = (reg_longest >= kPagesPerHugePage);
  if (!reg_miss && reg_longest < n + min_slack) {
    return nullptr;
  }
  const Length max_longest =
      reg_miss ? kPagesPerHugePage : (reg_longest - min_slack);
  const size_t limit = max_longest < kPagesPerHugePage
                           ? SparseListFor(max_longest, kChunks - 1)
                           : (kNumLists - 1);
  size_t cursor = listindex;
  for (int probes = 0; probes < 6 && cursor <= limit; ++probes) {
    const auto peek = regular_alloc_partial_released_.sparse.PeekLeast(cursor);
    TrackerType* pt = peek.tracker;
    if (pt == nullptr || peek.index > limit) break;
    TrackerType* chosen = nullptr;
    if (HasBackedFreeRange(pt, n)) {
      chosen = pt;
    } else {
      const auto& bkt = regular_alloc_partial_released_.sparse[peek.index];
      auto it = bkt.begin();
      ++it;
      if (it != bkt.end() && HasBackedFreeRange(*it, n)) {
        chosen = *it;
      }
    }
    if (chosen != nullptr) {
      regular_alloc_partial_released_.sparse.Remove(chosen, peek.index);
      TC_ASSERT(!chosen->donated());
      TC_ASSERT_GE(n_used_partial_released_[AccessDensityPrediction::kSparse],
                   chosen->used_pages());
      n_used_partial_released_[AccessDensityPrediction::kSparse] -=
          chosen->used_pages();
      return chosen;
    }
    cursor = peek.index + 1;
  }
  return nullptr;
}

// Marks r as usable by new allocations into *pt; returns pt if that hugepage is
// now empty (nullptr otherwise.)
//
// REQUIRES: pt is owned by this object (has been Contribute()), and {pt,
// Range(p, n)} was the result of a previous TryGet.
template <class TrackerType>
ABSL_ATTRIBUTE_ALWAYS_INLINE inline TrackerType*
HugePageFiller<TrackerType>::Put(TrackerType* pt, Range r,
                                 SpanAllocInfo span_alloc_info,
                                 FillerAppendOnFree append_on_free) {
  if (ABSL_PREDICT_FALSE(
          pt->BeingReleased() || pt->donated() || pt->released() ||
          (!pt->unbroken() &&
           subrelease_unbacked_mode_ != SubreleaseUnbackedMode::kDisabled))) {
    return PutSlow(pt, r, span_alloc_info, append_on_free);
  }

  const bool is_dense = pt->HasDenseSpans();
  size_t old_index;
  if (ABSL_PREDICT_TRUE(!is_dense)) {
    const Length longest = pt->longest_free_range();
    old_index = SparseListFor(longest, SparseIndexFor(*pt, longest));
  } else {
    old_index = DenseListFor(pt->nallocs());
  }
  pt->Put(r, span_alloc_info);
  const AccessDensityPrediction type = is_dense
                                           ? AccessDensityPrediction::kDense
                                           : AccessDensityPrediction::kSparse;
  TC_ASSERT_GE(pages_allocated_[type], r.n);
  pages_allocated_[type] -= r.n;

  const int64_t now = clock_.now();
  if (ABSL_PREDICT_FALSE(pt->fully_freed())) {
    regular_alloc_.Remove(pt, old_index, type);
    return HandleFullyFreedTracker(pt, now);
  }

  const bool prepend = (append_on_free == FillerAppendOnFree::kDisabled);
  if (ABSL_PREDICT_TRUE(!is_dense)) {
    const Length new_longest = pt->longest_free_range();
    const size_t new_index =
        SparseListFor(new_longest, SparseIndexFor(*pt, new_longest));
    if (old_index != new_index) {
      regular_alloc_.InvalidateSparseWaypoints();
      regular_alloc_.sparse.Move(pt, old_index, new_index, prepend);
    } else if ((prepend ? regular_alloc_.sparse[old_index].first()
                        : regular_alloc_.sparse[old_index].last()) != pt) {
      regular_alloc_.InvalidateSparseWaypoints();
      regular_alloc_.sparse.Remove(pt, old_index);
      regular_alloc_.sparse.Add(pt, new_index, prepend);
    }
  } else {
    TC_ASSERT_EQ(DenseListFor(pt->nallocs()), old_index + 1);
    regular_alloc_.dense.Move(pt, old_index, old_index + 1, prepend);
  }
  UpdateFillerStatsTracker(now);
  return nullptr;
}

template <class TrackerType>
ABSL_ATTRIBUTE_NOINLINE TrackerType* absl_nullable
HugePageFiller<TrackerType>::PutSlow(TrackerType* absl_nonnull pt, Range r,
                                     SpanAllocInfo span_alloc_info,
                                     FillerAppendOnFree append_on_free) {
  const int64_t now = clock_.now();
  const AccessDensityPrediction type = pt->HasDenseSpans()
                                           ? AccessDensityPrediction::kDense
                                           : AccessDensityPrediction::kSparse;
  RemoveFromFillerList(pt);
  pt->Put(r, span_alloc_info);
  TC_ASSERT_GE(pages_allocated_[type], r.n);
  pages_allocated_[type] -= r.n;

  if (ABSL_PREDICT_FALSE(pt->fully_freed() && !pt->BeingReleased())) {
    return HandleFullyFreedTracker(pt, now);
  }
  AddToFillerList(pt, append_on_free);
  UpdateFillerStatsTracker(now);
  return nullptr;
}

template <class TrackerType>
ABSL_ATTRIBUTE_NOINLINE TrackerType* absl_nullable
HugePageFiller<TrackerType>::HandleFullyFreedTracker(
    TrackerType* absl_nonnull pt, int64_t now) {
  TC_ASSERT_EQ(pt->nallocs(), 0);
  TC_ASSERT(!pt->BeingReleased());
  --size_;
  ClearWasReleased(pt);
  if (pt->released()) {
    const Length released_pages = pt->released_pages();
    TC_ASSERT_GE(unmapped_, released_pages);
    unmapped_ -= released_pages;

    if (!pt->BeingCollapsed()) {
      UnbackFullyFreedTracker(pt);
      // pageheap_lock may have been dropped for the unback.  Another thread may
      // have reported filler stats at a later time meanwhile, and reporting
      // with the earlier time below would read as a clock regression to the
      // time series tracker, which discards its demand history in response.
      now = clock_.now();
    }
  }

  RecordLifetime(pt, now);
  UpdateFillerStatsTracker(now);
  if (ABSL_PREDICT_FALSE(pt->DontFreeTracker())) {
    // A concurrent operation that dropped pageheap_lock still holds a pointer
    // to pt.  Park it until the last pin is cleared (FetchFullyFreedTracker),
    // which also resets its VMA name: the pinning treatment may still name it.
    AddToFillerList(pt, FillerAppendOnFree::kDisabled);
    return nullptr;
  }
  if (pt->GetTagState().sampled_for_tagging) {
    // Set the default region name if the tracked was sampled.
    pageheap_lock.unlock();
    pt->SetAnonVmaName(set_anon_vma_name_, /*name=*/std::nullopt);
    pageheap_lock.lock();
  }
  return pt;
}

template <class TrackerType>
inline void HugePageFiller<TrackerType>::UnbackFullyFreedTracker(
    TrackerType* pt) {
  TC_ASSERT(pt->fully_freed());
  TC_ASSERT(pt->released());
  const Length free_pages = kPagesPerHugePage;
  const Length released_pages = pt->released_pages();
  TC_ASSERT_GE(free_pages, released_pages);

  if (free_pages > released_pages) {
    // pt is partially released.  As the rest of the hugepage-aware
    // allocator works in terms of whole hugepages, we need to release the
    // rest of the hugepage.  This simplifies subsequent accounting by
    // allowing us to work with hugepage-granularity, rather than needing to
    // retain pt's state indefinitely.
    bool success =
        unback_without_lock_(HugeRange(pt->location(), NHugePages(1))).success;
    if (ABSL_PREDICT_TRUE(success)) {
      const Length unmapped = free_pages - released_pages;
      unmapping_unaccounted_ += unmapped;
      subrelease_stats_.total_pages_subreleased += unmapped;
    } else {
      pt->ResetReleased();
    }
  }
}

template <class TrackerType>
inline void HugePageFiller<TrackerType>::Contribute(
    TrackerType* pt, bool donated, SpanAllocInfo span_alloc_info) {
  // A contributed huge page should not yet be subreleased.
  TC_ASSERT_EQ(pt->released_pages(), Length(0));

  const AccessDensityPrediction type = span_alloc_info.density;

  // Decide whether to sample this tracker for tagging.
  rng_ = ExponentialBiased::NextRandom(rng_);
  pt->SetTagState(
      {.sampled_for_tagging = (ExponentialBiased::GetRandom(rng_) % 100 == 0)});

  pages_allocated_[type] += pt->used_pages();
  TC_ASSERT(!(type == AccessDensityPrediction::kDense && donated));
  if (donated) {
    TC_ASSERT(pt->was_donated());
    DonateToFillerList(pt);
  } else {
    if (type == AccessDensityPrediction::kDense) {
      pt->SetHasDenseSpans();
    }
    AddToFillerList(pt, FillerAppendOnFree::kDisabled);
  }

  ++size_;
  UpdateFillerStatsTracker(clock_.now());
}

template <class TrackerType>
template <size_t N>
inline int HugePageFiller<TrackerType>::SelectCandidates(
    absl::Span<TrackerType*> candidates, int current_candidates,
    const PageTrackerLists<N>& tracker_list, size_t tracker_start,
    Length min_free_pages,
    SubreleaseOrderByAllocationTime order_by_allocation_time) {
  if (tracker_list.size() == NHugePages(0)) {
    return current_candidates;
  }
  auto PushCandidate = [&](TrackerType& pt) GOOGLE_MALLOC_SECTION {
    TC_ASSERT_GT(pt.free_pages(), Length(0));
    TC_ASSERT_GT(pt.free_pages(), pt.released_pages());
    if (pt.free_pages() - pt.released_pages() < min_free_pages) {
      return;
    }

    // If the tracker is being collapsed, don't release it. Collapse might race
    // with the release, and we might collapse the pages that have been recently
    // released.
    if (pt.BeingCollapsed()) return;

    // If we have few candidates, we can avoid creating a heap.
    //
    // In ReleaseCandidates(), we unconditionally sort the list and linearly
    // iterate through it--rather than pop_heap repeatedly--so we only need the
    // heap for creating a bounded-size priority queue.
    if (current_candidates < candidates.size()) {
      candidates[current_candidates] = &pt;
      current_candidates++;

      if (current_candidates == candidates.size()) {
        std::make_heap(candidates.begin(), candidates.end(),
                       CompareForSubrelease{order_by_allocation_time});
      }
      return;
    }

    // Consider popping the worst candidate from our list.
#ifdef TCMALLOC_INTERNAL_LEGACY_LOCKING2
    if (CompareForSubrelease{order_by_allocation_time}(candidates[0], &pt)) {
      // pt is worse than the current worst.
      return;
    }
#else
    if (!CompareForSubrelease{order_by_allocation_time}(&pt, candidates[0])) {
      // pt is no better than the current worst.
      return;
    }
#endif

    std::pop_heap(candidates.begin(), candidates.begin() + current_candidates,
                  CompareForSubrelease{order_by_allocation_time});
    candidates[current_candidates - 1] = &pt;
    std::push_heap(candidates.begin(), candidates.begin() + current_candidates,
                   CompareForSubrelease{order_by_allocation_time});
  };

  tracker_list.Iter(PushCandidate, tracker_start);

  return current_candidates;
}

template <class TrackerType>
inline Length HugePageFiller<TrackerType>::ReleaseFreeFromTracker(
    TrackerType* pt) {
  TC_ASSERT(pt->DontFreeTracker());
  TC_ASSERT(!pt->BeingReleased());
  TC_ASSERT(!pt->fully_freed());
  TC_ASSERT_GT(pt->free_pages(), pt->released_pages());

  // Take pt off the filler lists so that no other thread can allocate from
  // it, collapse it, or move it between lists while its free pages are
  // unbacked with pageheap_lock dropped.  AddToFillerList accounts an in-flight
  // tracker as partially released rather than placing it on a list.
  RemoveFromFillerList(pt);
  pt->SetBeingReleased(true);
  AddToFillerList(pt, FillerAppendOnFree::kDisabled);

  // Account the pages about to be unbacked as unmapped before dropping
  // pageheap_lock.  Anything that inspects the filler meanwhile
  // (stats(), a concurrent PageAllocator::ShrinkToUsageLimit deciding how much
  // more to release) then sees the in-flight release as already done rather
  // than as backed free memory it must release again.  ReleaseFree may return
  // a different count: less if unback fails, more if a page freed into pt
  // ahead of its scan is picked up.
  const bool was_unbroken = pt->unbroken();
  const Length to_release = pt->free_pages() - pt->released_pages();
  unmapped_ += to_release;
  const Length ret = pt->ReleaseFree(unback_without_lock_);
  TC_ASSERT_GE(unmapped_, to_release);
  unmapped_ -= to_release;
  unmapped_ += ret;
  TC_ASSERT_GE(unmapped_, pt->released_pages());
  if (was_unbroken && !pt->unbroken() && ret > Length(0)) {
    broken_hugepage_freed_pages_histo_.Record(ret.raw_num());
  }

  RemoveFromFillerList(pt);
  pt->SetBeingReleased(false);

  if (ABSL_PREDICT_FALSE(pt->fully_freed())) {
    // A concurrent Put returned pt's last allocation while we were unbacking
    // and left retiring it to us.  pt is still pinned by our caller, so it is
    // parked on fully_freed_trackers_ for the caller to drain.  This may drop
    // pageheap_lock again to unback the rest of the hugepage.
    const int64_t now = clock_.now();
    [[maybe_unused]] TrackerType* freed = HandleFullyFreedTracker(pt, now);
    TC_ASSERT_EQ(freed, nullptr);
    return ret;
  }

  // If the candidate we just released from previously had was_released set,
  // clear it before computing ListFor(*pt) in AddToFillerList. was_released is
  // tracked only for pages that aren't in released state.
  if (pt->released()) {
    ClearWasReleased(pt);
  }
  AddToFillerList(pt, FillerAppendOnFree::kDisabled);
  return ret;
}

template <class TrackerType>
inline Length HugePageFiller<TrackerType>::ReleaseCandidates(
    absl::Span<TrackerType*> candidates, Length target, bool hit_limit,
    MinFreePagesToBreak min_free_pages,
    SubreleaseOrderByAllocationTime order_by_allocation_time) {
  absl::c_sort(candidates, CompareForSubrelease{order_by_allocation_time});

  // Pin every candidate before the first release drops pageheap_lock: a
  // concurrent Put that empties one must park it (HandleFullyFreedTracker)
  // rather than return it while we still hold a pointer to it.  The pin is a
  // count, so a concurrent ReleasePages (e.g. a hard-limit shrink on another
  // thread) may select the same tracker and release it first; each candidate
  // is re-validated below before it is used.
  for (TrackerType* candidate : candidates) {
    TC_ASSERT_NE(candidate, nullptr);
    candidate->PinForRelease();
  }

  Length total_released;
  HugeLength total_broken = NHugePages(0);
  for (TrackerType* best : candidates) {
    // pageheap_lock was dropped while earlier candidates were released, so
    // best may have been allocated from, emptied (and parked on
    // fully_freed_trackers_), released by another ReleasePages or a
    // treatment's HandleReleaseFree (possibly still in flight), or picked up
    // for collapse since it was selected.  Re-validate it; candidates we do
    // not use are just unpinned.
    const Length required_free_pages =
        best->released() ? Length(1)
                         : (best->HasDenseSpans() ? min_free_pages.dense
                                                  : min_free_pages.sparse);
    if (total_released >= target || best->fully_freed() ||
        best->BeingCollapsed() || best->BeingReleased() ||
        best->free_pages() <= best->released_pages() ||
        best->free_pages() - best->released_pages() < required_free_pages) {
      best->UnpinForRelease();
      continue;
    }

    const bool was_unbroken = best->unbroken();
    total_released += ReleaseFreeFromTracker(best);
    best->UnpinForRelease();
    // The hugepage is only broken if an unback succeeded.  best stayed pinned
    // while pageheap_lock was dropped, so no other release could break it.
    if (was_unbroken && !best->unbroken()) {
      ++total_broken;
    }
  }

  subrelease_stats_.num_pages_subreleased += total_released;
  subrelease_stats_.num_hugepages_broken += total_broken;

  // Keep separate stats if the on going release is triggered by reaching
  // tcmalloc limit
  if (hit_limit) {
    subrelease_stats_.total_pages_subreleased_due_to_limit += total_released;
    subrelease_stats_.total_hugepages_broken_due_to_limit += total_broken;
  }
  return total_released;
}

template <class TrackerType>
inline Length HugePageFiller<TrackerType>::FreePagesInPartialAllocs() const {
  return partial_released_huge_pages(AccessDensityPrediction::kSparse)
             .in_pages() +
         partial_released_huge_pages(AccessDensityPrediction::kDense)
             .in_pages() +
         regular_alloc_released_.sparse.size().in_pages() +
         regular_alloc_released_.dense.size().in_pages() -
         used_pages_in_any_subreleased() - unmapped_pages();
}

template <class TrackerType>
inline Length HugePageFiller<TrackerType>::GetDesiredSubreleasePages(
    Length desired, Length total_released, SkipSubreleaseIntervals intervals) {
  // Don't subrelease pages if it would push you under either the latest peak or
  // the sum of short-term demand fluctuation peak and long-term demand trend.
  // This is a bit subtle: We want the current *mapped* pages not to be below
  // the recent *demand* requirement, i.e., if we have a large amount of free
  // memory right now but demand is below the requirement, we still want to
  // subrelease.
  TC_ASSERT_LT(total_released, desired);
  if (!intervals.SkipSubreleaseEnabled()) {
    return desired;
  }
  UpdateFillerStatsTracker(clock_.now());
  Length required_pages;
  // As mentioned above, there are two ways to calculate the demand
  // requirement. We give priority to using the peak if peak_interval is set.
  if (intervals.IsPeakIntervalSet()) {
    required_pages =
        fillerstats_tracker_.GetRecentPeak(intervals.peak_interval);
  } else {
    required_pages = fillerstats_tracker_.GetRecentDemand(
        intervals.short_interval, intervals.long_interval);
  }

  Length current_pages = used_pages() + free_pages();

  if (required_pages != Length(0)) {
    Length new_desired;
    if (required_pages >= current_pages) {
      new_desired = total_released;
    } else {
      new_desired = total_released + (current_pages - required_pages);
    }

    if (new_desired >= desired) {
      return desired;
    }
    // Remaining target amount to release after applying skip subrelease. Note:
    // the remaining target should always be smaller or equal to the number of
    // free pages according to the mechanism (recent peak is always larger or
    // equal to current used_pages), however, we still calculate allowed release
    // using the minimum of the two to avoid relying on that assumption.
    Length releasable_pages =
        std::min(free_pages(), (new_desired - total_released));
    // Reports the amount of memory that we didn't release due to this
    // mechanism, but never more than skipped free pages. In other words,
    // skipped_pages is zero if all free pages are allowed to be released by
    // this mechanism. Note, only free pages in the smaller of the two
    // (current_pages and required_pages) are skipped, the rest are allowed to
    // be subreleased.
    Length skipped_pages =
        std::min((free_pages() - releasable_pages), (desired - new_desired));
    fillerstats_tracker_.ReportSkippedSubreleasePages(
        skipped_pages, std::min(current_pages, required_pages));
    return new_desired;
  }

  return desired;
}

// Tries to release desired pages by iteratively releasing from the emptiest
// possible hugepage and releasing its free memory to the system. Return the
// number of pages actually released.
template <class TrackerType>
inline Length HugePageFiller<TrackerType>::ReleasePages(
    Length desired, SkipSubreleaseIntervals intervals,
    ReleasePartialAllocPages release_partial_alloc_pages, bool hit_limit,
    MinFreePagesToBreak min_free_pages_to_break,
    SubreleaseOrderByAllocationTime order_by_allocation_time) {
  Length total_released;

  // If the feature to release all free pages in partially-released allocs is
  // enabled, we increase the desired number of pages below to the total number
  // of releasable pages in partially-released allocs. We disable this feature
  // for cases when hit_limit is set to true (i.e. when memory limit is hit).
  const bool release_all_from_partial_allocs =
      release_partial_alloc_pages == ReleasePartialAllocPages::kEnabled &&
      !hit_limit;
  if (ABSL_PREDICT_FALSE(release_all_from_partial_allocs)) {
    // If we have fewer than desired number of free pages in partial allocs, we
    // would try to release pages from full allocs as well (after we include
    // unaccounted unmapped pages and release from partial allocs). Else, we aim
    // to release up to the total number of free pages in partially-released
    // allocs.
    const Length from_partial_allocs = Length(
        kPartialAllocPagesRelease * FreePagesInPartialAllocs().raw_num());
    desired = std::max(desired, from_partial_allocs);
  }

  // We also do eager release, once we've called this at least once:
  // claim credit for anything that gets done.
  if (unmapping_unaccounted_ > Length(0)) {
    // TODO(ckennelly):  This may overshoot in releasing more than desired
    // pages.
    Length n = unmapping_unaccounted_;
    unmapping_unaccounted_ = Length(0);
    subrelease_stats_.num_pages_subreleased += n;
    subrelease_stats_.num_already_counted_pages_subreleased += n;
    total_released += n;
  }

  if (total_released >= desired) {
    return total_released;
  }

  // Only reduce desired if skip subrelease is on.
  //
  // Additionally, if we hit the limit, we should not be applying skip
  // subrelease.  OOM may be imminent.
  if (intervals.SkipSubreleaseEnabled() && !hit_limit) {
    desired = GetDesiredSubreleasePages(desired, total_released, intervals);
    if (desired <= total_released) {
      return total_released;
    }
  }

  // Optimize for releasing up to a huge page worth of small pages (scattered
  // over many parts of the filler).  Since we hold pageheap_lock, we cannot
  // allocate here.
  using CandidateArray =
      std::array<TrackerType*, kCandidatesForReleasingMemory>;

  while (total_released < desired) {
    CandidateArray candidates;
    // We can skip the first kChunks lists as they are known
    // to be 100% full. (Those lists are likely to be long.)
    //
    // We do not examine the regular_alloc_released_ lists, as only contain
    // completely released pages.
    int n_candidates = SelectCandidates(
        absl::MakeSpan(candidates), 0, regular_alloc_partial_released_.sparse,
        kChunks,
        /*min_free_pages=*/Length(1), order_by_allocation_time);
    n_candidates = SelectCandidates(absl::MakeSpan(candidates), n_candidates,
                                    regular_alloc_partial_released_.dense, 1,
                                    /*min_free_pages=*/Length(1),
                                    order_by_allocation_time);

    Length released = ReleaseCandidates(
        absl::MakeSpan(candidates.data(), n_candidates),
        desired - total_released, hit_limit,
        MinFreePagesToBreak{.dense = Length(1), .sparse = Length(1)},
        order_by_allocation_time);
    subrelease_stats_.num_partial_alloc_pages_subreleased += released;
    if (released == Length(0)) {
      break;
    }
    total_released += released;
  }

  // Only consider breaking up a hugepage if there are no partially released
  // pages.
  const MinFreePagesToBreak break_floor =
      hit_limit
          ? MinFreePagesToBreak{.dense = Length(1), .sparse = Length(1)}
          : MinFreePagesToBreak{
                .dense = std::max(min_free_pages_to_break.dense, Length(1)),
                .sparse = std::max(min_free_pages_to_break.sparse, Length(1)),
            };
  while (total_released < desired) {
    CandidateArray candidates;
    // TODO(b/199203282): revisit the order in which allocs are searched for
    // release candidates.
    //
    // We select candidate hugepages from few_objects_alloc_ first as we expect
    // hugepages in this alloc to become free earlier than those in other
    // allocs.
    int n_candidates =
        SelectCandidates(absl::MakeSpan(candidates), /*current_candidates=*/0,
                         regular_alloc_.sparse, kChunks, break_floor.sparse,
                         order_by_allocation_time);
    n_candidates = SelectCandidates(absl::MakeSpan(candidates), n_candidates,
                                    regular_alloc_.dense, 1, break_floor.dense,
                                    order_by_allocation_time);
    // TODO(b/138864853): Perhaps remove donated_alloc_ from here, it's not a
    // great candidate for partial release.
    if (break_floor.sparse < kPagesPerHugePage) {
      n_candidates =
          SelectCandidates(absl::MakeSpan(candidates), n_candidates,
                           donated_alloc_, break_floor.sparse.raw_num(),
                           break_floor.sparse, order_by_allocation_time);
    }

    Length released =
        ReleaseCandidates(absl::MakeSpan(candidates.data(), n_candidates),
                          desired - total_released, hit_limit, break_floor,
                          order_by_allocation_time);
    if (released == Length(0)) {
      break;
    }
    total_released += released;
  }

  return total_released;
}

template <class TrackerType>
inline void HugePageFiller<TrackerType>::AddSpanStats(
    SmallSpanStats* small, LargeSpanStats* large) const {
  auto loop = [&](const TrackerType& pt) { pt.AddSpanStats(small, large); };
  // We can skip the first kChunks lists as they are known to be
  // 100% full.
  if (donated_alloc_.size() > NHugePages(0)) {
    donated_alloc_.Iter(loop, 0);
  }

  regular_alloc_.Iter(loop, /*sparse_start=*/kChunks, /*dense_start=*/1);
  regular_alloc_partial_released_.Iter(loop);
  regular_alloc_released_.Iter(loop);
}

template <class TrackerType>
inline BackingStats HugePageFiller<TrackerType>::stats() const {
  BackingStats s;
  s.system_bytes = size_.in_bytes();
  s.free_bytes = free_pages().in_bytes();
  s.unmapped_bytes = unmapped_pages().in_bytes();
  return s;
}

template <class TrackerType>
inline HugePageFillerStats HugePageFiller<TrackerType>::GetStats() const {
  HugePageFillerStats stats;
  // Note kChunks, not kNumLists here--we're iterating *full* lists.
  for (size_t chunk = 0; chunk < kChunks; ++chunk) {
    size_t sparselist = SparseListFor(/*longest=*/Length(0), chunk);
    stats.n_full[AccessDensityPrediction::kSparse] +=
        NHugePages(regular_alloc_.sparse[sparselist].length());
  }

  size_t denselist = DenseListFor(/*nallocs=*/kPagesPerHugePage.raw_num());
  stats.n_full[AccessDensityPrediction::kDense] =
      NHugePages(regular_alloc_.dense[denselist].length());

  stats.n_full[AccessDensityPrediction::kPredictionCounts] =
      stats.n_full[AccessDensityPrediction::kSparse] +
      stats.n_full[AccessDensityPrediction::kDense];

  // We only use donated allocs for allocating sparse pages.
  stats.n_total[AccessDensityPrediction::kSparse] = donated_alloc_.size();

  stats.n_fully_released[AccessDensityPrediction::kSparse] =
      regular_alloc_released_.sparse.size();
  stats.n_fully_released[AccessDensityPrediction::kDense] =
      regular_alloc_released_.dense.size();

  stats.n_partial_released[AccessDensityPrediction::kSparse] =
      partial_released_huge_pages(AccessDensityPrediction::kSparse);
  stats.n_partial_released[AccessDensityPrediction::kDense] =
      partial_released_huge_pages(AccessDensityPrediction::kDense);

  stats.n_released[AccessDensityPrediction::kSparse] =
      stats.n_fully_released[AccessDensityPrediction::kSparse] +
      stats.n_partial_released[AccessDensityPrediction::kSparse];
  stats.n_released[AccessDensityPrediction::kDense] =
      stats.n_fully_released[AccessDensityPrediction::kDense] +
      stats.n_partial_released[AccessDensityPrediction::kDense];

  stats.n_total[AccessDensityPrediction::kSparse] +=
      stats.n_released[AccessDensityPrediction::kSparse] +
      regular_alloc_.sparse.size();
  stats.n_total[AccessDensityPrediction::kDense] +=
      stats.n_released[AccessDensityPrediction::kDense] +
      regular_alloc_.dense.size();

  stats.n_partial[AccessDensityPrediction::kSparse] =
      stats.n_total[AccessDensityPrediction::kSparse] -
      stats.n_released[AccessDensityPrediction::kSparse] -
      stats.n_full[AccessDensityPrediction::kSparse];
  stats.n_partial[AccessDensityPrediction::kDense] =
      stats.n_total[AccessDensityPrediction::kDense] -
      stats.n_released[AccessDensityPrediction::kDense] -
      stats.n_full[AccessDensityPrediction::kDense];

  // Collect total stats that is the sum of both kSparse and kDense allocs.
  stats.n_fully_released[AccessDensityPrediction::kPredictionCounts] =
      stats.n_fully_released[AccessDensityPrediction::kSparse] +
      stats.n_fully_released[AccessDensityPrediction::kDense];
  stats.n_partial_released[AccessDensityPrediction::kPredictionCounts] =
      stats.n_partial_released[AccessDensityPrediction::kSparse] +
      stats.n_partial_released[AccessDensityPrediction::kDense];
  stats.n_released[AccessDensityPrediction::kPredictionCounts] =
      stats.n_released[AccessDensityPrediction::kSparse] +
      stats.n_released[AccessDensityPrediction::kDense];

  stats.n_total[AccessDensityPrediction::kPredictionCounts] = size();
  stats.n_partial[AccessDensityPrediction::kPredictionCounts] =
      size() - stats.n_released[AccessDensityPrediction::kPredictionCounts] -
      stats.n_full[AccessDensityPrediction::kPredictionCounts];
  return stats;
}

// Returns true if backoff delay has reached the maximum threshold.
template <class TrackerType>
inline bool HugePageFiller<TrackerType>::ShouldBackoffFromCollapse() {
  // TODO(b/287498389): In addition to latency, consider backing off if collapse
  // fails too often.
  ++current_backoff_delay_;
  if (current_backoff_delay_ < max_backoff_delay_) {
    return true;
  }
  current_backoff_delay_ = 0;
  return false;
}

template <class TrackerType>
void HugePageFiller<TrackerType>::UpdateMaxBackoffDelay(
    absl::Duration latency) {
  // These latency thresholds are chosen empirically.
  const bool increase = latency > kMaxCollapseLatencyThreshold;
  const bool decrease = latency < kMinCollapseLatencyThreshold;
  if (increase) {
    max_backoff_delay_ = static_cast<uint8_t>(
        std::min<int>(max_backoff_delay_ << 1, kMaxBackoffDelay));
  } else if (decrease) {
    max_backoff_delay_ =
        static_cast<uint8_t>(std::max<int>(max_backoff_delay_ >> 1, 1));
  }
}

template <class TrackerType>
template <typename IterT>
ABSL_ATTRIBUTE_NOINLINE bool
HugePageFiller<TrackerType>::ScanSparseBucketWithSampled(
    IterT& f, IterT& b, SampledTrackerTreatment& sampled,
    HugePageUnbackedTrackerTreatment<TrackerType>& unbacked,
    bool& sampled_not_full) {
  constexpr int kMaxSampledToScan = 64;
  bool not_full = sampled_not_full;
  while (true) {
    TrackerType* pf = *f;
    TrackerType* pb = *b;
    if (ABSL_PREDICT_FALSE(pf == pb)) {
      if (ABSL_PREDICT_FALSE(pf->GetTagState().sampled_for_tagging)) {
        sampled.SelectEligibleTrackers(*pf);
        not_full = sampled.num_valid_trackers() < kMaxSampledToScan;
      }
#ifndef TCMALLOC_INTERNAL_LEGACY_LOCKING2
      if (!pf->GetHugePageResidencyState().maybe_hugepage_backed)
#endif
      {
        unbacked.SelectEligibleTrackers(*pf);
      }
      sampled_not_full = not_full;
      return true;
    }
    ++f;
    const bool even_end = (f == b);
    if (ABSL_PREDICT_TRUE(!even_end)) {
      --b;
    }
    if (ABSL_PREDICT_FALSE(pf->GetTagState().sampled_for_tagging)) {
      sampled.SelectEligibleTrackers(*pf);
      not_full = sampled.num_valid_trackers() < kMaxSampledToScan;
    }
#ifndef TCMALLOC_INTERNAL_LEGACY_LOCKING2
    if (!pf->GetHugePageResidencyState().maybe_hugepage_backed)
#endif
    {
#if ABSL_HAVE_CPP_ATTRIBUTE(clang::always_inline)
      [[clang::always_inline]]
#endif
      unbacked.SelectEligibleTrackers(*pf);
    }
    if (not_full && ABSL_PREDICT_FALSE(pb->GetTagState().sampled_for_tagging)) {
      sampled.SelectEligibleTrackers(*pb);
      not_full = sampled.num_valid_trackers() < kMaxSampledToScan;
    }
#ifndef TCMALLOC_INTERNAL_LEGACY_LOCKING2
    if (!pb->GetHugePageResidencyState().maybe_hugepage_backed)
#endif
    {
#if ABSL_HAVE_CPP_ATTRIBUTE(clang::always_inline)
      [[clang::always_inline]]
#endif
      unbacked.SelectEligibleTrackers(*pb);
    }
    if (ABSL_PREDICT_FALSE(even_end)) {
      sampled_not_full = not_full;
      return true;
    }
    if (ABSL_PREDICT_FALSE(!not_full)) {
      sampled_not_full = false;
      return false;
    }
  }
}

template <class TrackerType>
template <typename IterT>
ABSL_ATTRIBUTE_NOINLINE void
HugePageFiller<TrackerType>::ScanSparseBucketUnbackedOnly(
    IterT f, IterT b, HugePageUnbackedTrackerTreatment<TrackerType>& unbacked) {
  while (true) {
    TrackerType* pf = *f;
    TrackerType* pb = *b;
    if (ABSL_PREDICT_FALSE(pf == pb)) {
#ifndef TCMALLOC_INTERNAL_LEGACY_LOCKING2
      if (!pf->GetHugePageResidencyState().maybe_hugepage_backed)
#endif
      {
        unbacked.SelectEligibleTrackers(*pf);
      }
      return;
    }
    ++f;
    const bool even_end = (f == b);
    if (ABSL_PREDICT_TRUE(!even_end)) {
      --b;
    }
#ifndef TCMALLOC_INTERNAL_LEGACY_LOCKING2
    if (!pf->GetHugePageResidencyState().maybe_hugepage_backed)
#endif
    {
#if ABSL_HAVE_CPP_ATTRIBUTE(clang::always_inline)
      [[clang::always_inline]]
#endif
      unbacked.SelectEligibleTrackers(*pf);
    }
#ifndef TCMALLOC_INTERNAL_LEGACY_LOCKING2
    if (!pb->GetHugePageResidencyState().maybe_hugepage_backed)
#endif
    {
#if ABSL_HAVE_CPP_ATTRIBUTE(clang::always_inline)
      [[clang::always_inline]]
#endif
      unbacked.SelectEligibleTrackers(*pb);
    }
    if (ABSL_PREDICT_FALSE(even_end)) {
      return;
    }
  }
}

template <class TrackerType>
inline void HugePageFiller<TrackerType>::TreatHugepageTrackers(
    EnableCollapse enable_collapse,
    EnableUnfilteredCollapse enable_unfiltered_collapse,
    ReleaseStalePages release_stale_pages,
    PreserveDonatedOnCollapse preserve_donated_on_collapse,
    CollapseReleasedHugePages collapse_released,
    ReobserveHugepageBacked reobserve_hugepage_backed, PageFlagsBase* pageflags,
    Residency* residency) {
  if (enable_collapse == EnableCollapse::kEnabled &&
      ShouldBackoffFromCollapse()) {
    enable_collapse = EnableCollapse::kDisabled;
    ++treatment_stats_.collapse_intervals_skipped;
  }

  SampledTrackerTreatment sampled_tracker_treatment(clock_, tag_,
                                                    set_anon_vma_name_);
  HugePageUnbackedTrackerTreatment<TrackerType> unbacked_tracker_treatment(
      clock_, pageflags, residency, collapse_, *this, enable_collapse,
      subrelease_unbacked_mode_, enable_unfiltered_collapse,
      release_stale_pages, preserve_donated_on_collapse, collapse_released,
      reobserve_hugepage_backed);

  // Collect up to kTotalTrackersToScan trackers from our lists.
  if (ABSL_PREDICT_FALSE(reobserve_hugepage_backed ==
                         ReobserveHugepageBacked::kEnabled)) {
    auto select_both =
        [&](TrackerType& pt)
            GOOGLE_MALLOC_SECTION ABSL_NO_THREAD_SAFETY_ANALYSIS {
              sampled_tracker_treatment.SelectEligibleTrackers(pt);
              unbacked_tracker_treatment.SelectEligibleTrackers(pt);
            };
    regular_alloc_partial_released_.sparse.Iter(select_both, /*start=*/0);
    regular_alloc_partial_released_.dense.Iter(select_both, /*start=*/0);
    donated_alloc_.Iter(select_both, /*start=*/0);
    regular_alloc_.dense.Iter(select_both, /*start=*/0);
    regular_alloc_.sparse.Iter(select_both, /*start=*/0);
    regular_alloc_released_.sparse.Iter(select_both, /*start=*/0);
    regular_alloc_released_.dense.Iter(select_both, /*start=*/0);
  } else if (size_ > NHugePages(0)) {
    constexpr int kMaxSampledToScan = 64;
#ifndef TCMALLOC_INTERNAL_LEGACY_LOCKING2
    constexpr size_t kCutoffK = 64;
    struct UnbackedCutoffFilter {
      uint64_t keys[kCutoffK];
      size_t n = 0;
      size_t min_idx = 0;
      uint64_t floor_key = 0;
      bool active = false;

      static ABSL_ATTRIBUTE_ALWAYS_INLINE uint64_t
      KeyOf(const TrackerType& pt) {
        return (static_cast<uint64_t>(pt.nobjects()) << 1) |
               static_cast<uint64_t>(pt.HasDenseSpans());
      }

      ABSL_ATTRIBUTE_NOINLINE void RecomputeMin() {
        size_t mi = 0;
        uint64_t mv = keys[0];
        for (size_t i = 1; i < kCutoffK; ++i) {
          if (keys[i] < mv) {
            mv = keys[i];
            mi = i;
          }
        }
        min_idx = mi;
        floor_key = mv;
        active = true;
      }

      ABSL_ATTRIBUTE_ALWAYS_INLINE void RecordInitialAccepted(uint64_t key) {
        keys[n++] = key;
        if (ABSL_PREDICT_FALSE(n == kCutoffK)) {
          RecomputeMin();
        }
      }

      ABSL_ATTRIBUTE_ALWAYS_INLINE void RecordGuaranteedReplacement(
          uint64_t key) {
        keys[min_idx] = key;
        RecomputeMin();
      }
    } filter;
#endif

    using IterT = decltype(regular_alloc_.sparse[0].begin());
    struct TreatScanCtx {
      IterT c[8];
      decltype(&sampled_tracker_treatment) sampled_treat;
      decltype(&unbacked_tracker_treatment) unbacked_treat;
      double clock_now;
      double record_interval_cycles;
      double min_sampled_rt;
#ifndef TCMALLOC_INTERNAL_LEGACY_LOCKING2
      UnbackedCutoffFilter* filter;
      size_t fk_nobj;
#endif
      bool sampled_not_full;
      bool has_any_sampled;

      static
#ifdef __clang__
          __attribute__((preserve_most))
#endif
          ABSL_ATTRIBUTE_NOINLINE GOOGLE_MALLOC_SECTION void HandleSampled(
              TreatScanCtx* st, TrackerType* p) ABSL_NO_THREAD_SAFETY_ANALYSIS {
        st->has_any_sampled = true;
        const double rt_before = p->GetTagState().record_time;
        if (std::max<double>(st->clock_now - rt_before, 0.0) >
            st->record_interval_cycles) {
          st->sampled_treat->SelectEligibleTrackers(*p);
          st->sampled_not_full =
              st->sampled_treat->num_valid_trackers() < kMaxSampledToScan;
          const double rt_after = p->GetTagState().record_time;
          if (rt_after < st->min_sampled_rt) st->min_sampled_rt = rt_after;
        } else {
          if (rt_before < st->min_sampled_rt) st->min_sampled_rt = rt_before;
        }
      }

      static
#ifdef __clang__
          __attribute__((preserve_most))
#endif
          ABSL_ATTRIBUTE_NOINLINE GOOGLE_MALLOC_SECTION void SlowUnbackedPre(
              TreatScanCtx* st, TrackerType* p) ABSL_NO_THREAD_SAFETY_ANALYSIS {
#ifndef TCMALLOC_INTERNAL_LEGACY_LOCKING2
        const uint64_t key = UnbackedCutoffFilter::KeyOf(*p);
        if (st->filter->active &&
            ABSL_PREDICT_TRUE(key <= st->filter->floor_key)) {
          return;
        }
        const auto& res = p->GetHugePageResidencyState();
        if (!res.maybe_hugepage_backed) {
          if (!st->filter->active) {
            const int prev_n = st->unbacked_treat->num_valid_trackers();
            st->unbacked_treat->SelectEligibleTrackers(*p);
            if (st->unbacked_treat->num_valid_trackers() != prev_n) {
              st->filter->RecordInitialAccepted(key);
            }
          } else {
            const int prev_n = st->unbacked_treat->num_valid_trackers();
            st->unbacked_treat->SelectEligibleTrackers(*p);
            if (st->unbacked_treat->num_valid_trackers() != prev_n) {
              st->filter->RecordGuaranteedReplacement(key);
            }
          }
        }
#else
        st->unbacked_treat->SelectEligibleTrackers(*p);
#endif
      }

#ifndef TCMALLOC_INTERNAL_LEGACY_LOCKING2
      static
#ifdef __clang__
          __attribute__((preserve_most))
#endif
          ABSL_ATTRIBUTE_NOINLINE GOOGLE_MALLOC_SECTION size_t SlowUnbackedPost(
              TreatScanCtx* st, TrackerType* p) ABSL_NO_THREAD_SAFETY_ANALYSIS {
        const auto& res = p->GetHugePageResidencyState();
        if (!res.maybe_hugepage_backed) {
          const uint64_t key = static_cast<uint64_t>(p->nobjects()) << 1;
          const int prev_n = st->unbacked_treat->num_valid_trackers();
          st->unbacked_treat->SelectEligibleTrackers(*p);
          if (st->unbacked_treat->num_valid_trackers() != prev_n) {
            st->filter->RecordGuaranteedReplacement(key);
            st->fk_nobj = static_cast<size_t>(st->filter->floor_key >> 1);
          }
        }
        return st->fk_nobj;
      }

      static ABSL_ATTRIBUTE_ALWAYS_INLINE void PrefillOne(
          TreatScanCtx* st, TrackerType* p) ABSL_NO_THREAD_SAFETY_ANALYSIS {
        if (st->sampled_not_full &&
            ABSL_PREDICT_FALSE(p->GetTagState().sampled_for_tagging)) {
          HandleSampled(st, p);
        }
        if (ABSL_PREDICT_TRUE(!st->filter->active)) {
          if (!p->GetHugePageResidencyState().maybe_hugepage_backed) {
            const int prev_n = st->unbacked_treat->num_valid_trackers();
            st->unbacked_treat->SelectEligibleTrackers(*p);
            if (st->unbacked_treat->num_valid_trackers() != prev_n) {
              st->filter->RecordInitialAccepted(
                  static_cast<uint64_t>(p->nobjects()) << 1);
            }
          }
        } else if (ABSL_PREDICT_FALSE((p->nobjects() << 1) >
                                      st->filter->floor_key)) {
          SlowUnbackedPost(st, p);
        }
      }
#endif

      static ABSL_ATTRIBUTE_ALWAYS_INLINE void StepPreSampledB(
          TreatScanCtx* st, IterT& it,
          bool& stop) ABSL_NO_THREAD_SAFETY_ANALYSIS {
        TC_ASSERT(!(*it)->HasDenseSpans());
        if (ABSL_PREDICT_FALSE((*it)->GetTagState().sampled_for_tagging)) {
          HandleSampled(st, *it);
          if (ABSL_PREDICT_FALSE(!st->sampled_not_full)) stop = true;
        }
#ifndef TCMALLOC_INTERNAL_LEGACY_LOCKING2
        if (ABSL_PREDICT_FALSE(
                !(*it)->GetHugePageResidencyState().maybe_hugepage_backed)) {
          SlowUnbackedPre(st, *it);
          if (st->filter->active) stop = true;
        }
#else
        SlowUnbackedPre(st, *it);
#endif
        --it;
      }

      static ABSL_ATTRIBUTE_ALWAYS_INLINE void StepPreNoSampledB(
          TreatScanCtx* st, IterT& it,
          bool& stop) ABSL_NO_THREAD_SAFETY_ANALYSIS {
        TC_ASSERT(!(*it)->HasDenseSpans());
#ifndef TCMALLOC_INTERNAL_LEGACY_LOCKING2
        if (ABSL_PREDICT_FALSE(
                !(*it)->GetHugePageResidencyState().maybe_hugepage_backed)) {
          SlowUnbackedPre(st, *it);
          if (st->filter->active) stop = true;
        }
#else
        (void)stop;
        SlowUnbackedPre(st, *it);
#endif
        --it;
      }

      static ABSL_ATTRIBUTE_NOINLINE GOOGLE_MALLOC_SECTION size_t
      ScanPreSampled8(TreatScanCtx* st,
                      size_t steps) ABSL_NO_THREAD_SAFETY_ANALYSIS {
        IterT q0 = st->c[0], q1 = st->c[1], q2 = st->c[2], q3 = st->c[3],
              q4 = st->c[4], q5 = st->c[5], q6 = st->c[6], q7 = st->c[7];
        size_t rem = steps;
        while (rem > 0) {
          --rem;
          bool stop = false;
          StepPreSampledB(st, q0, stop);
          StepPreSampledB(st, q1, stop);
          StepPreSampledB(st, q2, stop);
          StepPreSampledB(st, q3, stop);
          StepPreSampledB(st, q4, stop);
          StepPreSampledB(st, q5, stop);
          StepPreSampledB(st, q6, stop);
          StepPreSampledB(st, q7, stop);
          if (ABSL_PREDICT_FALSE(stop)) break;
        }
        st->c[0] = q0;
        st->c[1] = q1;
        st->c[2] = q2;
        st->c[3] = q3;
        st->c[4] = q4;
        st->c[5] = q5;
        st->c[6] = q6;
        st->c[7] = q7;
        return steps - rem;
      }

      static ABSL_ATTRIBUTE_NOINLINE GOOGLE_MALLOC_SECTION size_t
      ScanPreNoSampled8(TreatScanCtx* st,
                        size_t steps) ABSL_NO_THREAD_SAFETY_ANALYSIS {
        IterT q0 = st->c[0], q1 = st->c[1], q2 = st->c[2], q3 = st->c[3],
              q4 = st->c[4], q5 = st->c[5], q6 = st->c[6], q7 = st->c[7];
        size_t rem = steps;
        while (rem > 0) {
          --rem;
          bool stop = false;
          StepPreNoSampledB(st, q0, stop);
          StepPreNoSampledB(st, q1, stop);
          StepPreNoSampledB(st, q2, stop);
          StepPreNoSampledB(st, q3, stop);
          StepPreNoSampledB(st, q4, stop);
          StepPreNoSampledB(st, q5, stop);
          StepPreNoSampledB(st, q6, stop);
          StepPreNoSampledB(st, q7, stop);
          if (ABSL_PREDICT_FALSE(stop)) break;
        }
        st->c[0] = q0;
        st->c[1] = q1;
        st->c[2] = q2;
        st->c[3] = q3;
        st->c[4] = q4;
        st->c[5] = q5;
        st->c[6] = q6;
        st->c[7] = q7;
        return steps - rem;
      }

#ifndef TCMALLOC_INTERNAL_LEGACY_LOCKING2
      static ABSL_ATTRIBUTE_NOINLINE GOOGLE_MALLOC_SECTION size_t
      ScanPostSampled8(TreatScanCtx* st,
                       size_t steps) ABSL_NO_THREAD_SAFETY_ANALYSIS {
        IterT q0 = st->c[0], q1 = st->c[1], q2 = st->c[2], q3 = st->c[3],
              q4 = st->c[4], q5 = st->c[5], q6 = st->c[6], q7 = st->c[7];
        size_t fk = st->fk_nobj;
        size_t rem = steps;
        auto sb = [&](IterT& it) ABSL_ATTRIBUTE_ALWAYS_INLINE {
          TC_ASSERT(!(*it)->HasDenseSpans());
          if (ABSL_PREDICT_FALSE((*it)->nobjects() > fk)) {
            fk = SlowUnbackedPost(st, *it);
          }
          if (ABSL_PREDICT_FALSE((*it)->GetTagState().sampled_for_tagging)) {
            HandleSampled(st, *it);
          }
          --it;
        };
        while (rem > 0) {
          --rem;
          sb(q0);
          sb(q1);
          sb(q2);
          sb(q3);
          sb(q4);
          sb(q5);
          sb(q6);
          sb(q7);
          if (ABSL_PREDICT_FALSE(!st->sampled_not_full)) break;
        }
        st->c[0] = q0;
        st->c[1] = q1;
        st->c[2] = q2;
        st->c[3] = q3;
        st->c[4] = q4;
        st->c[5] = q5;
        st->c[6] = q6;
        st->c[7] = q7;
        st->fk_nobj = fk;
        return steps - rem;
      }

      static ABSL_ATTRIBUTE_NOINLINE GOOGLE_MALLOC_SECTION size_t
      ScanPostSampledBounded8(TreatScanCtx* st,
                              size_t steps) ABSL_NO_THREAD_SAFETY_ANALYSIS {
        IterT q0 = st->c[0], q1 = st->c[1], q2 = st->c[2], q3 = st->c[3],
              q4 = st->c[4], q5 = st->c[5], q6 = st->c[6], q7 = st->c[7];
        size_t rem = steps;
        while (rem > 0) {
          --rem;
          bool stop = false;
          auto sbb = [&](IterT& it) ABSL_ATTRIBUTE_ALWAYS_INLINE {
            TC_ASSERT(!(*it)->HasDenseSpans());
            TC_ASSERT((*it)->nobjects() <= st->fk_nobj);
            if (ABSL_PREDICT_FALSE((*it)->GetTagState().sampled_for_tagging)) {
              HandleSampled(st, *it);
              if (ABSL_PREDICT_FALSE(!st->sampled_not_full)) stop = true;
            }
            --it;
          };
          sbb(q0);
          sbb(q1);
          sbb(q2);
          sbb(q3);
          sbb(q4);
          sbb(q5);
          sbb(q6);
          sbb(q7);
          if (ABSL_PREDICT_FALSE(stop)) break;
        }
        st->c[0] = q0;
        st->c[1] = q1;
        st->c[2] = q2;
        st->c[3] = q3;
        st->c[4] = q4;
        st->c[5] = q5;
        st->c[6] = q6;
        st->c[7] = q7;
        return steps - rem;
      }

      static ABSL_ATTRIBUTE_NOINLINE GOOGLE_MALLOC_SECTION void
      ScanPostNoSampled8(TreatScanCtx* st,
                         size_t steps) ABSL_NO_THREAD_SAFETY_ANALYSIS {
        IterT q0 = st->c[0], q1 = st->c[1], q2 = st->c[2], q3 = st->c[3],
              q4 = st->c[4], q5 = st->c[5], q6 = st->c[6], q7 = st->c[7];
        size_t fk = st->fk_nobj;
        auto nb = [&](IterT& it) ABSL_ATTRIBUTE_ALWAYS_INLINE {
          TC_ASSERT(!(*it)->HasDenseSpans());
          if (ABSL_PREDICT_FALSE((*it)->nobjects() > fk)) {
            fk = SlowUnbackedPost(st, *it);
          }
          --it;
        };
        while (steps > 0) {
          --steps;
          nb(q0);
          nb(q1);
          nb(q2);
          nb(q3);
          nb(q4);
          nb(q5);
          nb(q6);
          nb(q7);
        }
        st->c[0] = q0;
        st->c[1] = q1;
        st->c[2] = q2;
        st->c[3] = q3;
        st->c[4] = q4;
        st->c[5] = q5;
        st->c[6] = q6;
        st->c[7] = q7;
        st->fk_nobj = fk;
      }
#endif
    };

    const auto end_sentinel = regular_alloc_.sparse[0].end();
    const double treat_clock_now = static_cast<double>(clock_.now());
    const double treat_interval_cycles =
        absl::ToDoubleSeconds(kRecordInterval) * clock_.freq();
    TreatScanCtx ctx{
        .c = {end_sentinel, end_sentinel, end_sentinel, end_sentinel,
              end_sentinel, end_sentinel, end_sentinel, end_sentinel},
        .sampled_treat = &sampled_tracker_treatment,
        .unbacked_treat = &unbacked_tracker_treatment,
        .clock_now = treat_clock_now,
        .record_interval_cycles = treat_interval_cycles,
        .min_sampled_rt = std::numeric_limits<double>::max(),
#ifndef TCMALLOC_INTERNAL_LEGACY_LOCKING2
        .filter = &filter,
        .fk_nobj = 0,
#endif
        .sampled_not_full = true,
        .has_any_sampled = false,
    };

    auto treat_unbacked =
        [&](TrackerType& pt) ABSL_ATTRIBUTE_ALWAYS_INLINE GOOGLE_MALLOC_SECTION
            ABSL_NO_THREAD_SAFETY_ANALYSIS {
#ifndef TCMALLOC_INTERNAL_LEGACY_LOCKING2
              if (filter.active &&
                  ABSL_PREDICT_TRUE(UnbackedCutoffFilter::KeyOf(pt) <=
                                    filter.floor_key)) {
                return;
              }
              if (ABSL_PREDICT_FALSE(
                      !pt.GetHugePageResidencyState().maybe_hugepage_backed)) {
                TreatScanCtx::SlowUnbackedPre(&ctx, &pt);
              }
#else
              TreatScanCtx::SlowUnbackedPre(&ctx, &pt);
#endif
            };

    auto treat_one =
        [&](TrackerType& pt) ABSL_ATTRIBUTE_ALWAYS_INLINE GOOGLE_MALLOC_SECTION
            ABSL_NO_THREAD_SAFETY_ANALYSIS {
              if (ctx.sampled_not_full &&
                  ABSL_PREDICT_FALSE(pt.GetTagState().sampled_for_tagging)) {
                TreatScanCtx::HandleSampled(&ctx, &pt);
              }
              treat_unbacked(pt);
            };

    if (regular_alloc_partial_released_.sparse.size() > NHugePages(0)) {
      regular_alloc_partial_released_.sparse.Iter(treat_one, /*start=*/0);
    }
    if (regular_alloc_partial_released_.dense.size() > NHugePages(0)) {
      regular_alloc_partial_released_.dense.Iter(treat_one, /*start=*/0);
    }
    if (donated_alloc_.size() > NHugePages(0)) {
      donated_alloc_.Iter(treat_one, /*start=*/0);
    }
    if (regular_alloc_.dense.size() > NHugePages(0)) {
      regular_alloc_.dense.Iter(treat_one, /*start=*/0);
    }
    const size_t sparse_total =
        regular_alloc_.sparse
            .HintedTrackerLists<TrackerType, kNumLists>::size();
    if (sparse_total > 0) {
      ctx.has_any_sampled = false;
      ctx.min_sampled_rt = std::numeric_limits<double>::max();
      auto first_peek = regular_alloc_.sparse.PeekLeast(0);
      if (first_peek.tracker != nullptr &&
          (first_peek.index + 1 >= kNumLists ||
           regular_alloc_.sparse.PeekLeast(first_peek.index + 1).tracker ==
               nullptr)) {
        const TList<TrackerType>& list =
            regular_alloc_.sparse[first_peek.index];
        const bool outer_sampled_not_full = ctx.sampled_not_full;
        if (sparse_total >= 32 &&
            regular_alloc_.HasWaypointsFor(first_peek.index, sparse_total)) {
          const bool skip_sparse_sampled =
              outer_sampled_not_full &&
              regular_alloc_.SampledGuaranteedFresh(ctx.clock_now,
                                                    ctx.record_interval_cycles);
          if (skip_sparse_sampled) {
            ctx.sampled_not_full = false;
          }
          for (size_t k = 0; k < 7; ++k) {
            ctx.c[k] = list.at(regular_alloc_.mid(k));
            --ctx.c[k];
          }
          ctx.c[7] = list.end();
          --ctx.c[7];
          size_t rem[8] = {
              sparse_total >> 3,       (sparse_total + 1) >> 3,
              (sparse_total + 2) >> 3, (sparse_total + 3) >> 3,
              (sparse_total + 4) >> 3, (sparse_total + 5) >> 3,
              (sparse_total + 6) >> 3, (sparse_total + 7) >> 3,
          };

#ifndef TCMALLOC_INTERNAL_LEGACY_LOCKING2
          if (!filter.active && rem[0] > 0 &&
              ABSL_PREDICT_FALSE(!(*ctx.c[7])
                                      ->GetHugePageResidencyState()
                                      .maybe_hugepage_backed)) {
            while (!filter.active && rem[0] > 0) {
              for (size_t k = 0; k < 8; ++k) {
                TrackerType* p = *ctx.c[k];
                --ctx.c[k];
                --rem[k];
                TreatScanCtx::PrefillOne(&ctx, p);
              }
            }
          }
          if (!filter.active)
#endif
          {
            if (ctx.sampled_not_full && rem[0] > 0) {
              const size_t done = TreatScanCtx::ScanPreSampled8(&ctx, rem[0]);
              for (size_t k = 0; k < 8; ++k) rem[k] -= done;
            }
#ifndef TCMALLOC_INTERNAL_LEGACY_LOCKING2
            if (!filter.active)
#endif
            {
              if (rem[0] > 0) {
                const size_t done =
                    TreatScanCtx::ScanPreNoSampled8(&ctx, rem[0]);
                for (size_t k = 0; k < 8; ++k) rem[k] -= done;
              }
            }
          }

#ifndef TCMALLOC_INTERNAL_LEGACY_LOCKING2
          if (filter.active) {
            ctx.fk_nobj = static_cast<size_t>(filter.floor_key >> 1);
            if (ctx.fk_nobj >= regular_alloc_.wp_max_nobj()) {
              if (ctx.sampled_not_full && rem[0] > 0) {
                const size_t done =
                    TreatScanCtx::ScanPostSampledBounded8(&ctx, rem[0]);
                for (size_t k = 0; k < 8; ++k) rem[k] -= done;
              }
              if (!ctx.sampled_not_full) {
                for (size_t k = 0; k < 8; ++k) rem[k] = 0;
              }
            } else {
              if (ctx.sampled_not_full && rem[0] > 0) {
                const size_t done =
                    TreatScanCtx::ScanPostSampled8(&ctx, rem[0]);
                for (size_t k = 0; k < 8; ++k) rem[k] -= done;
              }
              if (rem[0] > 0) {
                const size_t done = rem[0];
                TreatScanCtx::ScanPostNoSampled8(&ctx, done);
                for (size_t k = 0; k < 8; ++k) rem[k] -= done;
              }
            }
          }
#endif
          for (size_t k = 0; k < 8; ++k) {
            IterT& it = ctx.c[k];
            size_t rk = rem[k];
            while (rk > 0) {
              TrackerType* p = *it;
              --it;
              --rk;
              treat_one(*p);
            }
          }
          if (skip_sparse_sampled) {
            ctx.sampled_not_full = outer_sampled_not_full;
          } else if (outer_sampled_not_full && ctx.sampled_not_full) {
            regular_alloc_.RecordSampledScanComplete(ctx.has_any_sampled,
                                                     ctx.min_sampled_rt);
          }
        } else {
          auto f = list.begin();
          auto b = list.end();
          --b;
          size_t rem = sparse_total;
          const size_t o1 = sparse_total >> 3;
          const size_t o2 = o1 + ((sparse_total + 1) >> 3);
          const size_t o3 = o2 + ((sparse_total + 2) >> 3);
          const size_t o4 = o3 + ((sparse_total + 3) >> 3);
          const size_t o5 = o4 + ((sparse_total + 4) >> 3);
          const size_t o6 = o5 + ((sparse_total + 5) >> 3);
          const size_t o7 = o6 + ((sparse_total + 6) >> 3);
          const size_t bs4 = sparse_total >= 32 ? (sparse_total - 1 - o5) : 0;
          const size_t bs5 = sparse_total >= 32 ? (sparse_total - 1 - o6) : 0;
          const size_t bs6 = sparse_total >= 32 ? (sparse_total - 1 - o7) : 0;
          TrackerType* new_m[7] = {nullptr, nullptr, nullptr, nullptr,
                                   nullptr, nullptr, nullptr};
          size_t max_nobj = 0;
          size_t steps = 0;
          while (rem >= 2) {
            if (sparse_total >= 32) {
              if (ABSL_PREDICT_FALSE(steps == o1)) new_m[0] = *f;
              if (ABSL_PREDICT_FALSE(steps == o2)) new_m[1] = *f;
              if (ABSL_PREDICT_FALSE(steps == o3)) new_m[2] = *f;
              if (ABSL_PREDICT_FALSE(steps == o4)) new_m[3] = *f;
              if (ABSL_PREDICT_FALSE(steps == bs4)) new_m[4] = *b;
              if (ABSL_PREDICT_FALSE(steps == bs5)) new_m[5] = *b;
              if (ABSL_PREDICT_FALSE(steps == bs6)) new_m[6] = *b;
            }
            TrackerType* pf = *f;
            ++f;
            TrackerType* pb = *b;
            --b;
            rem -= 2;
            ++steps;
            max_nobj = std::max(max_nobj, pf->nobjects());
            max_nobj = std::max(max_nobj, pb->nobjects());
            treat_one(*pf);
            treat_one(*pb);
          }
          if (sparse_total >= 32 && steps == o4) {
            new_m[3] = *f;
          }
          if (rem == 1) {
            TrackerType* pf = *f;
            max_nobj = std::max(max_nobj, pf->nobjects());
            treat_one(*pf);
          }
          if (sparse_total >= 32) {
            regular_alloc_.SetWaypoints(first_peek.index, new_m, max_nobj);
            if (outer_sampled_not_full && ctx.sampled_not_full) {
              regular_alloc_.RecordSampledScanComplete(ctx.has_any_sampled,
                                                       ctx.min_sampled_rt);
            }
          }
        }
      } else {
        size_t pos = 0;
        while (pos < kNumLists) {
          auto peek = regular_alloc_.sparse.PeekLeast(pos);
          if (peek.tracker == nullptr) break;
          const TList<TrackerType>& list = regular_alloc_.sparse[peek.index];
          auto f = list.begin();
          auto b = list.end();
          --b;
          while (true) {
            TrackerType* pf = *f;
            TrackerType* pb = *b;
            if (ABSL_PREDICT_FALSE(pf == pb)) {
              treat_one(*pf);
              break;
            }
            ++f;
            const bool even_end = (f == b);
            if (ABSL_PREDICT_TRUE(!even_end)) {
              --b;
            }
            treat_one(*pf);
            treat_one(*pb);
            if (ABSL_PREDICT_FALSE(even_end)) {
              break;
            }
          }
          pos = peek.index + 1;
        }
      }
    }
    if (regular_alloc_released_.sparse.size() > NHugePages(0)) {
      regular_alloc_released_.sparse.Iter(treat_one, /*start=*/0);
    }
    if (regular_alloc_released_.dense.size() > NHugePages(0)) {
      regular_alloc_released_.dense.Iter(treat_one, /*start=*/0);
    }
  }

#ifndef TCMALLOC_INTERNAL_LEGACY_LOCKING2
  if (ABSL_PREDICT_TRUE(sampled_tracker_treatment.num_valid_trackers() == 0 &&
                        unbacked_tracker_treatment.num_valid_trackers() == 0)) {
    if (ABSL_PREDICT_FALSE(
            (treatment_stats_.treated_pages_subreleased.raw_num() |
             treatment_stats_.treated_pages_unbacked_subreleased.raw_num() |
             treatment_stats_.treated_pages_stale_subreleased.raw_num()) !=
            0)) {
      treatment_stats_.treated_pages_subreleased = Length(0);
      treatment_stats_.treated_pages_unbacked_subreleased = Length(0);
      treatment_stats_.treated_pages_stale_subreleased = Length(0);
    }
    return;
  }
#endif

#ifndef TCMALLOC_INTERNAL_LEGACY_LOCKING2
  const bool has_sampled = sampled_tracker_treatment.num_valid_trackers() > 0;
  const bool has_unbacked = unbacked_tracker_treatment.num_valid_trackers() > 0;
  if (has_sampled) sampled_tracker_treatment.FinishSelection();
  if (has_unbacked) unbacked_tracker_treatment.FinishSelection();

  pageheap_lock.unlock();
  if (has_sampled) sampled_tracker_treatment.Treat();
  if (has_unbacked) unbacked_tracker_treatment.Treat();

  HugePageTreatmentStats stats = unbacked_tracker_treatment.GetStats();

  // Lock the pageheap lock and update residency information in the tracker.
  pageheap_lock.lock();
  if (stats.collapse_attempted > NHugePages(0)) {
    absl::Duration max_collapse_latency = absl::Milliseconds(
        stats.collapse_time_max_cycles * 1000 / clock_.freq());
    UpdateMaxBackoffDelay(max_collapse_latency);
  }
  if (has_sampled) sampled_tracker_treatment.Restore();
  if (has_unbacked) unbacked_tracker_treatment.Restore();
#else
  sampled_tracker_treatment.FinishSelection();
  unbacked_tracker_treatment.FinishSelection();

  pageheap_lock.unlock();
  sampled_tracker_treatment.Treat();
  unbacked_tracker_treatment.Treat();

  HugePageTreatmentStats stats = unbacked_tracker_treatment.GetStats();

  pageheap_lock.lock();
  if (stats.collapse_attempted > NHugePages(0)) {
    absl::Duration max_collapse_latency = absl::Milliseconds(
        stats.collapse_time_max_cycles * 1000 / clock_.freq());
    UpdateMaxBackoffDelay(max_collapse_latency);
  }
  sampled_tracker_treatment.Restore();
  unbacked_tracker_treatment.Restore();
#endif

  unbacked_tracker_treatment.UpdateHugePageTreatmentStats(treatment_stats_);
}

template <class TrackerType>
inline Length HugePageFiller<TrackerType>::HandleReleaseFree(
    PageTracker* tracker) {
  // A release in flight on another thread has taken tracker off the filler
  // lists and is unbacking every page this call would (ReleaseFreeFromTracker
  // also requires !BeingReleased()).  Leave the tracker to it.
  if (tracker->BeingReleased() ||
      tracker->free_pages() <= tracker->released_pages()) {
    return Length(0);
  }
  // Drops pageheap_lock; tracker is pinned with kCollapse by the treatment.
  Length released_length = ReleaseFreeFromTracker(tracker);
  subrelease_stats_.total_pages_subreleased += released_length;
  unmapping_unaccounted_ += released_length;
  return released_length;
}

template <class TrackerType>
inline MemoryModifyStatus HugePageFiller<TrackerType>::Collapse(
    TrackerType* pt, PreserveDonatedOnCollapse preserve_donated_on_collapse,
    CollapseReleasedHugePages collapse_released) {
  {
    PageHeapSpinLockHolder l;
    if (pt->fully_freed() || pt->BeingReleased() ||
        (collapse_released == CollapseReleasedHugePages::kDisabled &&
         pt->released())) {
      return {.success = false, .error_number = 0};
    }
    TC_ASSERT(!pt->BeingCollapsed());
    pt->SetBeingCollapsed(/*value=*/true);
  }

  MemoryModifyStatus status =
      collapse_(Range(pt->location().first_page(), kPagesPerHugePage));

  {
    PageHeapSpinLockHolder l;
    if (collapse_released == CollapseReleasedHugePages::kDisabled) {
      TC_ASSERT(!pt->released());
    }
    if (status.success) {
      // MADV_COLLAPSE re-backs the whole hugepage, holes included, so update
      // tracker state and filler lists under pageheap_lock before dropping
      // BeingCollapsed:
      //   1. Any ReleasePages between selection and Collapse() was superseded
      //      by this collapse; clear its released pages and
      //      released_since_selected bit.
      //   2. Any ReleasePages after BeingCollapsed is cleared (before
      //      Restore()) sees released_by_page_ empty and unbacks all free pages
      //      rather than skipping re-backed pages, while setting
      //      released_since_selected anew so Restore() records
      //      maybe_hugepage_backed = false.
      //   3. If a concurrent Put emptied and parked pt during the syscall,
      //      clearing released_by_page_ and marking pt unbroken lets
      //      ReleaseHugepage see !pt->released() and pt->unbroken(), returning
      //      the re-backed hugepage to cache_.Release() as unbroken.
      pt->ClearReleasedSinceSelected();
      if (pt->fully_freed()) {
        if (collapse_released == CollapseReleasedHugePages::kEnabled) {
          (void)pt->ClearReleasedPages();
        }
        pt->set_unbroken(/*status=*/true);
      } else {
        TC_ASSERT(!pt->BeingReleased());
        OnCollapseSuccess(pt, preserve_donated_on_collapse, collapse_released);
      }
    } else if (pt->fully_freed() && pt->released()) {
      UnbackFullyFreedTracker(pt);
      UpdateFillerStatsTracker(clock_.now());
    }
    pt->SetBeingCollapsed(/*value=*/false);
  }

  return status;
}

template <class TrackerType>
inline void HugePageFiller<TrackerType>::OnCollapseSuccess(
    TrackerType* pt, PreserveDonatedOnCollapse preserve_donated_on_collapse,
    CollapseReleasedHugePages collapse_released) {
  TC_ASSERT(!pt->fully_freed());
  TC_ASSERT(!pt->BeingReleased());
  if (collapse_released == CollapseReleasedHugePages::kDisabled) {
    TC_ASSERT(!pt->released());
  }
  if (pt->unbroken()) {
    TC_ASSERT(!pt->released());
    return;
  }
  if (collapse_released == CollapseReleasedHugePages::kDisabled &&
      subrelease_unbacked_mode_ == SubreleaseUnbackedMode::kDisabled) {
    pt->set_unbroken(/*status=*/true);
    return;
  }
  const bool was_donated = pt->donated();
  if (was_donated) {
    ++treatment_stats_.collapse_donated_succeeded;
  }
  RemoveFromFillerList(pt);
  if (collapse_released == CollapseReleasedHugePages::kEnabled) {
    const Length previously_released = pt->ClearReleasedPages();
    TC_ASSERT_GE(unmapped_, previously_released);
    unmapped_ -= previously_released;
    ClearWasReleased(pt);
  }
  pt->set_unbroken(/*status=*/true);
  if (was_donated &&
      preserve_donated_on_collapse == PreserveDonatedOnCollapse::kEnabled) {
    DonateToFillerList(pt);
  } else {
    AddToFillerList(pt, FillerAppendOnFree::kDisabled);
  }
}

template <class TrackerType>
inline Length HugePageFiller<TrackerType>::HandleUnbackedHugePage(
    PageTracker* tracker, const PageBitmap& unbacked) {
  TC_ASSERT(!tracker->fully_freed());
  TC_ASSERT(!tracker->BeingReleased());
  RemoveFromFillerList(tracker);
  Length unmapped_length = tracker->MarkSubreleased(unbacked);
  subrelease_stats_.total_pages_subreleased += unmapped_length;
  unmapped_ += unmapped_length;
  unmapping_unaccounted_ += unmapped_length;
  if (tracker->released()) {
    ClearWasReleased(tracker);
  }
  AddToFillerList(tracker, FillerAppendOnFree::kDisabled);
  return unmapped_length;
}

template <class TrackerType>
inline void HugePageFiller<TrackerType>::Print(Printer& out, bool everything,
                                               PageFlagsBase& pageflags) const {
  out.printf("HugePageFiller: densely pack small requests into hugepages\n");
  const HugePageFillerStats stats = GetStats();

  // A donated alloc full list is impossible because it would have never been
  // donated in the first place. (It's an even hugepage.)
  TC_ASSERT(donated_alloc_[0].empty());
  // Evaluate a/b, avoiding division by zero
  const auto safe_div = [](Length a, Length b) {
    return b == Length(0) ? 0.
                          : static_cast<double>(a.raw_num()) /
                                static_cast<double>(b.raw_num());
  };
  out.printf(
      "HugePageFiller: Overall, %v total, %v full, %v partial, %v released "
      "(%v partially), 0 quarantined\n",
      size(), stats.n_full[AccessDensityPrediction::kPredictionCounts],
      stats.n_partial[AccessDensityPrediction::kPredictionCounts],
      stats.n_released[AccessDensityPrediction::kPredictionCounts],
      stats.n_partial_released[AccessDensityPrediction::kPredictionCounts]);

  out.printf(
      "HugePageFiller: those with sparsely-accessed spans, %v total, "
      "%v full, %v partial, %v released (%v partially), 0 quarantined\n",
      stats.n_total[AccessDensityPrediction::kSparse],
      stats.n_full[AccessDensityPrediction::kSparse],
      stats.n_partial[AccessDensityPrediction::kSparse],
      stats.n_released[AccessDensityPrediction::kSparse],
      stats.n_partial_released[AccessDensityPrediction::kSparse]);

  out.printf(
      "HugePageFiller: those with densely-accessed spans, %v total, "
      "%v full, %v partial, %v released (%v partially), 0 quarantined\n",
      stats.n_total[AccessDensityPrediction::kDense],
      stats.n_full[AccessDensityPrediction::kDense],
      stats.n_partial[AccessDensityPrediction::kDense],
      stats.n_released[AccessDensityPrediction::kDense],
      stats.n_partial_released[AccessDensityPrediction::kDense]);

  out.printf("HugePageFiller: %v pages free in %v hugepages, %.4f free\n",
             free_pages(), size(), safe_div(free_pages(), size().in_pages()));

  const HugeLength n_nonfull =
      stats.n_partial[AccessDensityPrediction::kPredictionCounts] +
      stats.n_partial_released[AccessDensityPrediction::kPredictionCounts];
  TC_ASSERT_LE(free_pages(), n_nonfull.in_pages());
  out.printf("HugePageFiller: among non-fulls, %.4f free\n",
             safe_div(free_pages(), n_nonfull.in_pages()));

  out.printf(
      "HugePageFiller: %v used pages in subreleased hugepages (%v of them in "
      "partially released)\n",
      used_pages_in_any_subreleased(), used_pages_in_partial_released());

  out.printf(
      "HugePageFiller: %v hugepages partially released, %.4f released\n",
      stats.n_released[AccessDensityPrediction::kPredictionCounts],
      safe_div(unmapped_pages(),
               stats.n_released[AccessDensityPrediction::kPredictionCounts]
                   .in_pages()));
  out.printf("HugePageFiller: %.4f of used pages hugepageable\n",
             hugepage_frac());

  // Subrelease
  out.printf(
      "HugePageFiller: Since startup, %v pages subreleased, %v hugepages "
      "broken, (%v pages, %v hugepages due to reaching tcmalloc limit)\n",
      subrelease_stats_.total_pages_subreleased,
      subrelease_stats_.total_hugepages_broken,
      subrelease_stats_.total_pages_subreleased_due_to_limit,
      subrelease_stats_.total_hugepages_broken_due_to_limit);

  if (!everything) return;

  out.printf(
      "HugePageFiller: Out of %v eligible hugepages, %v were "
      "attempted, and %v were collapsed (%v donated).\n",
      treatment_stats_.collapse_eligible, treatment_stats_.collapse_attempted,
      treatment_stats_.collapse_succeeded,
      treatment_stats_.collapse_donated_succeeded);

  out.printf(
      "HugePageFiller: Of the failed collapse operations, number of operations "
      "that failed per error type");
  for (int i = 0; i < treatment_stats_.collapse_errors.size(); ++i) {
    out.printf(", %s: %zu",
               HugePageTreatmentStats::ErrorTypeToString(
                   static_cast<CollapseErrorType>(i)),
               treatment_stats_.collapse_errors[i]);
  }
  out.printf("\n");

  out.printf(
      "HugePageFiller: Latency of collapse operations: "
      "%f ms (total), %f us (maximum)\n",
      treatment_stats_.collapse_time_total_cycles * 1000 / clock_.freq(),
      treatment_stats_.collapse_time_max_cycles * 1000 * 1000 / clock_.freq());

  out.printf(
      "HugePageFiller: Backoff delay for collapse currently is %d interval(s), "
      "number of intervals skipped due to backoff is %d\n",
      max_backoff_delay_, treatment_stats_.collapse_intervals_skipped);

  out.printf(
      "HugePageFiller: In the previous treatment interval, "
      "subreleased %v pages.\n",
      treatment_stats_.treated_pages_subreleased);
  out.printf(
      "HugePageFiller: In the previous treatment interval, "
      "subreleased %v stale pages.\n",
      treatment_stats_.treated_pages_stale_subreleased);

  out.printf(
      "HugePageFiller: In the previous treatment interval, "
      "marked %v unbacked pages as subreleased. Since startup, %v.\n",
      treatment_stats_.treated_pages_unbacked_subreleased,
      treatment_stats_.total_treated_pages_unbacked_subreleased);

  out.printf("\n");
  out.printf("HugePageFiller: fullness histograms\n");

  // Compute some histograms of fullness.
  using huge_page_filler_internal::UsageInfo;
  UsageInfo usage;
  const double now = clock_.now();
  const double frequency = clock_.freq();
  {
    size_t num_selected = 0;
    UsageInfo::UsageInfoRecords records;
    regular_alloc_.sparse.Iter(
        [&](const TrackerType& pt) ABSL_NO_THREAD_SAFETY_ANALYSIS {
          usage.Record(pt, pageflags, now, frequency, records, num_selected);
        },
        0);
    usage.Print(records, UsageInfo::kSparseRegular, out);
    num_selected = 0;
  }

  {
    size_t num_selected = 0;
    UsageInfo::UsageInfoRecords records;
    regular_alloc_.dense.Iter(
        [&](const TrackerType& pt) ABSL_NO_THREAD_SAFETY_ANALYSIS {
          usage.Record(pt, pageflags, now, frequency, records, num_selected);
        },
        0);
    usage.Print(records, UsageInfo::kDenseRegular, out);
  }

  {
    size_t num_selected = 0;
    UsageInfo::UsageInfoRecords records;
    donated_alloc_.Iter(
        [&](const TrackerType& pt) ABSL_NO_THREAD_SAFETY_ANALYSIS {
          usage.Record(pt, pageflags, now, frequency, records, num_selected);
        },
        0);
    usage.Print(records, UsageInfo::kDonated, out);
  }

  {
    size_t num_selected = 0;
    UsageInfo::UsageInfoRecords records;
    regular_alloc_partial_released_.sparse.Iter(
        [&](const TrackerType& pt) ABSL_NO_THREAD_SAFETY_ANALYSIS {
          usage.Record(pt, pageflags, now, frequency, records, num_selected);
        },
        0);
    usage.Print(records, UsageInfo::kSparsePartialReleased, out);
  }

  {
    size_t num_selected = 0;
    UsageInfo::UsageInfoRecords records;
    regular_alloc_partial_released_.dense.Iter(
        [&](const TrackerType& pt) ABSL_NO_THREAD_SAFETY_ANALYSIS {
          usage.Record(pt, pageflags, now, frequency, records, num_selected);
        },
        0);
    usage.Print(records, UsageInfo::kDensePartialReleased, out);
  }

  {
    size_t num_selected = 0;
    UsageInfo::UsageInfoRecords records;
    regular_alloc_released_.sparse.Iter(
        [&](const TrackerType& pt) ABSL_NO_THREAD_SAFETY_ANALYSIS {
          usage.Record(pt, pageflags, now, frequency, records, num_selected);
        },
        0);
    usage.Print(records, UsageInfo::kSparseReleased, out);
  }

  {
    size_t num_selected = 0;
    UsageInfo::UsageInfoRecords records;
    regular_alloc_released_.dense.Iter(
        [&](const TrackerType& pt) ABSL_NO_THREAD_SAFETY_ANALYSIS {
          usage.Record(pt, pageflags, now, frequency, records, num_selected);
        },
        0);
    usage.Print(records, UsageInfo::kDenseReleased, out);
  }

  out.printf(
      "\nHugePageFiller: %v hugepages became full after being previously "
      "released, "
      "out of which %v pages are hugepage backed.\n",
      previously_released_huge_pages(),
      usage.HugepageBackedPreviouslyReleased());

  lifetime_histo_[AccessDensityPrediction::kDense].Print(
      out, "densely-accessed", "hps with completed lifetime a <= # hps < b");
  lifetime_histo_[AccessDensityPrediction::kSparse].Print(
      out, "sparsely-accessed", "hps with completed lifetime a <= # hps < b");
  broken_hugepage_freed_pages_histo_.Print(
      out, "broken hps with a <= # of freed pages < b");
  out.printf("\n");
  fillerstats_tracker_.Print(out, "HugePageFiller");
}

template <class TrackerType>
inline void HugePageFiller<TrackerType>::PrintAllocStatsInPbtxt(
    absl::string_view field, PbtxtRegion& hpaa,
    const HugePageFillerStats& stats, AccessDensityPrediction count) const {
  TC_ASSERT_LT(count, AccessDensityPrediction::kPredictionCounts);
  PbtxtRegion alloc_region = hpaa.CreateSubRegion(field);
  alloc_region.PrintI64("full_huge_pages", stats.n_full[count].raw_num());
  alloc_region.PrintI64("partial_huge_pages", stats.n_partial[count].raw_num());
  alloc_region.PrintI64("released_huge_pages",
                        stats.n_released[count].raw_num());
  alloc_region.PrintI64("partially_released_huge_pages",
                        stats.n_partial_released[count].raw_num());
}

template <class TrackerType>
inline void HugePageFiller<TrackerType>::PrintInPbtxt(
    PbtxtRegion& hpaa, PageFlagsBase& pageflags) const {
  const HugePageFillerStats stats = GetStats();

  // A donated alloc full list is impossible because it would have never been
  // donated in the first place. (It's an even hugepage.)
  TC_ASSERT(donated_alloc_[0].empty());
  hpaa.PrintI64(
      "filler_full_huge_pages",
      stats.n_full[AccessDensityPrediction::kPredictionCounts].raw_num());
  hpaa.PrintI64(
      "filler_partial_huge_pages",
      stats.n_partial[AccessDensityPrediction::kPredictionCounts].raw_num());
  hpaa.PrintI64(
      "filler_released_huge_pages",
      stats.n_released[AccessDensityPrediction::kPredictionCounts].raw_num());
  hpaa.PrintI64(
      "filler_partially_released_huge_pages",
      stats.n_partial_released[AccessDensityPrediction::kPredictionCounts]
          .raw_num());

  PrintAllocStatsInPbtxt("filler_sparsely_accessed_alloc_stats", hpaa, stats,
                         AccessDensityPrediction::kSparse);
  PrintAllocStatsInPbtxt("filler_densely_accessed_alloc_stats", hpaa, stats,
                         AccessDensityPrediction::kDense);

  hpaa.PrintI64("filler_free_pages", free_pages().raw_num());
  hpaa.PrintI64("filler_used_pages_in_subreleased",
                used_pages_in_any_subreleased().raw_num());
  hpaa.PrintI64("filler_used_pages_in_partial_released",
                used_pages_in_partial_released().raw_num());
  hpaa.PrintI64("filler_unmapped_bytes", unmapped_pages().in_bytes());
  hpaa.PrintI64(
      "filler_hugepageable_used_bytes",
      static_cast<uint64_t>(
          hugepage_frac() *
          static_cast<double>(
              pages_allocated_[AccessDensityPrediction::kSparse].in_bytes() +
              pages_allocated_[AccessDensityPrediction::kDense].in_bytes())));
  hpaa.PrintI64("filler_previously_released_huge_pages",
                previously_released_huge_pages().raw_num());
  hpaa.PrintI64("filler_num_pages_subreleased",
                subrelease_stats_.total_pages_subreleased.raw_num());
  hpaa.PrintI64("filler_num_hugepages_broken",
                subrelease_stats_.total_hugepages_broken.raw_num());
  hpaa.PrintI64(
      "filler_num_pages_subreleased_due_to_limit",
      subrelease_stats_.total_pages_subreleased_due_to_limit.raw_num());
  hpaa.PrintI64(
      "filler_num_hugepages_broken_due_to_limit",
      subrelease_stats_.total_hugepages_broken_due_to_limit.raw_num());
  // Compute some histograms of fullness.
  using huge_page_filler_internal::UsageInfo;
  UsageInfo usage;
  const double now = clock_.now();
  const double frequency = clock_.freq();
  {
    UsageInfo::UsageInfoRecords records;
    size_t num_selected = 0;
    regular_alloc_.sparse.Iter(
        [&](const TrackerType& pt) ABSL_NO_THREAD_SAFETY_ANALYSIS {
          usage.Record(pt, pageflags, now, frequency, records, num_selected);
        },
        0);
    usage.Print(records, UsageInfo::kSparseRegular, hpaa);
  }

  {
    UsageInfo::UsageInfoRecords records;
    size_t num_selected = 0;
    regular_alloc_.dense.Iter(
        [&](const TrackerType& pt) ABSL_NO_THREAD_SAFETY_ANALYSIS {
          usage.Record(pt, pageflags, now, frequency, records, num_selected);
        },
        0);
    usage.Print(records, UsageInfo::kDenseRegular, hpaa);
  }

  {
    UsageInfo::UsageInfoRecords records;
    size_t num_selected = 0;
    donated_alloc_.Iter(
        [&](const TrackerType& pt) ABSL_NO_THREAD_SAFETY_ANALYSIS {
          usage.Record(pt, pageflags, now, frequency, records, num_selected);
        },
        0);
    usage.Print(records, UsageInfo::kDonated, hpaa);
  }

  {
    UsageInfo::UsageInfoRecords records;
    size_t num_selected = 0;
    regular_alloc_partial_released_.sparse.Iter(
        [&](const TrackerType& pt) ABSL_NO_THREAD_SAFETY_ANALYSIS {
          usage.Record(pt, pageflags, now, frequency, records, num_selected);
        },
        0);
    usage.Print(records, UsageInfo::kSparsePartialReleased, hpaa);
  }

  {
    UsageInfo::UsageInfoRecords records;
    size_t num_selected = 0;
    regular_alloc_partial_released_.dense.Iter(
        [&](const TrackerType& pt) ABSL_NO_THREAD_SAFETY_ANALYSIS {
          usage.Record(pt, pageflags, now, frequency, records, num_selected);
        },
        0);
    usage.Print(records, UsageInfo::kDensePartialReleased, hpaa);
  }

  {
    UsageInfo::UsageInfoRecords records;
    size_t num_selected = 0;
    regular_alloc_released_.sparse.Iter(
        [&](const TrackerType& pt) ABSL_NO_THREAD_SAFETY_ANALYSIS {
          usage.Record(pt, pageflags, now, frequency, records, num_selected);
        },
        0);
    usage.Print(records, UsageInfo::kSparseReleased, hpaa);
  }

  {
    UsageInfo::UsageInfoRecords records;
    size_t num_selected = 0;
    regular_alloc_released_.dense.Iter(
        [&](const TrackerType& pt) ABSL_NO_THREAD_SAFETY_ANALYSIS {
          usage.Record(pt, pageflags, now, frequency, records, num_selected);
        },
        0);
    usage.Print(records, UsageInfo::kDenseReleased, hpaa);
  }

  hpaa.PrintI64("filler_previously_released_backed_huge_pages",
                usage.HugepageBackedPreviouslyReleased().raw_num());
  {
    PbtxtRegion huge_page_treatment_region =
        hpaa.CreateSubRegion("filler_huge_page_treatment_stats");
    huge_page_treatment_region.PrintI64(
        "collapse_eligible", treatment_stats_.collapse_eligible.raw_num());
    huge_page_treatment_region.PrintI64(
        "collapse_attempted", treatment_stats_.collapse_attempted.raw_num());
    huge_page_treatment_region.PrintI64(
        "collapse_succeeded", treatment_stats_.collapse_succeeded.raw_num());
    huge_page_treatment_region.PrintI64(
        "collapse_donated_succeeded",
        treatment_stats_.collapse_donated_succeeded.raw_num());
    for (int i = 0; i < treatment_stats_.collapse_errors.size(); ++i) {
      PbtxtRegion collapse_errors_region =
          huge_page_treatment_region.CreateSubRegion("collapse_errors");
      collapse_errors_region.PrintRaw("type",
                                      HugePageTreatmentStats::ErrorTypeToString(
                                          static_cast<CollapseErrorType>(i)));
      collapse_errors_region.PrintI64("count",
                                      treatment_stats_.collapse_errors[i]);
    }
    huge_page_treatment_region.PrintI64(
        "collapse_total_time_ms",
        treatment_stats_.collapse_time_total_cycles * 1000 / clock_.freq());
    huge_page_treatment_region.PrintI64(
        "collapse_max_time_us", treatment_stats_.collapse_time_max_cycles *
                                    1000 * 1000 / clock_.freq());
    huge_page_treatment_region.PrintI64("collapse_backoff_delay",
                                        max_backoff_delay_);
    huge_page_treatment_region.PrintI64(
        "collapse_intervals_skipped",
        treatment_stats_.collapse_intervals_skipped);

    huge_page_treatment_region.PrintI64(
        "treated_pages_subreleased",
        treatment_stats_.treated_pages_subreleased.raw_num());
    huge_page_treatment_region.PrintI64(
        "treated_pages_unbacked_subreleased",
        treatment_stats_.treated_pages_unbacked_subreleased.raw_num());
    huge_page_treatment_region.PrintI64(
        "total_treated_pages_unbacked_subreleased",
        treatment_stats_.total_treated_pages_unbacked_subreleased.raw_num());
    huge_page_treatment_region.PrintI64(
        "treated_pages_stale_subreleased",
        treatment_stats_.treated_pages_stale_subreleased.raw_num());
  }
  lifetime_histo_[AccessDensityPrediction::kDense].PrintInPbtxt(
      hpaa, "densely_accessed_completed_lifetime_histogram");
  lifetime_histo_[AccessDensityPrediction::kSparse].PrintInPbtxt(
      hpaa, "sparsely_accessed_completed_lifetime_histogram");
  broken_hugepage_freed_pages_histo_.PrintInPbtxt(
      hpaa, "broken_hugepage_freed_pages_histogram");
  fillerstats_tracker_.PrintSubreleaseStatsInPbtxt(hpaa,
                                                   "filler_skipped_subrelease");
  fillerstats_tracker_.PrintTimeseriesStatsInPbtxt(hpaa,
                                                   "filler_stats_timeseries");
}

template <class TrackerType>
ABSL_ATTRIBUTE_ALWAYS_INLINE inline void
HugePageFiller<TrackerType>::UpdateFillerStatsTracker(int64_t now) {
  StatsTrackerType::SubreleaseStats stats;
  stats.num_pages = pages_allocated();
  stats.free_pages = free_pages();
  stats.unmapped_pages = unmapped_pages();
  stats.num_pages_subreleased = subrelease_stats_.num_pages_subreleased;
  fillerstats_tracker_.Report(stats, now);
  if (ABSL_PREDICT_FALSE((stats.num_pages_subreleased.raw_num() |
                          subrelease_stats_.num_hugepages_broken.raw_num()) !=
                         0)) {
    subrelease_stats_.reset();
  }
}

template <class TrackerType>
inline size_t HugePageFiller<TrackerType>::SparseIndexFor(
    const TrackerType& pt, Length longest) const {
  TC_ASSERT(!pt.empty());
  TC_ASSERT(!pt.HasDenseSpans());
  const size_t na = pt.nallocs();
  TC_ASSERT_GE(na, 1);
  const size_t neg_ceil_log = __builtin_clzl(2 * na - 1);
  constexpr size_t kOffset = __builtin_clzl(1) - (kChunks - 1);
  const size_t base_u = std::max(neg_ceil_log, kOffset) - kOffset;
  if (ABSL_PREDICT_TRUE(na < 6)) {
    TC_ASSERT_LT(base_u, kChunks);
    return base_u;
  }
  const size_t sub =
      static_cast<size_t>(base_u > 0 && pt.free_pages() > longest);
  const size_t i = base_u - sub;
  TC_ASSERT_LT(i, kChunks);
  return i;
}

template <class TrackerType>
inline size_t HugePageFiller<TrackerType>::IndexFor(
    const TrackerType& pt) const {
  TC_ASSERT(!pt.empty());
  // For dense hugepages, the first dimension that we manage trackers along is
  // nallocs. This is different from tracking for sparse spans -- the first
  // dimension is the longest-free-range and the second one uses nallocs. So,
  // for dense spans, there is no need to distribute them using nallocs again.
  if (pt.HasDenseSpans()) return 0;
  return SparseIndexFor(pt, pt.longest_free_range());
}

template <class TrackerType>
inline size_t HugePageFiller<TrackerType>::SparseListFor(
    const Length longest, const size_t chunk) const {
  TC_ASSERT_LT(longest, kPagesPerHugePage);
  return longest.raw_num() * kChunks + chunk;
}

template <class TrackerType>
inline size_t HugePageFiller<TrackerType>::DenseListFor(size_t nallocs) const {
  TC_ASSERT_LE(nallocs, kPagesPerHugePage.raw_num());
  return kPagesPerHugePage.raw_num() - nallocs;
}

template <class TrackerType>
inline size_t HugePageFiller<TrackerType>::ListFor(
    const TrackerType& pt) const {
  if (pt.HasDenseSpans()) {
    return DenseListFor(pt.nallocs());
  }
  return SparseListFor(pt.longest_free_range(), IndexFor(pt));
}

template <class TrackerType>
inline void HugePageFiller<TrackerType>::RemoveFromFillerList(TrackerType* pt) {
  if (ABSL_PREDICT_FALSE(pt->BeingReleased())) {
    const AccessDensityPrediction type = pt->HasDenseSpans()
                                             ? AccessDensityPrediction::kDense
                                             : AccessDensityPrediction::kSparse;
    TC_ASSERT_GT(n_in_flight_release_[type], 0);
    --n_in_flight_release_[type];
    TC_ASSERT_GE(n_used_partial_released_[type], pt->used_pages());
    n_used_partial_released_[type] -= pt->used_pages();
    return;
  }

  if (ABSL_PREDICT_FALSE(pt->donated())) {
    Length longest = pt->longest_free_range();
    TC_ASSERT_LT(longest, kPagesPerHugePage);
    donated_alloc_.Remove(pt, longest.raw_num());
    return;
  }

  const AccessDensityPrediction type = pt->HasDenseSpans()
                                           ? AccessDensityPrediction::kDense
                                           : AccessDensityPrediction::kSparse;
  const size_t i = type == AccessDensityPrediction::kDense
                       ? DenseListFor(pt->nallocs())
                       : SparseListFor(pt->longest_free_range(), IndexFor(*pt));

  if (ABSL_PREDICT_TRUE(
          !pt->released() &&
          (pt->unbroken() ||
           subrelease_unbacked_mode_ == SubreleaseUnbackedMode::kDisabled))) {
    regular_alloc_.Remove(pt, i, type);
  } else if (pt->free_pages() <= pt->released_pages()) {
    regular_alloc_released_.Remove(pt, i, type);
    TC_ASSERT_GE(n_used_released_[type], pt->used_pages());
    n_used_released_[type] -= pt->used_pages();
  } else {
    regular_alloc_partial_released_.Remove(pt, i, type);
    TC_ASSERT_GE(n_used_partial_released_[type], pt->used_pages());
    n_used_partial_released_[type] -= pt->used_pages();
  }
}

template <class TrackerType>
inline TrackerType* absl_nullable
HugePageFiller<TrackerType>::FetchFullyFreedTracker() {
  // A parked tracker stays parked while an operation that dropped
  // pageheap_lock still holds a pointer to it (HandleFullyFreedTracker).
  for (TrackerType* pt : fully_freed_trackers_) {
    if (pt->DontFreeTracker()) {
      continue;
    }
    fully_freed_trackers_.remove(pt);
    if (pt->GetTagState().sampled_for_tagging) {
      // Set the default region name if the tracker was sampled.  No pin
      // remains, so no treatment can name it again.
      pageheap_lock.unlock();
      pt->SetAnonVmaName(set_anon_vma_name_, /*name=*/std::nullopt);
      pageheap_lock.lock();
    }
    return pt;
  }
  return nullptr;
}

template <class TrackerType>
inline void HugePageFiller<TrackerType>::AddToFillerList(
    TrackerType* pt, FillerAppendOnFree append) {
  Length longest = pt->longest_free_range();
  TC_ASSERT_LE(longest, kPagesPerHugePage);

  if (ABSL_PREDICT_FALSE(pt->BeingReleased())) {
    // In flight in ReleaseFreeFromTracker: stays off the lists, but counts as
    // a partially released hugepage.
    const AccessDensityPrediction type = pt->HasDenseSpans()
                                             ? AccessDensityPrediction::kDense
                                             : AccessDensityPrediction::kSparse;
    ++n_in_flight_release_[type];
    n_used_partial_released_[type] += pt->used_pages();
    return;
  }

  if (ABSL_PREDICT_FALSE(longest == kPagesPerHugePage)) {
    TC_ASSERT(pt->empty());
    TC_ASSERT(pt->DontFreeTracker());
    fully_freed_trackers_.prepend(pt);
    return;
  }

  // Once a donated alloc is used in any way, it degenerates into being a
  // regular alloc. This allows the algorithm to keep using it (we had to be
  // desperate to use it in the first place), and thus preserves the other
  // donated allocs.
  if (ABSL_PREDICT_FALSE(pt->donated())) {
    pt->set_donated(false);
  }

  const AccessDensityPrediction type = pt->HasDenseSpans()
                                           ? AccessDensityPrediction::kDense
                                           : AccessDensityPrediction::kSparse;
  const size_t i = type == AccessDensityPrediction::kDense
                       ? DenseListFor(pt->nallocs())
                       : SparseListFor(longest, IndexFor(*pt));

  if (ABSL_PREDICT_TRUE(
          !pt->released() &&
          (pt->unbroken() ||
           subrelease_unbacked_mode_ == SubreleaseUnbackedMode::kDisabled))) {
    regular_alloc_.Add(pt, i, type, append);
  } else if (pt->free_pages() <= pt->released_pages()) {
    regular_alloc_released_.Add(pt, i, type, append);
    n_used_released_[type] += pt->used_pages();
  } else {
    regular_alloc_partial_released_.Add(pt, i, type, append);
    n_used_partial_released_[type] += pt->used_pages();
  }
}

template <class TrackerType>
inline void HugePageFiller<TrackerType>::DonateToFillerList(TrackerType* pt) {
  Length longest = pt->longest_free_range();
  TC_ASSERT_LT(longest, kPagesPerHugePage);

  // We should never be donating already-released trackers!
  TC_ASSERT(!pt->released());
  pt->set_donated(true);

  // Donated allocs always follow finer indexing based on the longest free
  // range.
  donated_alloc_.Add(pt, longest.raw_num(), /*prepend=*/true);
}

template <class TrackerType>
inline double HugePageFiller<TrackerType>::hugepage_frac() const {
  // How many of our used pages are on non-huge pages? Since
  // everything on a released hugepage is either used or released,
  // just the difference:
  const Length used = used_pages();
  const Length used_on_rel = used_pages_in_any_subreleased();
  TC_ASSERT_GE(used, used_on_rel);
  const Length used_on_huge = used - used_on_rel;

  const Length denom = used > Length(0) ? used : Length(1);
  const double ret =
      static_cast<double>(used_on_huge.raw_num()) / denom.raw_num();
  TC_ASSERT_GE(ret, 0);
  TC_ASSERT_LE(ret, 1);
  return std::clamp<double>(ret, 0, 1);
}

template <class TrackerType>
template <typename F>
void HugePageFiller<TrackerType>::ForEachHugePage(const F& func) {
  if (donated_alloc_.size() > NHugePages(0)) {
    donated_alloc_.Iter(func, 0);
  }
  regular_alloc_.Iter(func);
  regular_alloc_partial_released_.Iter(func);
  regular_alloc_released_.Iter(func);
}

// Helper for stat functions.
template <class TrackerType>
inline Length HugePageFiller<TrackerType>::free_pages() const {
  return size().in_pages() - used_pages() - unmapped_pages();
}

}  // namespace tcmalloc_internal
}  // namespace tcmalloc
GOOGLE_MALLOC_SECTION_END

#endif  // TCMALLOC_HUGE_PAGE_FILLER_H_

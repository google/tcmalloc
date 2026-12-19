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

#ifndef TCMALLOC_HUGE_REGION_H_
#define TCMALLOC_HUGE_REGION_H_
#include <stddef.h>
#include <stdint.h>

#include <algorithm>
#include <utility>

#include "absl/base/attributes.h"
#include "absl/base/internal/cycleclock.h"
#include "absl/base/nullability.h"
#include "absl/base/optimization.h"
#include "absl/functional/function_ref.h"
#include "absl/strings/str_format.h"
#include "absl/time/time.h"
#include "tcmalloc/huge_cache.h"
#include "tcmalloc/huge_page_options.h"
#include "tcmalloc/huge_page_subrelease.h"
#include "tcmalloc/huge_pages.h"
#include "tcmalloc/internal/clock.h"
#include "tcmalloc/internal/config.h"
#include "tcmalloc/internal/linked_list.h"
#include "tcmalloc/internal/logging.h"
#include "tcmalloc/internal/memory_tag.h"
#include "tcmalloc/internal/min_max_tracker.h"
#include "tcmalloc/internal/range_tracker.h"
#include "tcmalloc/internal/timeseries_tracker.h"
#include "tcmalloc/pages.h"
#include "tcmalloc/stats.h"

GOOGLE_MALLOC_SECTION_BEGIN
namespace tcmalloc {
namespace tcmalloc_internal {

// Track allocations from a fixed-size multiple huge page region.
// Similar to PageTracker but a few important differences:
// - crosses multiple hugepages
// - backs region on demand
// - supports breaking up the partially-allocated region for use elsewhere
//
// This is intended to help with fast allocation of regions too large
// for HugePageFiller, but too small to round to a full hugepage; both
// lengths that do fit in a hugepage, but often wouldn't fit in
// available gaps (1.75 MiB), and lengths that don't fit, but would
// introduce unacceptable fragmentation (2.1 MiB).
//
class HugeRegion : public TList<HugeRegion>::Elem {
 public:
  // We could template this if there was any need.
  static constexpr HugeLength kRegionSize = HLFromBytes(1024 * 1024 * 1024);
  static constexpr size_t kNumHugePages = kRegionSize.raw_num();
  [[nodiscard]] static constexpr HugeLength size() { return kRegionSize; }

  // REQUIRES: r.len() == size(); r unbacked.
  // `unback` may drop pageheap_lock around the syscall (see UnbackHugepages).
  HugeRegion(
      HugeRange r, MemoryModifyFunction& unback ABSL_ATTRIBUTE_LIFETIME_BOUND,
      MemoryTagFunction& set_anon_vma_name ABSL_ATTRIBUTE_LIFETIME_BOUND);
  HugeRegion() = delete;

  // If available, return a range of n free pages, setting *from_released =
  // true iff the returned range is currently unbacked.
  // Returns false if no range available.
  [[nodiscard]] bool MaybeGet(Length n, PageId* absl_nonnull p,
                              bool* absl_nonnull from_released);

  struct PutResult {
    // Hugepages made free-and-backed (and not unbacked) by this call.
    HugeLength free_backed = NHugePages(0);
    // Hugepages unbacked by this call.
    HugeLength unbacked = NHugePages(0);
  };

  // Return r for new allocations.
  // If release=true, release any hugepages made empty as a result.
  // `on_longest_free_changed` is invoked with pageheap_lock held around each
  // unback batch after marking and after unmarking the batch in `tracker_`.
  // REQUIRES: Range{p, n} was the result of a previous MaybeGet.
  PutResult Put(Range r, bool release,
                absl::FunctionRef<void()> on_longest_free_changed);

  // Release <desired> number of pages from free-and-backed hugepages from the
  // region. If adaptive_release is true, we scan the hugepages in reverse order
  // to select candidates for release. This order is opposite to the allocation
  // order, so we hope to release pages that won't be soon allocated.
  // `on_longest_free_changed` is invoked with pageheap_lock held around each
  // unback batch after marking and after unmarking the batch in `tracker_`.
  [[nodiscard]] HugeLength Release(
      Length desired, HugeRegionAdaptiveRelease adaptive_release,
      absl::FunctionRef<void()> on_longest_free_changed);

  // Is p located in this region?
  [[nodiscard]] bool contains(PageId p) const { return location_.contains(p); }

  // Reports which pages of `hp` are allocated.
  //
  // A hugepage whose unback is in flight (see UnbackHugepages) reads back as
  // fully allocated: the reservation marks it used precisely so that nobody
  // hands it out while the syscall runs without pageheap_lock.
  [[nodiscard]] bool GetPageAllocationStatus(HugePage hp,
                                             PageBitmap& pages) const {
    if (!contains(hp.first_page())) {
      return false;
    }
    pages.Clear();
    size_t hp_offset = (hp - location_.start()).raw_num();
    if (!backed_[hp_offset]) {
      return true;
    }
    size_t start_page = hp_offset * kPagesPerHugePage.raw_num();
    CopyBits(pages, 0, tracker_.bits(), start_page,
             kPagesPerHugePage.raw_num());
    return true;
  }

  // Stats
  [[nodiscard]] Length used_pages() const { return Length(tracker_.used()); }
  [[nodiscard]] Length free_pages() const {
    return size().in_pages() - unmapped_pages() - used_pages();
  }
  [[nodiscard]] Length unmapped_pages() const {
    return (size() - nbacked_).in_pages();
  }

  void AddSpanStats(SmallSpanStats* small, LargeSpanStats* large) const;

  [[nodiscard]] HugeLength backed() const;

  // Returns the number of hugepages that have been fully free (i.e. no
  // allocated pages on them), but are backed. We release hugepages lazily when
  // huge-regions-more-often feature is enabled.
  [[nodiscard]] HugeLength free_backed() const;
  [[nodiscard]] Length longest_free() const {
    return Length(tracker_.longest_free());
  }

  void Print(Printer& out) const;
  void PrintInPbtxt(PbtxtRegion& detail) const;

  [[nodiscard]] BackingStats stats() const;

  // We don't define this as operator< because it's a rather specialized order.
  //
  // Ties on longest_free() are broken by start address so regions have a
  // strict total order: resorting a region across a transient mark/unmark
  // returns it to its exact position among tied peers rather than moving it
  // ahead of them and terminating ReleasePages' reverse list_ walk early.
  [[nodiscard]] bool BetterToAllocThan(const HugeRegion* rhs) const {
    if (longest_free() != rhs->longest_free()) {
      return longest_free() < rhs->longest_free();
    }
    return location_.start() < rhs->location_.start();
  }

 private:
  RangeTracker<kRegionSize.in_pages().raw_num()> tracker_;

  HugeRange location_;

  [[nodiscard]] bool CanUnback(size_t i) const {
    TC_ASSERT_LT(i, kNumHugePages);
    return backed_[i] && pages_used_[i] == Length(0);
  }

  // Adjust counts of allocs-per-hugepage for r being added/removed.

  // *from_released is set to true iff r is currently unbacked
  void Inc(Range r, bool* from_released);
  // If release is true, unback any hugepage that becomes empty.
  PutResult Dec(Range r, bool release,
                absl::FunctionRef<void()> on_longest_free_changed);

  // Unbacks the free-and-backed hugepages set in maybe_unback, in contiguous
  // batches. unback_ may drop pageheap_lock; each batch is hidden from Get, Put
  // and Release for the duration and every candidate is re-validated under the
  // lock before it is unbacked.
  HugeLength UnbackHugepages(const Bitmap<kNumHugePages>& maybe_unback,
                             absl::FunctionRef<void()> on_longest_free_changed);

  // How many pages are used in each hugepage?
  Length pages_used_[kNumHugePages];
  // Is this hugepage backed?
  bool backed_[kNumHugePages];
  HugeLength nbacked_;
  HugeLength total_unbacked_{NHugePages(0)};
  HugeLength free_backed_count_;
  Bitmap<kNumHugePages> unreleasable_hugepages_;

  MemoryModifyFunction& unback_;
};

// Manage a set of regions from which we allocate.
// Strategy: Allocate from the most fragmented region that fits.
template <typename Region>
class HugeRegionSet {
 public:
  explicit HugeRegionSet(HugeRegionUsageOption use_huge_region_more_often,
                         Clock clock)
      : n_(0),
        use_huge_region_more_often_(use_huge_region_more_often),
        backed_huge_pages_(NHugePages(0)),
        free_backed_count_(NHugePages(0)),
        lowater_free_backed_(NHugePages(0)),
#ifndef TCMALLOC_INTERNAL_LEGACY_LOCKING2
        clock_(clock),
#endif
        usage_tracker_(clock, kTimeseriesWindow),
        free_backed_tracker_(clock, kTimeseriesWindow),
        activity_tracker_(clock, kTimeseriesWindow / kTimeseriesEpochs) {
  }

  // If available, return a range of n free pages, setting *from_released =
  // true iff the returned range is currently unbacked.
  // Returns false if no range available.
  [[nodiscard]] bool MaybeGet(Length n, PageId* absl_nonnull page,
                              bool* absl_nonnull from_released);

  // Return an allocation to a region (if one matches!)
  [[nodiscard]] bool MaybePut(Range r);

  // Add region to the set.
  void Contribute(Region* region);

  // Releases unused but backed hugepages from the set.
  // - If hit_limit is true, we release up to desired pages.
  // - Otherwise, if use_adaptive is enabled:
  //   - If demand_release is enabled, we release free backed hugepages
  //     exceeding the recent demand requirement over `intervals` (or all free
  //     backed hugepages when `intervals` are zero).
  //   - Otherwise, we release up to the low water mark of free backed pages.
  // - Otherwise, we release a fraction of the free backed pages.
  [[nodiscard]] Length ReleasePages(Length desired,
                                    HugeRegionAdaptiveRelease use_adaptive,
                                    bool hit_limit,
                                    HugeRegionDemandRelease demand_release,
                                    SkipSubreleaseIntervals intervals);

  void Print(Printer& out) const;
  void PrintInPbtxt(PbtxtRegion& hpaa) const;
  void AddSpanStats(SmallSpanStats* small, LargeSpanStats* large) const;
  [[nodiscard]] BackingStats stats() const;
  [[nodiscard]] HugeLength free_backed() const;
  [[nodiscard]] size_t ActiveRegions() const;
  [[nodiscard]] bool UseHugeRegionMoreOften() const {
    return use_huge_region_more_often_ ==
           HugeRegionUsageOption::kUseForAllLargeAllocs;
  }

  [[nodiscard]] bool GetPageAllocationStatus(HugePage hp,
                                             PageBitmap& pages) const {
    for (const Region* r : list_) {
      if (r->GetPageAllocationStatus(hp, pages)) {
        return true;
      }
    }
    return false;
  }

 private:
  static constexpr double kFractionToReleaseFromRegion = 0.1;
  static constexpr absl::Duration kTimeseriesWindow = absl::Minutes(10);
  static constexpr size_t kTimeseriesEpochs = 600;
  // Coarse window size for demand-based release so 1s-epoch bursts cannot pin
  // MaxMinOverTime at a transient peak (matches HugePageFiller's ~37.5s scale
  // while dividing kTimeseriesWindow evenly).
  static constexpr absl::Duration kDemandBucketLength = absl::Seconds(30);

  [[nodiscard]] static HugeLength RegionBacked(const Region& r) {
    return Region::size() - HLFromPages(r.unmapped_pages());
  }

  [[nodiscard]] HugeLength in_use_huge_pages() const {
    TC_ASSERT_GE(backed_huge_pages_, free_backed_count_);
    return backed_huge_pages_ - free_backed_count_;
  }

  // Computes how many free-and-backed hugepages exceed recent usage demand over
  // `intervals` (matching HugePageFiller's short-term fluctuation + long-term
  // trend model). Advances usage_tracker_ to the current clock epoch first so
  // expired peaks roll off even when no Get/Put traffic has arrived.
  [[nodiscard]] HugeLength DemandBasedReleaseTarget(
      SkipSubreleaseIntervals intervals) {
    if (free_backed_count_ == NHugePages(0)) {
      return NHugePages(0);
    }
#ifdef TCMALLOC_INTERNAL_LEGACY_LOCKING2
    usage_tracker_.Report(in_use_huge_pages());
#else
    usage_tracker_.Report(in_use_huge_pages(), clock_.now());
#endif
    if (!intervals.SkipSubreleaseEnabled()) {
      return free_backed_count_;
    }

    HugeLength required;
    if (intervals.IsPeakIntervalSet()) {
      const absl::Duration peak_interval =
          std::max(std::min(intervals.peak_interval, kTimeseriesWindow),
                   absl::ZeroDuration());
      required = usage_tracker_.MaxOverTime(peak_interval);
    } else {
      absl::Duration short_interval = intervals.short_interval;
      absl::Duration long_interval = intervals.long_interval;
      if (short_interval > absl::ZeroDuration() &&
          long_interval > absl::ZeroDuration()) {
        short_interval = std::min(short_interval, long_interval);
      }
      short_interval = std::max(std::min(short_interval, kTimeseriesWindow),
                                absl::ZeroDuration());
      long_interval = std::max(std::min(long_interval, kTimeseriesWindow),
                               absl::ZeroDuration());
      const HugeLength short_fluctuation =
          usage_tracker_.MaxDiffOverTime(short_interval, kDemandBucketLength);
      const HugeLength long_trend =
          usage_tracker_.MaxMinOverTime(long_interval, kDemandBucketLength);
      const HugeLength peak = usage_tracker_.MaxOverTime(kTimeseriesWindow);
      required = std::min(peak, short_fluctuation + long_trend);
    }
    if (backed_huge_pages_ <= required) {
      return NHugePages(0);
    }
    return std::min(backed_huge_pages_ - required, free_backed_count_);
  }

  struct ActivityDelta {
    HugeLength backed = NHugePages(0);
    HugeLength unbacked = NHugePages(0);
  };

  struct ActivityEntry {
    HugeLength backed = NHugePages(0);
    HugeLength unbacked = NHugePages(0);
    bool valid = false;

    [[nodiscard]] static ActivityEntry Nil() { return {}; }

    void Report(ActivityDelta delta) {
      valid = true;
      backed += delta.backed;
      unbacked += delta.unbacked;
    }

    [[nodiscard]] bool empty() const { return !valid; }
  };

  [[nodiscard]] ActivityEntry RecentActivity() const {
    ActivityEntry total;
    activity_tracker_.IterBackwards(
        [&](size_t, size_t, const ActivityEntry& entry) GOOGLE_MALLOC_SECTION {
          total.backed += entry.backed;
          total.unbacked += entry.unbacked;
        },
        kTimeseriesWindow);
    return total;
  }

  [[nodiscard]] double HitRate() const {
    const double total = static_cast<double>(hits_ + misses_);
    if (total == 0.0) return 0.0;
    return static_cast<double>(hits_) / total;
  }

  void ReportStats(ActivityDelta activity) {
#ifdef TCMALLOC_INTERNAL_LEGACY_LOCKING2
    usage_tracker_.Report(in_use_huge_pages());
    free_backed_tracker_.Report(free_backed_count_);
    activity_tracker_.Report(activity);
#else
    const int64_t now = clock_.now();
    usage_tracker_.Report(in_use_huge_pages(), now);
    free_backed_tracker_.Report(free_backed_count_, now);
    activity_tracker_.Report(activity, now);
#endif
  }

  void Fix(Region* absl_nonnull r) {
    // We've changed r's fragmentation--move it through the list to the
    // correct home (if needed).
    Rise(r);
    Fall(r);
  }

  // Check if r has to move forward in the list.
  void Rise(Region* absl_nonnull r) {
    auto prev = list_.at(r);
    --prev;
    if (prev == list_.end()) return;           // we're at the front
    if (!r->BetterToAllocThan(*prev)) return;  // we're far enough forward
    list_.remove(r);
    for (auto iter = prev; iter != list_.end(); --iter) {
      if (!r->BetterToAllocThan(*iter)) {
        list_.append(*iter, r);
        return;
      }
    }
    list_.prepend(r);
  }

  // Check if r has to move backward in the list.
  void Fall(Region* absl_nonnull r) {
    auto next = list_.at(r);
    ++next;
    if (next == list_.end()) return;          // we're at the back
    if (!next->BetterToAllocThan(r)) return;  // we're far enough back
    list_.remove(r);
    for (auto iter = next; iter != list_.end(); ++iter) {
      if (!iter->BetterToAllocThan(r)) {
        list_.prepend(*iter, r);
        return;
      }
    }
    list_.append(r);
  }

  // Add r in its sorted place.
  void AddToList(Region* absl_nonnull r) {
    for (Region* curr : list_) {
      if (r->BetterToAllocThan(curr)) {
        list_.prepend(curr, r);
        return;
      }
    }

    // Note this handles the empty-list case
    list_.append(r);
  }

  size_t n_;
  HugeRegionUsageOption use_huge_region_more_often_;
  // Sorted by BetterToAllocThan (longest_free() increasing, ties broken by
  // start address).
  TList<Region> list_;
  HugeLength backed_huge_pages_;
  HugeLength free_backed_count_;
  HugeLength lowater_free_backed_;
  size_t hits_{0};
  size_t misses_{0};
#ifndef TCMALLOC_INTERNAL_LEGACY_LOCKING2
  Clock clock_;
#endif
  MinMaxTracker<HugeLength, kTimeseriesEpochs> usage_tracker_;
  MinMaxTracker<HugeLength, kTimeseriesEpochs> free_backed_tracker_;
  TimeSeriesTracker<ActivityEntry, ActivityDelta, kTimeseriesEpochs>
      activity_tracker_;
};

// REQUIRES: r.len() == size(); r unbacked.
inline HugeRegion::HugeRegion(HugeRange r, MemoryModifyFunction& unback,
                              MemoryTagFunction& set_anon_vma_name)
    : tracker_{},
      location_(r),
      pages_used_{},
      backed_{},
      nbacked_(NHugePages(0)),
      unreleasable_hugepages_{},
      unback_(unback) {
  for (int i = 0; i < kNumHugePages; ++i) {
    // These are already 0 but for clarity...
    pages_used_[i] = Length(0);
    backed_[i] = false;
  }
  unreleasable_hugepages_.SetRange(0, kNumHugePages);
  free_backed_count_ = NHugePages(0);

  char name[256];
  MemoryTag tag = GetMemoryTag(r.start_addr());
  absl::SNPrintF(name, sizeof(name), "tcmalloc_huge_region_%s",
                 MemoryTagToLabel(tag));
  set_anon_vma_name(Range(r), name);
}

inline bool HugeRegion::MaybeGet(Length n, PageId* absl_nonnull p,
                                 bool* absl_nonnull from_released) {
  if (n > longest_free()) return false;
  TC_ASSERT_GT(n, Length(0));
  auto index =
      Length(tracker_.FindAndMark<LongestFreeMode::kEager>(n.raw_num()));

  PageId page = location_.start().first_page() + index;
  *p = page;

  // the last hugepage we touch
  Inc(Range{page, n}, from_released);
  return true;
}

// If release=true, release any hugepages made empty as a result.
inline HugeRegion::PutResult HugeRegion::Put(
    Range r, bool release, absl::FunctionRef<void()> on_longest_free_changed) {
  Length index = r.p - location_.start().first_page();
  tracker_.Unmark<LongestFreeMode::kEager>(index.raw_num(), r.n.raw_num());

  return Dec(r, release, on_longest_free_changed);
}

// Release hugepages that are unused but backed.
// TODO(b/199203282): We release <desired> pages, rounded up to a hugepage, from
// free but backed hugepages from the region. We can explore a more
// sophisticated mechanism similar to Filler/Cache, that accounts for a recent
// peak while releasing pages.
inline HugeLength HugeRegion::Release(
    Length desired, HugeRegionAdaptiveRelease adaptive_release,
    absl::FunctionRef<void()> on_longest_free_changed) {
  const Length free_yet_backed = free_backed_count_.in_pages();
  const Length to_release = std::min(desired, free_yet_backed);
  if (to_release == Length(0)) return NHugePages(0);

  Bitmap<kNumHugePages> should_unback;
  HugeLength release_target = NHugePages(0);
  const HugeLength needed = HLFromPages(to_release);
  const bool reverse = adaptive_release == HugeRegionAdaptiveRelease::kEnabled;
  size_t index = reverse ? kNumHugePages : 0, n = 0;

  const auto next_free_range =
      [reverse, this](size_t* index, size_t* n) GOOGLE_MALLOC_SECTION {
        return reverse ? unreleasable_hugepages_.PrevFreeRange(*index, index, n)
                       : unreleasable_hugepages_.NextFreeRange(*index + *n,
                                                               index, n);
      };

  while (next_free_range(&index, &n)) {
    const HugeLength count = std::min(NHugePages(n), needed - release_target);
    const size_t start = reverse ? (index + n - count.raw_num()) : index;
    should_unback.SetRange(start, count.raw_num());
#ifndef NDEBUG
    for (size_t i = 0; i < count.raw_num(); ++i) {
      TC_ASSERT(backed_[start + i]);
      TC_ASSERT_EQ(pages_used_[start + i], Length(0));
    }
#endif  // NDEBUG
    release_target += count;
    if (release_target == needed) break;
  }
  return UnbackHugepages(should_unback, on_longest_free_changed);
}

inline void HugeRegion::AddSpanStats(SmallSpanStats* small,
                                     LargeSpanStats* large) const {
  size_t index = 0, n;
  Length f, u;
  // This is complicated a bit by the backed/unbacked status of pages.
  while (tracker_.NextFreeRange(index, &index, &n)) {
    // [index, index + n) is an *unused* range.  As it may cross
    // hugepages, we may need to truncate it so it is either a
    // *free* or a *released* range, and compute a reasonable value
    // for its "when".
    PageId p = location_.start().first_page() + Length(index);
    const HugePage hp = HugePageContaining(p);
    size_t i = (hp - location_.start()) / NHugePages(1);
    const bool backed = backed_[i];
    Length truncated;
    while (n > 0 && backed_[i] == backed) {
      const PageId lim = (location_.start() + NHugePages(i + 1)).first_page();
      Length here = std::min(Length(n), lim - p);
      truncated += here;
      n -= here.raw_num();
      p += here;
      i++;
      TC_ASSERT(i < kNumHugePages || n == 0);
    }
    n = truncated.raw_num();
    const bool released = !backed;
    if (released) {
      u += Length(n);
    } else {
      f += Length(n);
    }
    if (Length(n) < kMaxPages) {
      if (small != nullptr) {
        if (released) {
          small->returned_length[n]++;
        } else {
          small->normal_length[n]++;
        }
      }
    } else {
      if (large != nullptr) {
        large->spans++;
        if (released) {
          large->returned_pages += Length(n);
        } else {
          large->normal_pages += Length(n);
        }
      }
    }

    index += n;
  }
  TC_CHECK_EQ(f, free_pages());
  TC_CHECK_EQ(u, unmapped_pages());
}

inline HugeLength HugeRegion::free_backed() const { return free_backed_count_; }

inline HugeLength HugeRegion::backed() const {
  HugeLength b;
  for (int i = 0; i < kNumHugePages; ++i) {
    if (backed_[i]) {
      ++b;
    }
  }

  return b;
}

inline void HugeRegion::Print(Printer& out) const {
  const size_t kib_used = used_pages().in_bytes() / 1024;
  const size_t kib_free = free_pages().in_bytes() / 1024;
  const size_t kib_longest_free = longest_free().in_bytes() / 1024;
  const HugeLength unbacked = size() - backed();
  const size_t mib_unbacked = unbacked.in_mib();
  out.printf(
      "HugeRegion: %zu KiB used, %zu KiB free, "
      "%zu KiB contiguous space, %zu MiB unbacked, "
      "%zu MiB unbacked lifetime\n",
      kib_used, kib_free, kib_longest_free, mib_unbacked,
      total_unbacked_.in_bytes() / 1024 / 1024);
}

inline void HugeRegion::PrintInPbtxt(PbtxtRegion& detail) const {
  detail.PrintI64("used_bytes", used_pages().in_bytes());
  detail.PrintI64("free_bytes", free_pages().in_bytes());
  detail.PrintI64("longest_free_range_bytes", longest_free().in_bytes());
  const HugeLength unbacked = size() - backed();
  detail.PrintI64("unbacked_bytes", unbacked.in_bytes());
  detail.PrintI64("total_unbacked_bytes", total_unbacked_.in_bytes());
  detail.PrintI64("backed_fully_free_bytes", free_backed().in_bytes());
}

inline BackingStats HugeRegion::stats() const {
  BackingStats s;
  s.system_bytes = location_.len().in_bytes();
  s.free_bytes = free_pages().in_bytes();
  s.unmapped_bytes = unmapped_pages().in_bytes();
  return s;
}

inline void HugeRegion::Inc(Range r, bool* from_released) {
  bool should_back = false;
  while (r.n > Length(0)) {
    const HugePage hp = HugePageContaining(r.p);
    const size_t i = (hp - location_.start()) / NHugePages(1);
    const PageId lim = (hp + NHugePages(1)).first_page();
    Length here = std::min(r.n, lim - r.p);
    if (pages_used_[i] == Length(0)) {
      if (backed_[i]) {
        TC_ASSERT_GT(free_backed_count_, NHugePages(0));
        --free_backed_count_;
        unreleasable_hugepages_.SetBit(i);
      } else {
        backed_[i] = true;
        should_back = true;
        ++nbacked_;
      }
    }
    pages_used_[i] += here;
    TC_ASSERT_LE(pages_used_[i], kPagesPerHugePage);
    r.p += here;
    r.n -= here;
  }
  *from_released = should_back;
}

inline HugeRegion::PutResult HugeRegion::Dec(
    Range r, bool release, absl::FunctionRef<void()> on_longest_free_changed) {
  Bitmap<kNumHugePages> should_unback;
  HugeLength newly_free_backed = NHugePages(0);
  while (r.n > Length(0)) {
    const HugePage hp = HugePageContaining(r.p);
    const size_t i = (hp - location_.start()) / NHugePages(1);
    const PageId lim = (hp + NHugePages(1)).first_page();
    Length here = std::min(r.n, lim - r.p);
    TC_ASSERT_GT(here, Length(0));
    TC_ASSERT_GE(pages_used_[i], here);
    TC_ASSERT(backed_[i]);
    pages_used_[i] -= here;
    if (pages_used_[i] == Length(0)) {
      should_unback.SetBit(i);
      ++free_backed_count_;
      ++newly_free_backed;
      unreleasable_hugepages_.ClearBit(i);
    }
    r.p += here;
    r.n -= here;
  }
  HugeLength unbacked = NHugePages(0);
  if (release && newly_free_backed > NHugePages(0)) {
    unbacked = UnbackHugepages(should_unback, on_longest_free_changed);
    TC_ASSERT_LE(unbacked, newly_free_backed);
    newly_free_backed -= unbacked;
  }
  return {.free_backed = newly_free_backed, .unbacked = unbacked};
}

inline HugeLength HugeRegion::UnbackHugepages(
    const Bitmap<kNumHugePages>& maybe_unback,
    absl::FunctionRef<void()> on_longest_free_changed) {
  HugeLength released = NHugePages(0);
  size_t i = 0;
  while (i < kNumHugePages) {
    i = maybe_unback.FindSet(i);
    if (i == kNumHugePages) {
      break;
    }
    if (!CanUnback(i)) {
      i++;
      continue;
    }
    size_t j = i + 1;
    while (j < kNumHugePages && maybe_unback.GetBit(j) && CanUnback(j)) {
      j++;
    }

    HugeLength hl = NHugePages(j - i);
    HugePage p = location_.start() + NHugePages(i);

    // Temporarily block allocations to these pages.
    //
    // We both Mark and toggle pages_used_, as allocations use FindAndMark but
    // Release only uses pages_used_. unback_ may drop pageheap_lock below, so
    // this is what keeps a concurrent Get, Put or Release away from the range
    // until the syscall returns.
    //
    // TODO(b/73749855): Optimize release by consulting the bitmap first.
    tracker_.Mark<LongestFreeMode::kEager>(NHugePages(i).in_pages().raw_num(),
                                           hl.in_pages().raw_num());
    Length used;
    for (size_t k = i; k != j; ++k) {
      used += std::exchange(pages_used_[k], kPagesPerHugePage);
    }
    TC_CHECK_EQ(used, Length(0));

    // Temporarily decrement free_backed_count_ as these pages are in the
    // middle of being unbacked and are not eligible for allocation/release.
    TC_ASSERT_GE(free_backed_count_, hl);
    free_backed_count_ -= hl;
    unreleasable_hugepages_.SetRange(i, j - i);

    // Marking the batch may depress longest_free(); resort the region in
    // HugeRegionSet::list_ before unback_ can drop pageheap_lock.
    on_longest_free_changed();

    if (ABSL_PREDICT_TRUE(unback_(HugeRange(p, hl)).success)) {
      nbacked_ -= hl;
      total_unbacked_ += hl;

      for (size_t k = i; k < j; k++) {
        TC_ASSERT(maybe_unback.GetBit(k));
        backed_[k] = false;
      }

      released += hl;
    } else {
      // Restore the count if unback failed.
      free_backed_count_ += hl;
      unreleasable_hugepages_.ClearRange(i, j - i);
    }

    used = Length(0);
    for (size_t k = i; k != j; ++k) {
      used += std::exchange(pages_used_[k], Length(0));
    }
    TC_CHECK_EQ(used, hl.in_pages());

    tracker_.Unmark<LongestFreeMode::kEager>(NHugePages(i).in_pages().raw_num(),
                                             hl.in_pages().raw_num());
    on_longest_free_changed();

    i = j;
  }

  TC_ASSERT_EQ(unreleasable_hugepages_.CountBits(),
               kNumHugePages - free_backed_count_.raw_num());
  return released;
}

// If available, return a range of n free pages, setting *from_released =
// true iff the returned range is currently unbacked.
// Returns false if no range available.
template <typename Region>
inline bool HugeRegionSet<Region>::MaybeGet(Length n, PageId* absl_nonnull page,
                                            bool* absl_nonnull from_released) {
  for (Region* region : list_) {
    const HugeLength free_backed_before = region->free_backed();
    const HugeLength backed_before = RegionBacked(*region);
    if (region->MaybeGet(n, page, from_released)) {
      const HugeLength free_backed_after = region->free_backed();
      const HugeLength backed_after = RegionBacked(*region);
      TC_ASSERT_LE(free_backed_after, free_backed_before);
      TC_ASSERT_GE(backed_after, backed_before);
      const HugeLength diff = free_backed_before - free_backed_after;
      TC_ASSERT_GE(free_backed_count_, diff);
      free_backed_count_ -= diff;
      const HugeLength newly_backed = backed_after - backed_before;
      backed_huge_pages_ += newly_backed;
      if (*from_released) {
        ++misses_;
      } else {
        ++hits_;
      }
      lowater_free_backed_ = std::min(lowater_free_backed_, free_backed_count_);
      Fix(region);
      ReportStats({.backed = newly_backed});
      return true;
    }
  }
  return false;
}

// Return an allocation to a region (if one matches!)
template <typename Region>
inline bool HugeRegionSet<Region>::MaybePut(Range r) {
  // When HugeRegionMoreOften experiment is enabled, we do not release
  // free-but-backed hugepages when we deallocate pages, but we do that
  // periodically on the background thread.
  const bool release = !UseHugeRegionMoreOften();
  for (Region* region : list_) {
    if (region->contains(r.p)) {
      // region->Put may drop pageheap_lock while unbacking the contiguous run
      // of hugepages emptied by r. UnbackHugepages claims that entire run
      // before unlocking, so apply Put's own deltas rather than before/after
      // diffs across the lock drop.
      const auto [free_backed, unbacked] =
          region->Put(r, release, [&]() GOOGLE_MALLOC_SECTION { Fix(region); });
      free_backed_count_ += free_backed;
      TC_ASSERT_GE(backed_huge_pages_, unbacked);
      backed_huge_pages_ -= unbacked;
      Fix(region);
      ReportStats({.unbacked = unbacked});
      return true;
    }
  }

  return false;
}

// Add region to the set.
template <typename Region>
inline void HugeRegionSet<Region>::Contribute(Region* region) {
  n_++;
  const HugeLength backed = RegionBacked(*region);
  backed_huge_pages_ += backed;
  free_backed_count_ += region->free_backed();
  AddToList(region);
  if (backed > NHugePages(0)) {
    ReportStats({.backed = backed});
  }
}

template <typename Region>
inline Length HugeRegionSet<Region>::ReleasePages(
    Length desired, HugeRegionAdaptiveRelease use_adaptive, bool hit_limit,
    HugeRegionDemandRelease demand_release, SkipSubreleaseIntervals intervals) {
  Length to_release;
  if (hit_limit) {
    to_release = desired;
  } else if (use_adaptive == HugeRegionAdaptiveRelease::kEnabled) {
    if (demand_release == HugeRegionDemandRelease::kEnabled) {
      to_release = DemandBasedReleaseTarget(intervals).in_pages();
    } else {
      to_release = lowater_free_backed_.in_pages();
    }
  } else {
    to_release =
        Length(static_cast<size_t>(free_backed_count_.in_pages().raw_num() *
                                   kFractionToReleaseFromRegion));
  }

  Length released;
  auto release_from_region = [&](Region& region) GOOGLE_MALLOC_SECTION {
    Length region_target = to_release - released;

    Length region_released =
        region
            .Release(region_target, use_adaptive,
                     [&]() GOOGLE_MALLOC_SECTION { Fix(&region); })
            .in_pages();
    released += region_released;
  };

  // Bound the number of regions visited.
  //
  // Once Release drops pageheap_lock around the unback syscall, a concurrent
  // Get or Put can call Fix() and move the region we are standing on to a
  // different place in list_. ++it then follows the node's new neighbours and
  // can revisit regions instead of reaching the end.
  //
  // The iterator itself stays valid: regions are only ever added to the set,
  // never removed or destroyed, and Fix() re-inserts under the same lock hold
  // that removed. So this is a liveness concern, not a safety one.
  //
  // Each successful unback also grows `released`, so the `released >=
  // to_release` test normally terminates the sweep. It does not if the unbacks
  // keep failing: those still drop the lock but make no progress. This bound
  // makes termination independent of that.
  const size_t max_visits = n_;
  size_t visits = 0;

  if (use_adaptive == HugeRegionAdaptiveRelease::kEnabled) {
    for (auto it = list_.rbegin(); it != list_.rend(); ++it) {
      if (released >= to_release || visits++ >= max_visits) break;
      release_from_region(**it);
    }
  } else {
    for (Region* region : list_) {
      if (released >= to_release || visits++ >= max_visits) break;
      release_from_region(*region);
    }
  }

  HugeLength released_hl = HLFromPages(released);
  TC_ASSERT_LE(released_hl, free_backed_count_);
  TC_ASSERT_LE(released_hl, backed_huge_pages_);
  free_backed_count_ -= released_hl;
  backed_huge_pages_ -= released_hl;
  lowater_free_backed_ = free_backed_count_;
  if (released_hl > NHugePages(0)) {
    ReportStats({.unbacked = released_hl});
  }

  return released;
}

template <typename Region>
inline void HugeRegionSet<Region>::Print(Printer& out) const {
  out.printf("HugeRegionSet: 1 MiB+ allocations best-fit into %zu MiB slabs\n",
             Region::size().in_bytes() / 1024 / 1024);
  out.printf("HugeRegionSet: %zu total regions\n", n_);
  Length total_free;
  HugeLength total_backed = NHugePages(0);
  HugeLength total_free_backed = NHugePages(0);

  for (Region* region : list_) {
    region->Print(out);
    total_free += region->free_pages();
    total_backed += region->backed();
    total_free_backed += region->free_backed();
  }
  // An in-flight ReleasePages sweep has already subtracted its batches from
  // each region's free_backed() (and completed batches from backed()), while
  // ReleasePages updates backed_huge_pages_ and free_backed_count_ on return.
  TC_ASSERT_LE(total_backed, backed_huge_pages_);
  TC_ASSERT_LE(total_free_backed, free_backed_count_);

  out.printf(
      "HugeRegionSet: %v hugepages backed, %v backed and free, "
      "%v low water mark free backed, out of %v total\n",
      total_backed, total_free_backed, lowater_free_backed_,
      Region::size() * n_);

  const Length in_pages = total_backed.in_pages();
  out.printf("HugeRegionSet: %v pages free in backed region, %.4f free\n",
             total_free,
             in_pages > Length(0) ? static_cast<double>(total_free.raw_num()) /
                                        static_cast<double>(in_pages.raw_num())
                                  : 0.0);

  const HugeLength usage = in_use_huge_pages();
  const HugeLength usage_min = usage_tracker_.MinOverTime(kTimeseriesWindow);
  const HugeLength usage_max = usage_tracker_.MaxOverTime(kTimeseriesWindow);
  out.printf(
      "HugeRegionSet: recent usage range: %zu min - %zu curr - %zu max MiB\n",
      usage_min.in_mib(), usage.in_mib(), usage_max.in_mib());

  const HugeLength free_min =
      free_backed_tracker_.MinOverTime(kTimeseriesWindow);
  const HugeLength free_max =
      free_backed_tracker_.MaxOverTime(kTimeseriesWindow);
  out.printf(
      "HugeRegionSet: recent free backed range: %zu min - %zu curr - %zu max "
      "MiB\n",
      free_min.in_mib(), free_backed_count_.in_mib(), free_max.in_mib());

  const ActivityEntry recent_activity = RecentActivity();
  out.printf(
      "HugeRegionSet: %.3f hit rate (%zu hits, %zu misses), "
      "%zu MiB backed and %zu MiB unbacked in recent window\n",
      HitRate(), hits_, misses_, recent_activity.backed.in_mib(),
      recent_activity.unbacked.in_mib());

  usage_tracker_.Print(out, "HugeRegionSet", "Usage");
  free_backed_tracker_.Print(out, "HugeRegionSet", "Free backed");

  const absl::Duration epoch_length = kTimeseriesWindow / kTimeseriesEpochs;
  const int64_t epoch_ms = absl::ToInt64Milliseconds(epoch_length);
  out.printf("\nHugeRegionSet: epoch length %lldms, number of records %zu",
             epoch_ms, kTimeseriesEpochs);
  int written = 0;
  int64_t accumulated_delta_ms = 0;
  activity_tracker_.Iter([&](size_t offset, size_t epoch_delta,
                             const ActivityEntry& entry) GOOGLE_MALLOC_SECTION {
    accumulated_delta_ms +=
        absl::ToInt64Milliseconds(epoch_delta * epoch_length);
    if (entry.backed == NHugePages(0) && entry.unbacked == NHugePages(0)) {
      return;
    }
    if ((written++) % 100 == 0) {
      out.printf("\nHugeRegionSet: Activity timeseries ");
    }
    out.printf("%zu:%zu:%v:%v,", offset, accumulated_delta_ms, entry.backed,
               entry.unbacked);
  });
  out.printf("\n");
}

template <typename Region>
inline void HugeRegionSet<Region>::PrintInPbtxt(PbtxtRegion& hpaa) const {
  hpaa.PrintI64("min_huge_region_alloc_size", 1024 * 1024);
  hpaa.PrintI64("huge_region_size", Region::size().in_bytes());
  hpaa.PrintI64("huge_region_low_water_mark_bytes",
                lowater_free_backed_.in_bytes());
  hpaa.PrintDouble("huge_region_hit_rate", HitRate());
  const ActivityEntry recent_activity = RecentActivity();
  hpaa.PrintI64("huge_region_recent_backed_bytes",
                recent_activity.backed.in_bytes());
  hpaa.PrintI64("huge_region_recent_unbacked_bytes",
                recent_activity.unbacked.in_bytes());
  for (Region* region : list_) {
    auto detail = hpaa.CreateSubRegion("huge_region_details");
    region->PrintInPbtxt(detail);
  }

  const HugeLength usage = in_use_huge_pages();
  const HugeLength usage_min = usage_tracker_.MinOverTime(kTimeseriesWindow);
  const HugeLength usage_max = usage_tracker_.MaxOverTime(kTimeseriesWindow);
  {
    auto usage_stats = hpaa.CreateSubRegion("huge_region_usage_stats");
    usage_stats.PrintI64("min_bytes", usage_min.in_bytes());
    usage_stats.PrintI64("current_bytes", usage.in_bytes());
    usage_stats.PrintI64("max_bytes", usage_max.in_bytes());
  }

  const HugeLength free_min =
      free_backed_tracker_.MinOverTime(kTimeseriesWindow);
  const HugeLength free_max =
      free_backed_tracker_.MaxOverTime(kTimeseriesWindow);
  {
    auto free_stats = hpaa.CreateSubRegion("huge_region_free_backed_stats");
    free_stats.PrintI64("min_bytes", free_min.in_bytes());
    free_stats.PrintI64("current_bytes", free_backed_count_.in_bytes());
    free_stats.PrintI64("max_bytes", free_max.in_bytes());
  }

  usage_tracker_.PrintInPbtxt(hpaa, "huge_region_usage_history");
  free_backed_tracker_.PrintInPbtxt(hpaa, "huge_region_free_backed_history");

  {
    const absl::Duration epoch_length = kTimeseriesWindow / kTimeseriesEpochs;
    auto history = hpaa.CreateSubRegion("huge_region_activity_history");
    history.PrintI64("window_ms", absl::ToInt64Milliseconds(epoch_length));
    history.PrintI64("epochs", kTimeseriesEpochs);
    int64_t accumulated_delta_ms = 0;
    activity_tracker_.Iter(
        [&](size_t offset, size_t epoch_delta, const ActivityEntry& entry)
            GOOGLE_MALLOC_SECTION {
              accumulated_delta_ms +=
                  absl::ToInt64Milliseconds(epoch_delta * epoch_length);
              if (entry.backed == NHugePages(0) &&
                  entry.unbacked == NHugePages(0)) {
                return;
              }
              auto m = history.CreateSubRegion("measurements");
              m.PrintI64("sequence_number", offset);
              m.PrintI64("time_offset_ms", accumulated_delta_ms);
              m.PrintI64("backed_bytes", entry.backed.in_bytes());
              m.PrintI64("unbacked_bytes", entry.unbacked.in_bytes());
            });
  }
}

template <typename Region>
inline void HugeRegionSet<Region>::AddSpanStats(SmallSpanStats* small,
                                                LargeSpanStats* large) const {
  for (Region* region : list_) {
    region->AddSpanStats(small, large);
  }
}

template <typename Region>
inline size_t HugeRegionSet<Region>::ActiveRegions() const {
  return n_;
}

template <typename Region>
inline BackingStats HugeRegionSet<Region>::stats() const {
  BackingStats stats;
  for (Region* region : list_) {
    stats += region->stats();
  }

  return stats;
}

template <typename Region>
inline HugeLength HugeRegionSet<Region>::free_backed() const {
  return free_backed_count_;
}

}  // namespace tcmalloc_internal
}  // namespace tcmalloc
GOOGLE_MALLOC_SECTION_END

#endif  // TCMALLOC_HUGE_REGION_H_

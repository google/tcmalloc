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

#ifndef TCMALLOC_CENTRAL_FREELIST_H_
#define TCMALLOC_CENTRAL_FREELIST_H_

#include <stddef.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <limits>

#include "absl/algorithm/container.h"
#include "absl/base/attributes.h"
#include "absl/base/const_init.h"
#include "absl/base/internal/spinlock.h"
#include "absl/base/nullability.h"
#include "absl/base/optimization.h"
#include "absl/base/thread_annotations.h"
#include "absl/numeric/bits.h"
#include "absl/types/span.h"
#include "tcmalloc/central_freelist_options.h"
#include "tcmalloc/common.h"
#include "tcmalloc/experiment.h"
#include "tcmalloc/experiment_config.h"
#include "tcmalloc/hinted_tracker_lists.h"
#include "tcmalloc/huge_pages.h"
#include "tcmalloc/internal/atomic_stats_counter.h"
#include "tcmalloc/internal/config.h"
#include "tcmalloc/internal/delay_injection.h"
#include "tcmalloc/internal/environment.h"
#include "tcmalloc/internal/logging.h"
#include "tcmalloc/internal/optimization.h"
#include "tcmalloc/internal/system_allocator.h"
#include "tcmalloc/pages.h"
#include "tcmalloc/span.h"
#include "tcmalloc/span_stats.h"
#include "tcmalloc/static_forwarder.h"

GOOGLE_MALLOC_SECTION_BEGIN
namespace tcmalloc {
namespace tcmalloc_internal {

// TODO(b/29448043): Remove latency injection.
// TODO(b/296824599): AllocationGuardSpinLockHolder adds an AllocationGuard
// which is not yet compatible with the CentralFreeListTest code.
class ABSL_SCOPED_LOCKABLE CentralFreeListLockHolder {
 public:
  explicit CentralFreeListLockHolder(absl::base_internal::SpinLock& lock)
      ABSL_EXCLUSIVE_LOCK_FUNCTION(lock)
      : lock_(lock) {
    lock_.lock();
#ifdef TCMALLOC_INTERNAL_LATENCY_INJECTION
    ScopedDelay delay(ScopedDelay::central_freelist_delay);
#endif
  }
  ~CentralFreeListLockHolder() ABSL_UNLOCK_FUNCTION() { lock_.unlock(); }

 private:
  absl::base_internal::SpinLock& lock_;
};

namespace central_freelist_internal {

// Non-empty spans are kept in SpanPriority::kNumLists priority lists, and
// RemoveRange allocates from the lowest-indexed non-empty list.  SpanPriority
// holds the layout of these lists.
//
// A span's list index is hugepage_occupancy_tier + span_tier:
//
//  * hugepage_occupancy_tier: occupancy of the span's hugepage, 0 being fully
//    allocated (see HugepageOccupancyTierFor()).
//  * span_tier: the span's utilization.  The number of allocated objects maps
//    to one of kNumLists buckets, 0 being the most utilized (see
//    SpanUtilBucketFor()), and the buckets are folded into kSpanTiers span
//    tiers.
//
// Allocations thus go to well utilized spans on full hugepages first, so that
// sparsely populated hugepages can drain back to the page heap.
//
// Without CflHugepageOccupancyPrioritization, a span's index is its
// utilization bucket (see SpanUtilBucketFor()).
class SpanPriority {
 public:
  // Number of nonempty_ lists, and of span utilization buckets.
  static constexpr size_t kNumLists = 8;
  static_assert(1 << Span::kNonemptyIndexBits >= kNumLists);

  // Returns the span utilization bucket in [0, kNumLists) of a span
  // with `allocated` objects (`bitwidth` is absl::bit_width(allocated)).
  // `use_all_buckets_for_few_object_spans` selects bucketing by `allocated`
  // rather than by `bitwidth`; it is set for size classes with at most
  // 2 * kNumLists objects per span.
  [[nodiscard]] static uint8_t SpanUtilBucketFor(
      uint16_t allocated, uint8_t bitwidth,
      bool use_all_buckets_for_few_object_spans) {
    // We would like to bucket spans based on the number of allocated objects
    // from the span. Given a span with fewer allocated objects (i.e. when it
    // is more likely to be freed), we would like to map it to a higher bucket.
    //
    // The number of objects per span is less than or equal to
    // 2 * kNumLists. We bucket such spans by just the number of
    // allocated objects.  When the allocated objects are in the range [1, 8],
    // then we map the spans to buckets 7, 6, ... 0 respectively.  When the
    // allocated objects are more than kNumLists, then we map the span
    // to bucket 0.
    //
    // Note: This means that we may have empty, low-indexed lists.  Since our
    // hinted list bitmap fits into a single word (`kNumLists<=64`), we do not
    // track it to avoid a dependent load.
    static_assert(kNumLists <= 64,
                  "kNumLists should fit into a single word to avoid the need "
                  "for tracking the first non-empty list on lookups.");
    ASSUME(allocated > 0);
    if (use_all_buckets_for_few_object_spans) {
      if (allocated <= kNumLists) {
        return kNumLists - allocated;
      }
      return 0;
    }
    // Depending on the number of kNumLists and the number of objects
    // per span, we may have to clamp multiple buckets in index 0. It should be
    // ok to do that because it is less beneficial to differentiate between
    // spans that have 128 vs 256 allocated objects, compared to those that
    // have 16 vs 32 allocated objects.
    //
    // Consider objects_per_span = 1024 and kNumLists = 8. The following
    // examples show spans with allocated objects in the range [a, b) mapped to
    // bucket idx using a notation [a, b) -> idx.
    // [1, 2) -> 7, [2, 4) -> 6, [4, 8) -> 5, [8, 16) -> 4, [16, 32) -> 3, [32,
    // 64) -> 2, [64, 128) -> 1, [128, 1024) -> 0.
    ASSUME(bitwidth > 0);
    const uint8_t offset = std::min<size_t>(bitwidth, kNumLists);
    const uint8_t bucket = kNumLists - offset;
    ASSUME(bucket < kNumLists);
    return bucket;
  }

  // Looks up the occupancy tier of the hugepage `span` resides on.  Returns 0
  // for spans covering whole hugepages.  Reads the page map and the hugepage's
  // tracker, so callers must not hold the central freelist lock.
  template <typename Forwarder>
  [[nodiscard]] static uint8_t LookupHugepageOccupancyTier(
      const Span* absl_nonnull span, Length pages_per_span,
      Forwarder& forwarder) {
    // A span covering whole hugepages is their only occupant.
    if (ABSL_PREDICT_FALSE(pages_per_span >= kPagesPerHugePage)) {
      return 0;
    }
    const Length used_pages = forwarder.HugepageUsedPages(span->first_page());
    // The hugepage holds at least `span`.
    TC_ASSERT_GE(used_pages, pages_per_span);
    return HugepageOccupancyTierFor(used_pages);
  }

  // Returns the span tier in [0, kSpanTiers) of a span with `allocated` objects
  // (`bitwidth` is absl::bit_width(allocated)).
  [[nodiscard]] static uint8_t SpanTierFor(
      uint16_t allocated, uint8_t bitwidth,
      bool use_all_buckets_for_few_object_spans) {
    const uint8_t bucket = SpanUtilBucketFor(
        allocated, bitwidth, use_all_buckets_for_few_object_spans);
    TC_ASSERT_LT(bucket, kNumLists);
    return kSpanTierForBucket[bucket];
  }

  // Returns the hugepage occupancy tier of a span on list `index` with
  // `allocated` objects (`index = hugepage_occupancy_tier + span_tier`, so
  // `hugepage_occupancy_tier = index - span_tier`).
  [[nodiscard]] static uint8_t HugepageOccupancyTierFromIndex(
      uint8_t index, uint16_t allocated, uint8_t bitwidth,
      bool use_all_buckets_for_few_object_spans) {
    const uint8_t span_tier =
        SpanTierFor(allocated, bitwidth, use_all_buckets_for_few_object_spans);
    TC_ASSERT_GE(index, span_tier);
    return index - span_tier;
  }

 private:
  // Span tier of each bucket.  The least utilized bucket (one allocated object)
  // keeps its own span tier: those spans are the most likely to become free,
  // and allocating from them leaves more partially used spans behind.
  static constexpr std::array<uint8_t, kNumLists> kSpanTierForBucket = {
      0, 0, 0, 1, 1, 2, 2, 3};
  static constexpr size_t kSpanTiers = kSpanTierForBucket[kNumLists - 1] + 1;
  static_assert(kSpanTierForBucket[0] == 0);
  // hugepage_occupancy_tier + span_tier spans [0, kNumLists): the hugepage
  // occupancy tiers take the lists that the span tiers leave over.
  static constexpr size_t kHugepageOccupancyTiers = kNumLists - kSpanTiers + 1;
  static_assert(kHugepageOccupancyTiers == 5);

  // Minimum number of used pages for each hugepage occupancy tier but the last:
  //   tier 0: 100% allocated
  //   tier 1: >= 90%
  //   tier 2: >= 80%
  //   tier 3: >= 60%
  //   tier 4: < 60%
  static constexpr std::array<Length, kHugepageOccupancyTiers - 1>
      kHugepageOccupancyTierMinUsedPages = {
          kPagesPerHugePage,
          Length((kPagesPerHugePage.raw_num() * 9 + 9) / 10),
          Length((kPagesPerHugePage.raw_num() * 8 + 9) / 10),
          Length((kPagesPerHugePage.raw_num() * 6 + 9) / 10),
  };

  // Returns the hugepage occupancy tier in [0, kHugepageOccupancyTiers) of a
  // hugepage with `used_pages` pages allocated.
  [[nodiscard]] static constexpr size_t HugepageOccupancyTierFor(
      Length used_pages) {
    for (size_t tier = 0; tier < kHugepageOccupancyTiers - 1; ++tier) {
      if (used_pages >= kHugepageOccupancyTierMinUsedPages[tier]) {
        return tier;
      }
    }
    return kHugepageOccupancyTiers - 1;
  }
};

// Specifies the number of buckets in the histogram that tracks the number of
// spans used to fill a batch.
static constexpr size_t kSpansUsedStatBuckets =
    absl::bit_width(kMaxObjectsToMove);

// Data kept per size-class in central cache.
template <typename ForwarderT>
class CentralFreeList {
 public:
  using Forwarder = ForwarderT;

  static constexpr size_t kSameSpanBucketCapacity =
      absl::bit_width(kMaxObjectsToMove);
  // num_same_spans_ is indexed by absl::bit_width(same_span) for same_span in
  // [0, kMaxObjectsToMove - 1], which fits only when kMaxObjectsToMove is a
  // power of two.
  static_assert(absl::has_single_bit(kMaxObjectsToMove));

  constexpr CentralFreeList()
      : lock_(absl::base_internal::SCHEDULE_KERNEL_ONLY),
        size_class_(0),
        object_size_(0),
        objects_per_span_(0),
        pages_per_span_(0),
        nonempty_(),
        use_all_buckets_for_few_object_spans_(false),
        cfl_hugepage_occupancy_prioritization_(
            CflHugepageOccupancyPrioritization::kDisabled) {}

  CentralFreeList(const CentralFreeList&) = delete;
  CentralFreeList& operator=(const CentralFreeList&) = delete;

  void Init(
      size_t size_class,
      CflHugepageOccupancyPrioritization cfl_hugepage_occupancy_prioritization)
      ABSL_LOCKS_EXCLUDED(lock_);

  // These methods all do internal locking.

  // Insert batch into the central freelist.
  // REQUIRES: batch.size() > 0 && batch.size() <= kMaxObjectsToMove.
  void InsertRange(absl::Span<void* absl_nonnull> batch)
      ABSL_LOCKS_EXCLUDED(lock_);

  // Fill a prefix of batch[0..N-1] with up to N elements removed from central
  // freelist.  Return the number of elements removed.
  [[nodiscard]] int RemoveRange(absl::Span<void*> batch)
      ABSL_LOCKS_EXCLUDED(lock_);

  // Returns the number of free objects in cache.
  [[nodiscard]] size_t length() const {
    return static_cast<size_t>(counter_.value());
  }

  // Scans up to `max_spans` stranded bitmap spans in the tail priority list and
  // releases completely free hardware pages to the OS via MADV_DONTNEED,
  // stopping once `max_bytes` have been released.
  // Returns the number of bytes successfully released to the OS.
  [[nodiscard]] size_t SubreleaseStrandedSpans(
      size_t max_spans, size_t max_bytes = std::numeric_limits<size_t>::max())
      ABSL_LOCKS_EXCLUDED(lock_);

  // Cumulative bytes released to the OS via sub-span subrelease.
  [[nodiscard]] size_t SubspanUnmappedBytes() const {
    return static_cast<size_t>(subspan_unmapped_bytes_.value());
  }

  // Returns the memory overhead (internal fragmentation) attributable
  // to the freelist.  This is memory lost when the size of elements
  // in a freelist doesn't exactly divide the page-size (an 8192-byte
  // page full of 5-byte objects would have 2 bytes memory overhead).
  [[nodiscard]] size_t OverheadBytes() const;

  // Returns number of live spans currently in the nonempty_[n] list.
  // REQUIRES: n >= 0 && n < SpanPriority::kNumLists.
  [[nodiscard]] size_t NumSpansInList(int n) ABSL_LOCKS_EXCLUDED(lock_);
  [[nodiscard]] SpanStats GetSpanStats() const;

  // Reports span utilization, and number of spans
  // used to fill a batch.
  void PrintSpanUtilStats(Printer& out);
  void PrintNumSpansUsed(Printer& out);
  void PrintSameSpanStats(Printer& out);
  void PrintSpanUtilStatsInPbtxt(PbtxtRegion& region);
  void PrintSameSpanStatsInPbtxt(PbtxtRegion& region);
  void PrintNumSpansUsedInPbtxt(PbtxtRegion& region);

  // Get number of spans in the histogram bucket. We record spans in the
  // histogram indexed by absl::bit_width(allocated). So, instead of using the
  // absolute number of allocated objects, it uses absl::bit_width(allocated),
  // passed as <bitwidth>, to index and return the number of spans in the
  // histogram.
  [[nodiscard]] size_t NumSpansWith(uint16_t bitwidth) const;

  [[nodiscard]] Forwarder& forwarder() { return forwarder_; }

  [[nodiscard]] size_t objects_per_span() const { return objects_per_span_; }

 private:
  friend class CentralFreeListTestPeer;

  // Release a batch of objects to a span on a hugepage of occupancy tier
  // `hugepage_occupancy_tier`, see SpanPriority::LookupHugepageOccupancyTier().
  //
  // Returns object's span if it become completely free.
  template <typename T>
  [[nodiscard]] Span* absl_nullable ReleaseToSpans(
      absl::Span<T> batch, Span* absl_nonnull span,
      uint8_t hugepage_occupancy_tier, size_t object_size,
      uint32_t objects_per_span, Span::BitmapMode bitmap_mode)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(lock_);

  // Populate cache by fetching from the page heap.
  // May temporarily release lock_.
  // Fill a prefix of batch[0..N-1] with up to N elements removed from central
  // freelist. Returns the number of elements removed.
  [[nodiscard]] int Populate(absl::Span<void*> batch)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(lock_);

  // Allocate a span from the forwarder.
  [[nodiscard]] Span* AllocateSpan();

  // Deallocate spans to the forwarder.
  void DeallocateSpans(absl::Span<Span* absl_nonnull> spans);

  // Parses nonempty_ and returns span from the
  // list with the lowest possible index. Returns the span if one exists in the
  // lists. Else, returns nullptr.
  [[nodiscard]] auto FirstNonEmptySpan() ABSL_EXCLUSIVE_LOCKS_REQUIRED(lock_);

  // Returns the index into nonempty_ for a span with `allocated` objects
  // (`bitwidth` is absl::bit_width(allocated)) on a hugepage of occupancy tier
  // `hugepage_occupancy_tier`.  The index is
  // hugepage_occupancy_tier + span_tier (or the utilization bucket without
  // hugepage occupancy prioritization), see SpanPriority.
  [[nodiscard]] uint8_t IndexFor(uint8_t hugepage_occupancy_tier,
                                 uint16_t allocated, uint8_t bitwidth) const {
    if (cfl_hugepage_occupancy_prioritization_ ==
        CflHugepageOccupancyPrioritization::kDisabled) {
      TC_ASSERT_EQ(hugepage_occupancy_tier, 0);
      return SpanPriority::SpanUtilBucketFor(
          allocated, bitwidth, use_all_buckets_for_few_object_spans_);
    }
    const uint8_t index =
        hugepage_occupancy_tier +
        SpanPriority::SpanTierFor(allocated, bitwidth,
                                  use_all_buckets_for_few_object_spans_);
    ASSUME(index < SpanPriority::kNumLists);
    return index;
  }

  // Records span utilization in objects_to_span_ map. Instead of using the
  // absolute number of allocated objects, it uses absl::bit_width(allocated),
  // passed as <bitwidth>, to index this map.
  //
  // If increase is set to true, includes the span by incrementing the count
  // in the map. Otherwise, removes the span by decrementing the count in
  // the map.
  void RecordSpanUtil(uint8_t bitwidth, bool increase)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(lock_) {
    TC_ASSERT_GT(bitwidth, 0);
    // Updates to objects_to_span_ are guarded by lock_, so writes may be
    // performed using LossyAdd.
    objects_to_spans_[bitwidth - 1].LossyAdd(increase ? 1 : -1);
  }

  // This lock protects all the mutable data members.
  absl::base_internal::SpinLock lock_;

  size_t size_class_;  // My size class (immutable after Init())
  size_t object_size_;
  uint32_t objects_per_span_;
  // Size reciprocal is used to replace division with multiplication when
  // computing object indices in the Span bitmap.
  uint32_t size_reciprocal_ = 0;
  Span::BitmapMode bitmap_mode_ = Span::BitmapMode::kDisabled;
  Length pages_per_span_;

  [[nodiscard]] size_t num_spans() const {
    size_t requested = num_spans_requested_.value();
    size_t returned = num_spans_returned_.value();
    if (requested < returned) return 0;
    return (requested - returned);
  }

  void RecordSpanAllocated() ABSL_EXCLUSIVE_LOCKS_REQUIRED(lock_) {
    counter_.LossyAdd(objects_per_span_);
    num_spans_requested_.LossyAdd(1);
  }

  void RecordMultiSpansDeallocated(size_t num_spans_returned)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(lock_) {
    counter_.LossyAdd(-num_spans_returned * objects_per_span_);
    num_spans_returned_.LossyAdd(num_spans_returned);
  }

  void UpdateObjectCounts(int num) ABSL_EXCLUSIVE_LOCKS_REQUIRED(lock_) {
    counter_.LossyAdd(num);
  }

  // Tracks the number of spans used to fill a batch in RemoveRange
  StatsCounters<kSpansUsedStatBuckets> span_allocations_tracker_;

  // The followings are kept as a StatsCounter so that they can read without
  // acquiring a lock. Updates to these variables are guarded by lock_
  // so writes are performed using LossyAdd for speed, the lock still
  // guarantees accuracy.

  // Records histogram of how many consecutive objects fell on the same span for
  // batches.
  //
  // Index in this array corresponds to absl::bit_width(same_span), yielding
  // 8 buckets total because same_span has range [0, 127] (assuming
  // kMaxObjectsToMove is 128).
  //
  // TODO(b/527641380): Delete this after wrapping up optimizations.
  StatsCounter num_same_spans_[kSameSpanBucketCapacity];

  // Num free objects in cache entry
  StatsCounter counter_;

  StatsCounter num_spans_requested_;
  StatsCounter num_spans_returned_;
  StatsCounter subspan_unmapped_bytes_;

  // Records histogram of span utilization.
  //
  // Each bucket in the histogram records number of live spans with
  // corresponding number of allocated objects. Instead of using the absolute
  // value of number of allocated objects, we use absl::bit_width(allocated) to
  // index this map. A bucket in the histogram corresponds to power-of-two
  // number of objects. That is, bucket N tracks number of spans with allocated
  // objects < 2^(N+1). For instance, objects_to_spans_ map tracks number of
  // spans with allocated objects in the range [a,b), indexed as: [1,2) in
  // objects_to_spans_[0], [2,4) in objects_to_spans_[1], [4, 8) in
  // objects_to_spans_[2] and so on. We can query the objects_to_spans_ map
  // using NumSpansWith(bitwidth) to obtain the number of spans associated
  // with the corresponding bucket in the histogram.
  //
  // As the actual value of objects_per_span_ is not known at compile time, we
  // use maximum value that it can be to initialize this hashmap, and
  // kSpanUtilBucketCapacity determines this value. We also check during Init
  // that absl::bit_width(objects_per_span_) is indeed less than or equal to
  // kSpanUtilBucketCapacity.
  //
  // We disable collection of histogram stats for TCMalloc small-but-slow due to
  // performance issues. See b/227362263.
  static constexpr size_t kSpanUtilBucketCapacity = 16;
  StatsCounter objects_to_spans_[kSpanUtilBucketCapacity];

  // Non-empty spans, prioritized by span utilization and optionally hugepage
  // occupancy; see SpanPriority.
  HintedTrackerLists<Span, SpanPriority::kNumLists> nonempty_
      ABSL_GUARDED_BY(lock_);

  bool use_all_buckets_for_few_object_spans_;

  CflHugepageOccupancyPrioritization cfl_hugepage_occupancy_prioritization_;

  ABSL_ATTRIBUTE_NO_UNIQUE_ADDRESS Forwarder forwarder_;
};

// Like a constructor and hence we disable thread safety analysis.
template <class Forwarder>
inline void CentralFreeList<Forwarder>::Init(
    size_t size_class,
    CflHugepageOccupancyPrioritization cfl_hugepage_occupancy_prioritization)
    ABSL_NO_THREAD_SAFETY_ANALYSIS {
  TC_CHECK_EQ(size_class_, 0);
  size_class_ = size_class;
  object_size_ = forwarder_.class_to_size(size_class);
  if (object_size_ == 0) {
    return;
  }
  pages_per_span_ = forwarder_.class_to_pages(size_class);
  // Use the bitmap-based freelist for small objects unless disabled by the
  // environment variable or the ablation experiment.
  const char* disable_env =
      thread_safe_getenv("TCMALLOC_DISABLE_SONIC_SPAN_BITMAP");

  const bool disabled_by_env = disable_env != nullptr && disable_env[0] != '\0';
  const bool disabled_by_exp =
      IsExperimentActive(Experiment::TCMALLOC_SONIC_SPAN_BITMAP_ABLATION);

  const bool use_bitmap_for_small = !(disabled_by_env || disabled_by_exp);
  const auto [objects_per_span, bitmap_mode] =
      Span::CalcBitmapInfo(use_bitmap_for_small, pages_per_span_, object_size_);
  objects_per_span_ = objects_per_span;
  bitmap_mode_ = bitmap_mode;
  size_reciprocal_ = CalcReciprocal(object_size_);
  use_all_buckets_for_few_object_spans_ =
      objects_per_span_ <= 2 * SpanPriority::kNumLists;

  TC_ASSERT_LE(absl::bit_width(objects_per_span_), kSpanUtilBucketCapacity);
  cfl_hugepage_occupancy_prioritization_ =
      cfl_hugepage_occupancy_prioritization;
}

template <class Forwarder>
template <typename T>
inline Span* CentralFreeList<Forwarder>::ReleaseToSpans(
    absl::Span<T> batch, Span* span, uint8_t hugepage_occupancy_tier,
    size_t object_size, uint32_t objects_per_span,
    Span::BitmapMode bitmap_mode) {
  const bool was_empty = span->FreelistEmpty(objects_per_span);
  const uint8_t prev_index = span->nonempty_index();
  const uint16_t prev_allocated = span->Allocated();
  const uint8_t prev_bitwidth =
      absl::bit_width(static_cast<unsigned>(prev_allocated));
  if (ABSL_PREDICT_FALSE(
          !span->FreelistPushBatch(batch, object_size, bitmap_mode))) {
    // Update the histogram as the span is full and will be removed from the
    // nonempty_ list.
    RecordSpanUtil(prev_bitwidth, /*increase=*/false);
    if (ABSL_PREDICT_TRUE(!was_empty)) {
      nonempty_.Remove(span, prev_index);
    }
    return span;
  }
  if (ABSL_PREDICT_FALSE(span->subspan_purged())) {
    span->set_subspan_purged(false);
  }
  // As the objects are being added to the span, its utilization might change.
  // We remove the stale utilization from the histogram and add the new
  // utilization to the histogram after we release objects to the span.
  uint16_t cur_allocated = prev_allocated - batch.size();
  TC_ASSERT_EQ(cur_allocated, span->Allocated());
  const uint8_t cur_bitwidth =
      absl::bit_width(static_cast<unsigned>(cur_allocated));
  if (cur_bitwidth != prev_bitwidth) {
    RecordSpanUtil(prev_bitwidth, /*increase=*/false);
    RecordSpanUtil(cur_bitwidth, /*increase=*/true);
  }
  // If span allocation changes so that it moved to a different nonempty_ list,
  // we remove it from the previous list and add it to the desired list indexed
  // by cur_index.  The span takes the hugepage occupancy tier that InsertRange
  // looked up.
  //
  // Unlike the allocation paths, which prepend, we append here: a span that
  // just had objects returned to it goes to the back of its list, so it is
  // deprioritized for allocation and has a chance to drain.
  const uint8_t cur_index =
      IndexFor(hugepage_occupancy_tier, cur_allocated, cur_bitwidth);
  if (ABSL_PREDICT_FALSE(was_empty)) {
    nonempty_.Add(span, cur_index, /*prepend=*/false);
    span->set_nonempty_index(cur_index);
  } else if (ABSL_PREDICT_FALSE(cur_index != prev_index)) {
    nonempty_.Move(span, prev_index, cur_index, /*prepend=*/false);
    span->set_nonempty_index(cur_index);
  }
  return nullptr;
}

template <class Forwarder>
inline auto CentralFreeList<Forwarder>::FirstNonEmptySpan() {
  // Scan nonempty_ lists in the range [0, SpanPriority::kNumLists) and return
  // the span from a non-empty list if one exists. If all the lists are empty,
  // return nullptr.
  return nonempty_.PeekLeast(0);
}

template <class Forwarder>
inline size_t CentralFreeList<Forwarder>::NumSpansInList(int n) {
  ASSUME(n >= 0);
  ASSUME(n < SpanPriority::kNumLists);
  CentralFreeListLockHolder h(lock_);
  return nonempty_.SizeOfList(n);
}

template <class Forwarder>
inline void CentralFreeList<Forwarder>::InsertRange(absl::Span<void*> batch) {
  TC_CHECK(!batch.empty());
  TC_CHECK_LE(batch.size(), kMaxObjectsToMove);

  forwarder_.InvokeInsertRangeHook(size_class_, batch);

  Span* spans[kMaxObjectsToMove];
  // First, map objects to spans and prefetch spans outside of our mutex
  // (to reduce critical section size and cache misses).
  forwarder_.MapObjectsToSpans(batch, spans, size_class_);

  if (ABSL_PREDICT_FALSE(objects_per_span_ == 1)) {
    // If there is only 1 object per span, skip CentralFreeList entirely.
    DeallocateSpans({spans, batch.size()});
    return;
  }

  // Use local copy of variables to ensure that they are not reloaded.
  const size_t object_size = object_size_;
  const uint32_t size_reciprocal = size_reciprocal_;
  const uint32_t objects_per_span = objects_per_span_;
  const Span::BitmapMode bitmap_mode = bitmap_mode_;
  Span::ObjIdx idx[kMaxObjectsToMove];
  Span::ObjectsToIdx(batch, spans, object_size, size_reciprocal, idx,
                     bitmap_mode);
  int runs = 0;

  // With hugepage occupancy prioritization, look up the occupancy tier of each
  // span's hugepage outside of our mutex.  Only the first object of each run
  // on the same span needs one, matching the runs released below.
  const bool use_hugepage_occupancy_tiers =
      cfl_hugepage_occupancy_prioritization_ ==
      CflHugepageOccupancyPrioritization::kEnabled;
  uint8_t hugepage_occupancy_tiers[kMaxObjectsToMove];
  if (use_hugepage_occupancy_tiers) {
    for (int i = 0; i < batch.size(); ++i) {
      if (i == 0 || spans[i] != spans[i - 1]) {
        hugepage_occupancy_tiers[i] = SpanPriority::LookupHugepageOccupancyTier(
            spans[i], pages_per_span_, forwarder_);
      }
    }
  }

  // Safe to store free spans into freed up space in span array.
  Span** free_spans = spans;
  int free_count = 0;

  // Then, release all individual objects into spans under our mutex
  // and collect spans that become completely free.
  {
    CentralFreeListLockHolder h(lock_);
    for (int i = 0; i < batch.size();) {
      int j = i + 1;
      while (j < batch.size() && spans[j] == spans[i]) {
        ++j;
      }
      const size_t step = j - i;
      const absl::Span<Span::ObjIdx> b{&idx[i], step};
      ++runs;

      Span* span = ReleaseToSpans(
          b, spans[i],
          use_hugepage_occupancy_tiers ? hugepage_occupancy_tiers[i] : 0,
          object_size, objects_per_span, bitmap_mode);
      if (ABSL_PREDICT_FALSE(span)) {
        free_spans[free_count] = span;
        free_count++;
      }
      i += step;
    }

#ifdef TCMALLOC_INTERNAL_LEGACY_LOCKING2
    const int same_span = batch.size() - runs;
    TC_ASSERT_GE(same_span, 0);
    num_same_spans_[absl::bit_width(static_cast<unsigned int>(same_span))]
        .LossyAdd(1);

    RecordMultiSpansDeallocated(free_count);
    UpdateObjectCounts(batch.size());
  }
#else
    if (ABSL_PREDICT_FALSE(free_count > 0)) {
      RecordMultiSpansDeallocated(free_count);
    }
    UpdateObjectCounts(batch.size());
  }

  const int same_span = batch.size() - runs;
  TC_ASSERT_GE(same_span, 0);
  num_same_spans_[absl::bit_width(static_cast<unsigned int>(same_span))]
      .LossyAdd(1);
#endif

  // Then, release all free spans into page heap under its mutex.
  if (ABSL_PREDICT_FALSE(free_count)) {
    DeallocateSpans(absl::MakeSpan(free_spans, free_count));
  }
}

template <class Forwarder>
void CentralFreeList<Forwarder>::DeallocateSpans(absl::Span<Span*> spans) {
  return forwarder_.DeallocateSpans(objects_per_span_, pages_per_span_, spans);
}

template <class Forwarder>
inline int CentralFreeList<Forwarder>::RemoveRange(absl::Span<void*> batch) {
  TC_ASSERT(!batch.empty());

  int result = 0;

  if (ABSL_PREDICT_FALSE(objects_per_span_ == 1)) {
    // If there is only 1 object per span, skip CentralFreeList entirely.
    Span* span = AllocateSpan();
    if (ABSL_PREDICT_TRUE(span != nullptr)) {
      batch[0] = span->start_address();
      result = 1;
    }
  } else {
    // Use local copy of variable to ensure that it is not reloaded.
    size_t object_size = object_size_;
    size_t num_spans = 0;
    size_t objects_per_span = objects_per_span_;
    Span::BitmapMode bitmap_mode = bitmap_mode_;

    {
      CentralFreeListLockHolder h(lock_);

      do {
        num_spans++;
        auto [span, prev_index] = FirstNonEmptySpan();
        if (ABSL_PREDICT_FALSE(!span)) {
          result += Populate(batch.subspan(result));
          break;
        }

        const uint16_t prev_allocated = span->Allocated();
        ASSUME(prev_allocated > 0);
        const uint8_t prev_bitwidth =
            absl::bit_width(static_cast<unsigned>(prev_allocated));
        TC_ASSERT_EQ(prev_index, span->nonempty_index());

        // Pass pointer + count directly to avoid absl::Span::subspan's
        // defensive length clamping (std::min) on this hot drain path.  See
        // b/538576012.
        const size_t size = batch.size();
        const int here = span->FreelistPopBatch(
            absl::MakeSpan(batch.data() + result, size - result), object_size,
            objects_per_span, bitmap_mode);
        ASSUME(here > 0 && "Failed to make progress.  Freelist corrupted?");
        // As the objects are being popped from the span, its utilization might
        // change. So, we remove the stale utilization from the histogram here
        // and add it again once we pop the objects.
        const uint16_t cur_allocated = prev_allocated + here;
        TC_ASSERT_EQ(cur_allocated, span->Allocated());
        const uint8_t cur_bitwidth =
            absl::bit_width(static_cast<unsigned>(cur_allocated));
        if (cur_bitwidth != prev_bitwidth) {
          RecordSpanUtil(prev_bitwidth, /*increase=*/false);
          RecordSpanUtil(cur_bitwidth, /*increase=*/true);
        }
        const bool is_empty = cur_allocated == objects_per_span;
        TC_ASSERT_EQ(is_empty, span->FreelistEmpty(objects_per_span));
        if (ABSL_PREDICT_FALSE(is_empty)) {
          nonempty_.Remove(span, prev_index);
        } else {
          // The span keeps the hugepage occupancy tier it is filed under:
          // InsertRange and Populate refresh it, outside of lock_.  If the
          // span's index changed, move it to the list indexed by cur_index.
          uint8_t hugepage_occupancy_tier = 0;
          if (cfl_hugepage_occupancy_prioritization_ ==
              CflHugepageOccupancyPrioritization::kEnabled) {
            hugepage_occupancy_tier =
                SpanPriority::HugepageOccupancyTierFromIndex(
                    prev_index, prev_allocated, prev_bitwidth,
                    use_all_buckets_for_few_object_spans_);
          }
          const uint8_t cur_index =
              IndexFor(hugepage_occupancy_tier, cur_allocated, cur_bitwidth);
          if (ABSL_PREDICT_FALSE(cur_index != prev_index)) {
            nonempty_.Move(span, prev_index, cur_index, /*prepend=*/true);
            span->set_nonempty_index(cur_index);
          }
        }
        result += here;
      } while (result < batch.size());

      TC_ASSERT_GT(num_spans, 0);
      TC_ASSERT_LE(batch.size(), kMaxObjectsToMove);
      TC_ASSERT_LE(num_spans, kMaxObjectsToMove);
#ifdef TCMALLOC_INTERNAL_LEGACY_LOCKING2
      span_allocations_tracker_[absl::bit_width(num_spans) - 1].LossyAdd(1);
      UpdateObjectCounts(-result);
    }
#else
      UpdateObjectCounts(-result);
    }
    span_allocations_tracker_[absl::bit_width(num_spans) - 1].LossyAdd(1);
#endif
  }

  // Use ASSUME to elide the bounds check in subspan, per b/538576012#comment3.
  //
  // TODO(b/538576012): Use a recommended API for this.
  size_t size = batch.size();
  ASSUME(result <= size);
  forwarder_.InvokeRemoveRangeHook(size_class_, batch.subspan(0, result));
  return result;
}

// Fetch memory from the system and add to the central cache freelist.
template <class Forwarder>
inline int CentralFreeList<Forwarder>::Populate(absl::Span<void*> batch) {
  // Release central list lock while operating on pageheap
  // Note, this could result in multiple calls to populate each allocating
  // a new span and the pushing those partially full spans onto nonempty.
  lock_.unlock();

  Span* span = AllocateSpan();
  if (ABSL_PREDICT_FALSE(span == nullptr)) {
    lock_.lock();
    return 0;
  }

  const int result =
      span->BuildFreelist(object_size_, objects_per_span_, batch, bitmap_mode_);
  TC_ASSERT_GT(result, 0);
  // This is a cheaper check than using FreelistEmpty().
  bool span_empty = result == objects_per_span_;

  const uint16_t allocated = result;
  TC_ASSERT_EQ(allocated, span->Allocated());
  const uint8_t bitwidth = absl::bit_width(static_cast<uint32_t>(allocated));
  uint8_t index = 0;
  if (!span_empty) {
    // May look up the hugepage occupancy; lock_ is not held here.
    uint8_t hugepage_occupancy_tier = 0;
    if (cfl_hugepage_occupancy_prioritization_ ==
        CflHugepageOccupancyPrioritization::kEnabled) {
      hugepage_occupancy_tier = SpanPriority::LookupHugepageOccupancyTier(
          span, pages_per_span_, forwarder_);
    }
    index = IndexFor(hugepage_occupancy_tier, allocated, bitwidth);
    span->set_nonempty_index(index);
  }

  lock_.lock();

  // Update the histogram once we populate the span.
  RecordSpanUtil(bitwidth, /*increase=*/true);
  if (!span_empty) {
    nonempty_.Add(span, index, /*prepend=*/true);
  }
  RecordSpanAllocated();
  return result;
}

template <class Forwarder>
Span* CentralFreeList<Forwarder>::AllocateSpan() {
  Span* span =
      forwarder_.AllocateSpan(size_class_, objects_per_span_, pages_per_span_);
  if (ABSL_PREDICT_FALSE(span == nullptr)) {
    TC_LOG("tcmalloc: allocation failed %v", pages_per_span_);
  }
  return span;
}

template <class Forwarder>
inline size_t CentralFreeList<Forwarder>::SubreleaseStrandedSpans(
    size_t max_spans, size_t max_bytes) {
  if (max_spans == 0 || max_bytes == 0 || objects_per_span_ <= 1 ||
      bitmap_mode_ == Span::BitmapMode::kDisabled) {
    return 0;
  }

  const size_t hw_page_size = forwarder_.HardwarePageSize();
  // Span start addresses are only guaranteed to be kPageSize-aligned; avoid
  // unaligned MADV_DONTNEED on hosts where the hardware page exceeds kPageSize.
  if (kPageSize < hw_page_size) {
    return 0;
  }
  const size_t object_size = object_size_;
  const uint32_t objects_per_span = objects_per_span_;
  const Span::BitmapMode bitmap_mode = bitmap_mode_;
  const size_t usable_bytes = Span::UsableSubspanBytes(
      pages_per_span_, objects_per_span, bitmap_mode, hw_page_size);
  if (usable_bytes == 0) {
    return 0;
  }
  const size_t num_hw_pages = usable_bytes / hw_page_size;
  TC_ASSERT_GT(num_hw_pages, 0);

  constexpr size_t kTailList = SpanPriority::kNumLists - 1;
  constexpr size_t kMaxSubreleaseRuns = 16;
  constexpr size_t kMaxIneligibleCache = 64;
  constexpr size_t kMaxFailedCache = 64;

  struct SubspanRun {
    size_t byte_start;
    size_t byte_len;
    size_t first_obj;
    size_t last_obj;
  };

  const bool is_cold = IsColdSizeClass(size_class_);
  const size_t max_inspect = max_spans * 4;
  size_t inspected = 0;
  size_t total_released_bytes = 0;
  std::array<HugePage, kMaxIneligibleCache> ineligible_hps;
  size_t num_ineligible_hps = 0;
  std::array<const Span*, kMaxFailedCache> failed_spans;
  size_t num_failed_spans = 0;

  auto is_known_ineligible = [&](HugePage hp) {
    for (size_t i = 0; i < num_ineligible_hps; ++i) {
      if (ineligible_hps[i] == hp) {
        return true;
      }
    }
    return false;
  };

  auto is_known_failed = [&](const Span* s) {
    for (size_t i = 0; i < num_failed_spans; ++i) {
      if (failed_spans[i] == s) {
        return true;
      }
    }
    return false;
  };

  for (size_t processed = 0; processed < max_spans && inspected < max_inspect &&
                             total_released_bytes < max_bytes;
       ++processed) {
    Span* span = nullptr;
    PageId first_page{0};
    std::array<SubspanRun, kMaxSubreleaseRuns> runs;
    size_t num_runs = 0;
    size_t total_reserved = 0;

    {
      CentralFreeListLockHolder h(lock_);
      Span* first_rotated = nullptr;
      while (!nonempty_[kTailList].empty() && inspected < max_inspect) {
        Span* s = nonempty_[kTailList].first();
        if (s == first_rotated) {
          break;
        }
        ++inspected;
        if (s->subspan_purged() || is_known_failed(s) ||
            is_known_ineligible(HugePageContaining(s->first_page()))) {
          if (first_rotated == nullptr) {
            first_rotated = s;
          }
          nonempty_.MoveToBack(s, kTailList);
          continue;
        }

        // Scan hardware pages in [0, num_hw_pages) for maximal contiguous runs
        // whose overlapping objects are all currently free in the bitmap.
        num_runs = 0;
        total_reserved = 0;
        size_t p = 0;
        while (p < num_hw_pages && num_runs < kMaxSubreleaseRuns) {
          const size_t page_start = p * hw_page_size;
          const size_t page_end = page_start + hw_page_size;
          const size_t p_first = page_start / object_size;
          const size_t p_last = std::min<size_t>(
              objects_per_span, (page_end + object_size - 1) / object_size);
          const bool page_free =
              (p_first >= p_last) ||
              s->IsDynamicBitmapRangeAllFree(p_first, p_last, bitmap_mode);
          if (!page_free) {
            ++p;
            continue;
          }
          const size_t run_start_p = p;
          ++p;
          while (p < num_hw_pages) {
            const size_t next_start = p * hw_page_size;
            const size_t next_end = next_start + hw_page_size;
            const size_t n_first = next_start / object_size;
            const size_t n_last = std::min<size_t>(
                objects_per_span, (next_end + object_size - 1) / object_size);
            const bool next_free =
                (n_first >= n_last) ||
                s->IsDynamicBitmapRangeAllFree(n_first, n_last, bitmap_mode);
            if (!next_free) {
              break;
            }
            ++p;
          }
          const size_t r_byte_start = run_start_p * hw_page_size;
          const size_t r_byte_end = p * hw_page_size;
          const size_t r_first = r_byte_start / object_size;
          const size_t r_last = std::min<size_t>(
              objects_per_span, (r_byte_end + object_size - 1) / object_size);
          TC_ASSERT(num_runs == 0 || runs[num_runs - 1].last_obj <= r_first);
          runs[num_runs++] = {r_byte_start, r_byte_end - r_byte_start, r_first,
                              r_last};
          if (r_first < r_last) {
            total_reserved += r_last - r_first;
          }
        }

        // We must reserve at least 1 free object to pin the span alive while
        // lock_ is dropped. If no eligible free hardware page covers any object
        // slot, mark this span purged until another object is released to it.
        if (total_reserved == 0) {
          s->set_subspan_purged(true);
          if (first_rotated == nullptr) {
            first_rotated = s;
          }
          nonempty_.MoveToBack(s, kTailList);
          continue;
        }

        // Reserve all objects overlapping the free hardware-page runs before
        // dropping lock_ so RemoveRange cannot allocate them and InsertRange
        // cannot deallocate the span while MADV_DONTNEED is in flight.
        const uint8_t prev_index = s->nonempty_index();
        TC_ASSERT_EQ(prev_index, kTailList);
        const uint16_t prev_allocated = s->Allocated();
        TC_ASSERT_GT(prev_allocated, 0);
        const uint8_t prev_bitwidth =
            absl::bit_width(static_cast<unsigned>(prev_allocated));

        for (size_t r = 0; r < num_runs; ++r) {
          if (runs[r].first_obj < runs[r].last_obj) {
            s->ReserveDynamicBitmapRange(runs[r].first_obj, runs[r].last_obj,
                                         bitmap_mode);
          }
        }
        // Mark purged prior to dropping lock_: any concurrent ReleaseToSpans
        // during the unlocked window will clear this bit so newly freed pages
        // are inspected on a subsequent sweep.
        s->set_subspan_purged(true);

        const uint16_t mid_allocated = prev_allocated + total_reserved;
        TC_ASSERT_EQ(mid_allocated, s->Allocated());
        const uint8_t mid_bitwidth =
            absl::bit_width(static_cast<unsigned>(mid_allocated));
        if (mid_bitwidth != prev_bitwidth) {
          RecordSpanUtil(prev_bitwidth, /*increase=*/false);
          RecordSpanUtil(mid_bitwidth, /*increase=*/true);
        }
        if (mid_allocated == objects_per_span) {
          nonempty_.Remove(s, prev_index);
        } else {
          uint8_t hugepage_occupancy_tier = 0;
          if (cfl_hugepage_occupancy_prioritization_ ==
              CflHugepageOccupancyPrioritization::kEnabled) {
            hugepage_occupancy_tier =
                SpanPriority::HugepageOccupancyTierFromIndex(
                    prev_index, prev_allocated, prev_bitwidth,
                    use_all_buckets_for_few_object_spans_);
          }
          const uint8_t mid_index =
              IndexFor(hugepage_occupancy_tier, mid_allocated, mid_bitwidth);
          if (mid_index != prev_index) {
            nonempty_.Move(s, prev_index, mid_index, /*prepend=*/false);
            s->set_nonempty_index(mid_index);
          } else {
            nonempty_.MoveToBack(s, prev_index);
          }
        }
        UpdateObjectCounts(-static_cast<int>(total_reserved));

        span = s;
        first_page = s->first_page();
        break;
      }
    }

    if (span == nullptr) {
      break;
    }

    // Outside lock_: verify hugepage eligibility (zero THP splits on unbroken
    // hot hugepages) and release the reserved free hardware pages to the OS.
    char* const span_start = static_cast<char*>(first_page.start_addr());
    TC_ASSERT_NE(span_start, nullptr);
    const bool eligible = forwarder_.CanSubreleaseSpan(first_page, is_cold);
    size_t span_released_bytes = 0;
    bool any_release_failed = false;
    bool stop_sweep = false;
    if (eligible && span_start != nullptr) {
      for (size_t r = 0; r < num_runs; ++r) {
        const MemoryModifyStatus status = forwarder_.ReleaseSubspanPages(
            span_start + runs[r].byte_start, runs[r].byte_len);
        if (status.success) {
          span_released_bytes += runs[r].byte_len;
        } else {
          any_release_failed = true;
          break;
        }
      }
    }
    if (any_release_failed) {
      if (num_failed_spans < kMaxFailedCache) {
        failed_spans[num_failed_spans++] = span;
      }
      if (num_failed_spans == kMaxFailedCache) {
        stop_sweep = true;
      }
    } else if (!eligible) {
      if (num_ineligible_hps < kMaxIneligibleCache) {
        ineligible_hps[num_ineligible_hps++] = HugePageContaining(first_page);
      } else if (num_failed_spans < kMaxFailedCache) {
        failed_spans[num_failed_spans++] = span;
      } else {
        stop_sweep = true;
      }
    }

    uint8_t hugepage_occupancy_tier = 0;
    if (cfl_hugepage_occupancy_prioritization_ ==
        CflHugepageOccupancyPrioritization::kEnabled) {
      hugepage_occupancy_tier = SpanPriority::LookupHugepageOccupancyTier(
          span, pages_per_span_, forwarder_);
    }

    bool deallocate_span = false;
    {
      CentralFreeListLockHolder h(lock_);
      const bool was_empty = span->FreelistEmpty(objects_per_span);
      const uint8_t prev_index = span->nonempty_index();
      const uint16_t prev_allocated = span->Allocated();
      TC_ASSERT_GE(prev_allocated, total_reserved);
      const uint8_t prev_bitwidth =
          absl::bit_width(static_cast<unsigned>(prev_allocated));

      if (span_released_bytes > 0) {
        subspan_unmapped_bytes_.LossyAdd(span_released_bytes);
        total_released_bytes += span_released_bytes;
      }

      if (prev_allocated == total_reserved) {
        // Every other object on this span was freed while lock_ was dropped.
        RecordSpanUtil(prev_bitwidth, /*increase=*/false);
        if (!was_empty) {
          nonempty_.Remove(span, prev_index);
        }
        RecordMultiSpansDeallocated(1);
        UpdateObjectCounts(static_cast<int>(total_reserved));
        deallocate_span = true;
      } else {
        for (size_t r = 0; r < num_runs; ++r) {
          if (runs[r].first_obj < runs[r].last_obj) {
            span->UnreserveDynamicBitmapRange(runs[r].first_obj,
                                              runs[r].last_obj, bitmap_mode);
          }
        }
        const uint16_t cur_allocated = prev_allocated - total_reserved;
        TC_ASSERT_EQ(cur_allocated, span->Allocated());
        const uint8_t cur_bitwidth =
            absl::bit_width(static_cast<unsigned>(cur_allocated));
        if (cur_bitwidth != prev_bitwidth) {
          RecordSpanUtil(prev_bitwidth, /*increase=*/false);
          RecordSpanUtil(cur_bitwidth, /*increase=*/true);
        }
        if (!eligible || any_release_failed) {
          span->set_subspan_purged(false);
        }
        const uint8_t cur_index =
            IndexFor(hugepage_occupancy_tier, cur_allocated, cur_bitwidth);
        if (was_empty) {
          nonempty_.Add(span, cur_index, /*prepend=*/false);
          span->set_nonempty_index(cur_index);
        } else if (cur_index != prev_index) {
          nonempty_.Move(span, prev_index, cur_index, /*prepend=*/false);
          span->set_nonempty_index(cur_index);
        } else {
          nonempty_.MoveToBack(span, cur_index);
        }
        UpdateObjectCounts(static_cast<int>(total_reserved));
      }
    }

    if (deallocate_span) {
      DeallocateSpans(absl::MakeSpan(&span, 1));
    }
    if (stop_sweep) {
      break;
    }
  }

  return total_released_bytes;
}

template <class Forwarder>
inline size_t CentralFreeList<Forwarder>::OverheadBytes() const {
  if (ABSL_PREDICT_FALSE(object_size_ == 0)) {
    return 0;
  }
  const size_t overhead_per_span =
      pages_per_span_.in_bytes() - objects_per_span_ * object_size_;
  return num_spans() * overhead_per_span;
}

template <class Forwarder>
inline SpanStats CentralFreeList<Forwarder>::GetSpanStats() const {
  SpanStats stats;
  if (ABSL_PREDICT_FALSE(objects_per_span_ == 0)) {
    return stats;
  }
  stats.num_spans_requested = static_cast<size_t>(num_spans_requested_.value());
  stats.num_spans_returned = static_cast<size_t>(num_spans_returned_.value());
  stats.obj_capacity = stats.num_live_spans() * objects_per_span_;
  return stats;
}

template <class Forwarder>
inline size_t CentralFreeList<Forwarder>::NumSpansWith(
    uint16_t bitwidth) const {
  TC_ASSERT_GT(bitwidth, 0);
  const int bucket = bitwidth - 1;
  return objects_to_spans_[bucket].value();
}

template <class Forwarder>
inline void CentralFreeList<Forwarder>::PrintSameSpanStats(Printer& out) {
  out.printf("class %3d [ %8zu bytes ] :", size_class_, object_size_);
  for (int i = 0; i < kSameSpanBucketCapacity; ++i) {
    out.printf(" %6zu", num_same_spans_[i].value());
  }
  out.printf("\n");
}

template <class Forwarder>
inline void CentralFreeList<Forwarder>::PrintSameSpanStatsInPbtxt(
    PbtxtRegion& region) {
  for (int i = 0; i < kSameSpanBucketCapacity; ++i) {
    auto value = num_same_spans_[i].value();
    if (value == 0) {
      continue;
    }
    PbtxtRegion histogram = region.CreateSubRegion("same_span_stats");
    int lower_bound = i == 0 ? 0 : (1 << (i - 1));
    int upper_bound = i == 0 ? 0 : ((1 << i) - 1);
    histogram.PrintI64("lower_bound", lower_bound);
    histogram.PrintI64("upper_bound", upper_bound);
    histogram.PrintI64("value", value);
  }
}

template <class Forwarder>
inline void CentralFreeList<Forwarder>::PrintSpanUtilStats(Printer& out) {
  out.printf("class %3d [ %8zu bytes ] : ", size_class_, object_size_);
  for (size_t i = 1; i <= kSpanUtilBucketCapacity; ++i) {
    out.printf("%6zu < %zu", NumSpansWith(i), 1 << i);
    if (i < kSpanUtilBucketCapacity) {
      out.printf(",");
    }
  }
  out.printf("\n");
  out.printf("class %3d [ %8zu bytes ] : ", size_class_, object_size_);
  size_t spans_in_list[SpanPriority::kNumLists];
  {
    CentralFreeListLockHolder h(lock_);
    for (size_t i = 0; i < SpanPriority::kNumLists; ++i) {
      spans_in_list[i] = nonempty_.SizeOfList(i);
    }
  }
  for (size_t i = 0; i < SpanPriority::kNumLists; ++i) {
    out.printf("%6zu: %zu", i, spans_in_list[i]);
    if (i < SpanPriority::kNumLists - 1) {
      out.printf(",");
    }
  }
  out.printf("\n");
}



template <class Forwarder>
inline void CentralFreeList<Forwarder>::PrintNumSpansUsed(Printer& out) {
  out.printf("class %3d [ %8zu bytes ] : ", size_class_, object_size_);
  size_t lower_bound = 1;
  for (size_t i = 0; i < kSpansUsedStatBuckets; ++i) {
    out.printf("%zu : %8zu", lower_bound, span_allocations_tracker_[i].value());
    if (i < kSpansUsedStatBuckets - 1) {
      out.printf(", ");
    }
    lower_bound *= 2;
  }
  out.printf("\n");
}

template <class Forwarder>
inline void CentralFreeList<Forwarder>::PrintSpanUtilStatsInPbtxt(
    PbtxtRegion& region) {
  for (size_t i = 1; i <= kSpanUtilBucketCapacity; ++i) {
    PbtxtRegion histogram = region.CreateSubRegion("span_util_histogram");
    histogram.PrintI64("lower_bound", 1 << (i - 1));
    histogram.PrintI64("upper_bound", 1 << i);
    histogram.PrintI64("value", NumSpansWith(i));
  }

  size_t spans_in_list[SpanPriority::kNumLists];
  {
    CentralFreeListLockHolder h(lock_);
    for (size_t i = 0; i < SpanPriority::kNumLists; ++i) {
      spans_in_list[i] = nonempty_.SizeOfList(i);
    }
  }
  for (size_t i = 0; i < SpanPriority::kNumLists; ++i) {
    PbtxtRegion occupancy =
        region.CreateSubRegion("prioritization_list_occupancy");
    occupancy.PrintI64("list_index", i);
    occupancy.PrintI64("value", spans_in_list[i]);
  }
}

template <class Forwarder>
inline void CentralFreeList<Forwarder>::PrintNumSpansUsedInPbtxt(
    PbtxtRegion& region) {
  size_t lower_bound = 1;
  for (size_t i = 0; i < kSpansUsedStatBuckets; ++i) {
    PbtxtRegion span_allocations_tracker =
        region.CreateSubRegion("span_allocations_histogram");
    size_t upper_bound = lower_bound * 2;
    span_allocations_tracker.PrintI64("lower_bound", lower_bound);
    span_allocations_tracker.PrintI64("upper_bound", upper_bound);
    span_allocations_tracker.PrintI64("value",
                                      span_allocations_tracker_[i].value());
    lower_bound = upper_bound;
  }
}


}  // namespace central_freelist_internal

using CentralFreeList = central_freelist_internal::CentralFreeList<
    StaticForwarder<Static, tc_globals>>;

}  // namespace tcmalloc_internal
}  // namespace tcmalloc
GOOGLE_MALLOC_SECTION_END

#endif  // TCMALLOC_CENTRAL_FREELIST_H_

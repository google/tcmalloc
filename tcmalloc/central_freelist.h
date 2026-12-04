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
#include "tcmalloc/internal/atomic_stats_counter.h"
#include "tcmalloc/internal/config.h"
#include "tcmalloc/internal/delay_injection.h"
#include "tcmalloc/internal/environment.h"
#include "tcmalloc/internal/logging.h"
#include "tcmalloc/internal/optimization.h"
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

// Specifies number of nonempty_ lists that keep track of non-empty spans.
static constexpr size_t kNumLists = 8;
static_assert(1 << Span::kNonemptyIndexBits >= kNumLists);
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
        use_all_buckets_for_few_object_spans_(false),
        cfl_subbucket_prioritization_(CflSubbucketPrioritization::kDisabled),
        pages_per_span_(0),
        nonempty_() {}

  CentralFreeList(const CentralFreeList&) = delete;
  CentralFreeList& operator=(const CentralFreeList&) = delete;

  void Init(size_t size_class,
            CflSubbucketPrioritization cfl_subbucket_prioritization)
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

  // Returns the memory overhead (internal fragmentation) attributable
  // to the freelist.  This is memory lost when the size of elements
  // in a freelist doesn't exactly divide the page-size (an 8192-byte
  // page full of 5-byte objects would have 2 bytes memory overhead).
  [[nodiscard]] size_t OverheadBytes() const;

  // Returns number of live spans currently in the nonempty_[n] list.
  // REQUIRES: n >= 0 && n < kNumLists.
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

  // Release a batch of objects to a span.
  //
  // Returns object's span if it become completely free.
  template <typename T>
  [[nodiscard]] Span* absl_nullable ReleaseToSpans(absl::Span<T> batch,
                                                   Span* absl_nonnull span,
                                                   size_t object_size,
                                                   uint32_t objects_per_span,
                                                   Span::BitmapMode bitmap_mode)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(lock_);

  // Populate cache by fetching from the page heap.
  // May temporarily release lock_.
  // Fill a prefix of batch[0..N-1] with up to N elements removed from central
  // freelist. Returns the number of elements removed.
  [[nodiscard]] int Populate(absl::Span<void*> batch)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(lock_);

  // Allocate a span from the forwarder.
  [[nodiscard]] Span* AllocateSpan();
  ABSL_ATTRIBUTE_NOINLINE static void LogAllocationFailed(
      Length pages_per_span);

  // Deallocate spans to the forwarder.
  void DeallocateSpans(absl::Span<Span* absl_nonnull> spans);

  // Parses nonempty_ and returns span from the
  // list with the lowest possible index. Returns the span if one exists in the
  // lists. Else, returns nullptr.
  [[nodiscard]] auto FirstNonEmptySpan() ABSL_EXCLUSIVE_LOCKS_REQUIRED(lock_);

  // For 0 < small < large, returns true iff absl::bit_width(small) !=
  // absl::bit_width(large). If they share the same MSB position k, bit k
  // cancels in (small ^ large) so (small ^ large) < 2^k <= small; otherwise
  // bit k remains set so (small ^ large) >= 2^k > small.
  [[nodiscard]] static ABSL_ATTRIBUTE_ALWAYS_INLINE bool BitWidthChanged(
      uint16_t small, uint16_t large) {
    TC_ASSERT_GT(small, 0);
    TC_ASSERT_LT(small, large);
    return (static_cast<uint32_t>(small) ^ static_cast<uint32_t>(large)) >
           static_cast<uint32_t>(small);
  }

  // Returns index into nonempty_ based on the number of allocated objects for
  // the span. Depending on the number of objects per span, either the absolute
  // number of allocated objects or the absl::bit_width(allocated), passed as
  // bitwidth, is used to to calculate the list index.
  [[nodiscard]] uint8_t IndexFor(uint16_t allocated, uint8_t bitwidth);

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
    ASSUME(bitwidth >= 1 && bitwidth <= kSpanUtilBucketCapacity);
    // Updates to objects_to_span_ are guarded by lock_, so writes may be
    // performed using LossyAdd.
    objects_to_spans_[bitwidth - 1].LossyAdd(increase ? 1 : -1);
  }

  // Updates objects_to_spans_ when a span's allocated count transitions from
  // prev_allocated to a different bit-width cur_bitwidth.
  void RecordSpanUtilTransition(uint16_t prev_allocated, uint8_t cur_bitwidth)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(lock_) {
    const uint8_t prev_bitwidth =
        absl::bit_width(static_cast<unsigned>(prev_allocated));
    TC_ASSERT_NE(prev_bitwidth, cur_bitwidth);
    RecordSpanUtil(prev_bitwidth, /*increase=*/false);
    RecordSpanUtil(cur_bitwidth, /*increase=*/true);
  }

  // This lock protects all the mutable data members. Immutable configuration
  // fields are collocated with lock_ on the first cacheline.
  absl::base_internal::SpinLock lock_;

  size_t size_class_;  // My size class (immutable after Init())
  size_t object_size_;
  uint32_t objects_per_span_;
  // Size reciprocal is used to replace division with multiplication when
  // computing object indices in the Span bitmap.
  uint32_t size_reciprocal_ = 0;
  Span::BitmapMode bitmap_mode_ = Span::BitmapMode::kDisabled;
  bool use_all_buckets_for_few_object_spans_;
  CflSubbucketPrioritization cfl_subbucket_prioritization_;
  Length pages_per_span_;

  [[nodiscard]] size_t num_spans() const {
    size_t requested = num_spans_requested_.value();
    size_t returned = num_spans_returned_.value();
    if (requested < returned) return 0;
    return (requested - returned);
  }

  void UpdateObjectCounts(int num) ABSL_EXCLUSIVE_LOCKS_REQUIRED(lock_) {
    counter_.LossyAdd(num);
  }

  // Non-empty lists that distinguish spans based on the number of objects
  // allocated from them. As we prioritize spans, spans may be added to any of
  // the kNumLists nonempty_ lists based on their allocated objects.
  // If span prioritization is disabled, we add spans to the
  // nonempty_[kNumLists-1] list, leaving other lists unused.
  //
  // Start lock-guarded mutable fields on a fresh cacheline apart from lock_
  // and immutable metadata.
  alignas(ABSL_CACHELINE_SIZE) HintedTrackerLists<Span, kNumLists> nonempty_
      ABSL_GUARDED_BY(lock_);

  // The followings are kept as a StatsCounter so that they can read without
  // acquiring a lock. Updates to these variables are guarded by lock_
  // so writes are performed using LossyAdd for speed, the lock still
  // guarantees accuracy.

  // Num free objects in cache entry
  StatsCounter counter_;

  StatsCounter num_spans_requested_;
  StatsCounter num_spans_returned_;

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

  // Post-unlock LossyAdd counters are isolated onto their own cacheline so
  // concurrent updates after releasing lock_ do not false-share with lock_,
  // nonempty_, counter_, or objects_to_spans_.
  //
  // Tracks the number of spans used to fill a batch in RemoveRange
  alignas(ABSL_CACHELINE_SIZE)
      StatsCounters<kSpansUsedStatBuckets> span_allocations_tracker_;

  // Records histogram of how many consecutive objects fell on the same span for
  // batches.
  //
  // Index in this array corresponds to absl::bit_width(same_span), yielding
  // 8 buckets total because same_span has range [0, 127] (assuming
  // kMaxObjectsToMove is 128).
  //
  // TODO(b/527641380): Delete this after wrapping up optimizations.
  StatsCounter num_same_spans_[kSameSpanBucketCapacity];

  ABSL_ATTRIBUTE_NO_UNIQUE_ADDRESS Forwarder forwarder_;
};

// Like a constructor and hence we disable thread safety analysis.
template <class Forwarder>
inline void CentralFreeList<Forwarder>::Init(
    size_t size_class, CflSubbucketPrioritization cfl_subbucket_prioritization)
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
  use_all_buckets_for_few_object_spans_ = objects_per_span_ <= 2 * kNumLists;

  TC_ASSERT_LE(absl::bit_width(objects_per_span_), kSpanUtilBucketCapacity);
  cfl_subbucket_prioritization_ = cfl_subbucket_prioritization;
}

template <class Forwarder>
template <typename T>
inline Span* CentralFreeList<Forwarder>::ReleaseToSpans(
    absl::Span<T> batch, Span* span, size_t object_size,
    uint32_t objects_per_span, Span::BitmapMode bitmap_mode) {
  // By default, we prepend (AddFront) to the nonempty_ list. When the
  // CflSubbucketPrioritization feature is enabled, we append (AddBack).
  const bool use_prepend =
      cfl_subbucket_prioritization_ == CflSubbucketPrioritization::kDisabled;
  const bool use_all_buckets = use_all_buckets_for_few_object_spans_;

  const uint16_t prev_allocated = span->Allocated();
  const bool was_empty = prev_allocated == objects_per_span;
  TC_ASSERT_EQ(was_empty, span->FreelistEmpty(objects_per_span));
  if (ABSL_PREDICT_FALSE(
          !span->FreelistPushBatch(batch, object_size, bitmap_mode))) {
    const uint8_t prev_bitwidth =
        absl::bit_width(static_cast<unsigned>(prev_allocated));
    // Update the histogram as the span is full and will be removed from the
    // nonempty_ list.
    RecordSpanUtil(prev_bitwidth, /*increase=*/false);
    if (ABSL_PREDICT_TRUE(!was_empty)) {
      const uint8_t prev_index = span->nonempty_index();
      ASSUME(prev_index < kNumLists);
      nonempty_.Remove(span, prev_index);
    }
    return span;
  }
  // As the objects are being added to the span, its utilization might change.
  // We only need to update the histogram and nonempty_ bucket when the
  // allocated count crosses a power-of-two boundary, leaves the empty state,
  // or uses exact per-object buckets.
  const uint16_t cur_allocated =
      static_cast<uint16_t>(prev_allocated - batch.size());
  TC_ASSERT_EQ(cur_allocated, span->Allocated());
  const bool bw_changed = BitWidthChanged(cur_allocated, prev_allocated);
  if (ABSL_PREDICT_TRUE(!bw_changed && !was_empty && !use_all_buckets)) {
    return nullptr;
  }
  const uint8_t cur_bitwidth =
      absl::bit_width(static_cast<unsigned>(cur_allocated));
  if (bw_changed) {
    RecordSpanUtilTransition(prev_allocated, cur_bitwidth);
  }
  // If span allocation changes so that it moved to a different nonempty_
  // list, we remove it from the previous list and add it to the desired list
  // indexed by cur_index.
  const uint8_t cur_index = IndexFor(cur_allocated, cur_bitwidth);
  if (ABSL_PREDICT_FALSE(was_empty)) {
    nonempty_.Add(span, cur_index, use_prepend);
    span->set_nonempty_index(cur_index);
    return nullptr;
  }
  const uint8_t prev_index = span->nonempty_index();
  ASSUME(prev_index < kNumLists);
  if (cur_index != prev_index) {
    nonempty_.Move(span, prev_index, cur_index, use_prepend);
    span->set_nonempty_index(cur_index);
  }
  return nullptr;
}

template <class Forwarder>
inline auto CentralFreeList<Forwarder>::FirstNonEmptySpan() {
  // Scan nonempty_ lists in the range [0, kNumLists) and return the span from
  // a non-empty list if one exists. If all the lists are empty, return
  // nullptr.
  return nonempty_.PeekLeast(0);
}

template <class Forwarder>
inline uint8_t CentralFreeList<Forwarder>::IndexFor(uint16_t allocated,
                                                    uint8_t bitwidth) {
  // We would like to index into the nonempty_ list based on the number of
  // allocated objects from the span. Given a span with fewer allocated objects
  // (i.e. when it is more likely to be freed), we would like to map it to a
  // higher index in the nonempty_ list.
  //
  // The number of objects per span is less than or equal to 2 * kNumlists.
  // We index such spans by just the number of allocated objects.  When the
  // allocated objects are in the range [1, 8], then we map the spans to buckets
  // 7, 6, ... 0 respectively.  When the allocated objects are more than
  // kNumlists, then we map the span to bucket 0.
  //
  // Note: This means that we may have empty, low-indexed lists.  Since our
  // hinted list bitmap fits into a single word (`kNumLists<=64`), we do not
  // track it to avoid a dependent load.
  static_assert(kNumLists <= 64,
                "kNumLists should fit into a single word to avoid the need for "
                "tracking the first non-empty list on lookups.");
  ASSUME(allocated > 0);
  if (use_all_buckets_for_few_object_spans_) {
    if (allocated <= kNumLists) {
      return kNumLists - allocated;
    }
    return 0;
  }
  // Depending on the number of kNumLists and the number of objects per span, we
  // may have to clamp multiple buckets in index 0. It should be ok to do that
  // because it is less beneficial to differentiate between spans that have 128
  // vs 256 allocated objects, compared to those that have 16 vs 32 allocated
  // objects.
  //
  // Consider objects_per_span = 1024 and kNumLists = 8. The following examples
  // show spans with allocated objects in the range [a, b) indexed to the
  // nonempty_[idx] list using a notation [a, b) -> idx.
  // [1, 2) -> 7, [2, 4) -> 6, [4, 8) -> 5, [8, 16) -> 4, [16, 32) -> 3, [32,
  // 64) -> 2, [64, 128) -> 1, [128, 1024) -> 0.
  ASSUME(bitwidth > 0);
  const uint8_t offset = std::min<size_t>(bitwidth, kNumLists);
  const uint8_t index = kNumLists - offset;
  ASSUME(index < kNumLists);
  return index;
}

template <class Forwarder>
inline size_t CentralFreeList<Forwarder>::NumSpansInList(int n) {
  ASSUME(n >= 0);
  ASSUME(n < kNumLists);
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

      Span* span = ReleaseToSpans(b, spans[i], object_size, objects_per_span,
                                  bitmap_mode);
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

    if (ABSL_PREDICT_FALSE(free_count > 0)) {
      counter_.LossyAdd(static_cast<int64_t>(batch.size()) -
                        static_cast<int64_t>(free_count) * objects_per_span);
      num_spans_returned_.LossyAdd(free_count);
    } else {
      UpdateObjectCounts(batch.size());
    }
  }
#else
    if (ABSL_PREDICT_FALSE(free_count > 0)) {
      counter_.LossyAdd(static_cast<int64_t>(batch.size()) -
                        static_cast<int64_t>(free_count) * objects_per_span);
      num_spans_returned_.LossyAdd(free_count);
    } else {
      UpdateObjectCounts(batch.size());
    }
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
    const size_t object_size = object_size_;
    size_t num_spans = 0;
    const uint32_t objects_per_span = objects_per_span_;
    const Span::BitmapMode bitmap_mode = bitmap_mode_;
    const bool use_all_buckets = use_all_buckets_for_few_object_spans_;
    bool populated = false;

    {
      CentralFreeListLockHolder h(lock_);

      do {
        num_spans++;
        auto [span, prev_index] = FirstNonEmptySpan();
        if (ABSL_PREDICT_FALSE(!span)) {
          if (ABSL_PREDICT_FALSE(result > 0)) {
            UpdateObjectCounts(-result);
          }
          populated = true;
          result += Populate(batch.subspan(result));
          break;
        }

        const uint16_t prev_allocated = span->Allocated();
        ASSUME(prev_allocated > 0);
        ASSUME(prev_index < kNumLists);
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
        // change. We only update the histogram and nonempty_ bucket when
        // allocated crosses a power-of-two boundary or uses exact buckets.
        const uint16_t cur_allocated =
            static_cast<uint16_t>(prev_allocated + here);
        TC_ASSERT_EQ(cur_allocated, span->Allocated());
        const bool is_empty = cur_allocated == objects_per_span;
        TC_ASSERT_EQ(is_empty, span->FreelistEmpty(objects_per_span));
        const bool bw_changed = BitWidthChanged(prev_allocated, cur_allocated);
        if (ABSL_PREDICT_FALSE(is_empty)) {
          if (bw_changed) {
            const uint8_t cur_bitwidth =
                absl::bit_width(static_cast<unsigned>(cur_allocated));
            RecordSpanUtilTransition(prev_allocated, cur_bitwidth);
          }
          nonempty_.Remove(span, prev_index);
        } else if (ABSL_PREDICT_FALSE(bw_changed || use_all_buckets)) {
          const uint8_t cur_bitwidth =
              absl::bit_width(static_cast<unsigned>(cur_allocated));
          if (bw_changed) {
            RecordSpanUtilTransition(prev_allocated, cur_bitwidth);
          }
          // If span allocation changes so that it must be moved to a different
          // nonempty_ list, we remove it from the previous list and add it to
          // the desired list indexed by cur_index.
          const uint8_t cur_index = IndexFor(cur_allocated, cur_bitwidth);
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
      if (ABSL_PREDICT_TRUE(!populated)) {
        UpdateObjectCounts(-result);
      }
    }
#else
      if (ABSL_PREDICT_TRUE(!populated)) {
        UpdateObjectCounts(-result);
      }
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
    index = IndexFor(allocated, bitwidth);
    span->set_nonempty_index(index);
  }

  lock_.lock();

  // Update the histogram once we populate the span.
  RecordSpanUtil(bitwidth, /*increase=*/true);
  if (!span_empty) {
    nonempty_.Add(span, index, /*prepend=*/true);
  }
  counter_.LossyAdd(static_cast<int64_t>(objects_per_span_) - result);
  num_spans_requested_.LossyAdd(1);
  return result;
}

template <class Forwarder>
ABSL_ATTRIBUTE_NOINLINE void CentralFreeList<Forwarder>::LogAllocationFailed(
    Length pages_per_span) {
  TC_LOG("tcmalloc: allocation failed %v", pages_per_span);
}

template <class Forwarder>
inline Span* CentralFreeList<Forwarder>::AllocateSpan() {
  Span* span =
      forwarder_.AllocateSpan(size_class_, objects_per_span_, pages_per_span_);
  if (ABSL_PREDICT_FALSE(span == nullptr)) {
    LogAllocationFailed(pages_per_span_);
  }
  return span;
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
  size_t spans_in_list[kNumLists];
  {
    CentralFreeListLockHolder h(lock_);
    for (size_t i = 0; i < kNumLists; ++i) {
      spans_in_list[i] = nonempty_.SizeOfList(i);
    }
  }
  for (size_t i = 0; i < kNumLists; ++i) {
    out.printf("%6zu: %zu", i, spans_in_list[i]);
    if (i < kNumLists - 1) {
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

  size_t spans_in_list[kNumLists];
  {
    CentralFreeListLockHolder h(lock_);
    for (size_t i = 0; i < kNumLists; ++i) {
      spans_in_list[i] = nonempty_.SizeOfList(i);
    }
  }
  for (size_t i = 0; i < kNumLists; ++i) {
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

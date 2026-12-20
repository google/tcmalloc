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

#include "tcmalloc/central_freelist.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "benchmark/benchmark.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/algorithm/container.h"
#include "absl/base/internal/spinlock.h"
#include "absl/base/thread_annotations.h"
#include "absl/container/fixed_array.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/memory/memory.h"
#include "absl/numeric/bits.h"
#include "absl/random/random.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/strings/str_join.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/time.h"
#include "absl/types/span.h"
#include "tcmalloc/central_freelist_options.h"
#include "tcmalloc/common.h"
#include "tcmalloc/huge_pages.h"
#include "tcmalloc/internal/logging.h"
#include "tcmalloc/internal/size_class_info.h"
#include "tcmalloc/mock_static_forwarder.h"
#include "tcmalloc/pagemap.h"
#include "tcmalloc/pages.h"
#include "tcmalloc/sizemap.h"
#include "tcmalloc/span.h"
#include "tcmalloc/span_stats.h"
#include "tcmalloc/static_forwarder.h"
#include "tcmalloc/static_vars.h"
#include "tcmalloc/stats.h"
#include "tcmalloc/testing/testutil.h"
#include "tcmalloc/testing/thread_manager.h"

namespace tcmalloc {
namespace tcmalloc_internal {

namespace central_freelist_internal {

class CentralFreeListTestPeer {
 public:
  template <typename Forwarder>
  static size_t num_same_spans(const CentralFreeList<Forwarder>& cfl,
                               size_t index) {
    return cfl.num_same_spans_[absl::bit_width(index)].value();
  }

  template <typename Forwarder>
  static Span::BitmapMode bitmap_mode(const CentralFreeList<Forwarder>& cfl) {
    return cfl.bitmap_mode_;
  }

  template <typename Forwarder>
  static Length pages_per_span(const CentralFreeList<Forwarder>& cfl) {
    return cfl.pages_per_span_;
  }
};
}  // namespace central_freelist_internal

namespace {

using central_freelist_internal::CflHugepageOccupancyPrioritization;
using central_freelist_internal::SpanPriority;
using TypeParam = FakeCentralFreeListEnvironment<
    central_freelist_internal::CentralFreeList<MockStaticForwarder>>;
using CentralFreeListTest = ::testing::TestWithParam<
    std::tuple<SizeClassInfo, CflHugepageOccupancyPrioritization>>;

TEST_P(CentralFreeListTest, IsolatedSmoke) {
#if ABSL_HAVE_HWADDRESS_SANITIZER
  GTEST_SKIP()
      << "Skipping under HWASan, which uses the top bits of the pointer.";
#endif

  TypeParam e(std::get<0>(GetParam()).size, std::get<0>(GetParam()).bytes,
              std::get<0>(GetParam()).num_to_move, std::get<1>(GetParam()));
  EXPECT_CALL(e.forwarder(), AllocateSpan).Times(1);

  absl::FixedArray<void*> batch(e.batch_size());
  int allocated = e.central_freelist().RemoveRange(
      absl::MakeSpan(&batch[0], e.batch_size()));
  ASSERT_GT(allocated, 0);
  EXPECT_LE(allocated, e.batch_size());

  // We should observe span's utilization captured in the histogram. The number
  // of spans in rest of the buckets should be zero.
  const int bitwidth = absl::bit_width(static_cast<unsigned>(allocated));
  for (int i = 1; i <= absl::bit_width(e.objects_per_span()); ++i) {
    // Skip the check for objects_per_span = 1 since such spans skip most of the
    // central freelist's logic.
    if (i == bitwidth && e.objects_per_span() != 1) {
      EXPECT_EQ(e.central_freelist().NumSpansWith(i), 1);
    } else {
      EXPECT_EQ(e.central_freelist().NumSpansWith(i), 0);
    }
  }

  EXPECT_CALL(e.forwarder(), MapObjectsToSpans).Times(1);
  EXPECT_CALL(e.forwarder(), DeallocateSpans).Times(1);

  // Skip the check for objects_per_span = 1 since such spans skip most of the
  // central freelist's logic.
  SpanStats stats = e.central_freelist().GetSpanStats();
  if (e.objects_per_span() != 1) {
    EXPECT_EQ(stats.num_spans_requested, 1);
    EXPECT_EQ(stats.num_spans_returned, 0);
    EXPECT_EQ(stats.obj_capacity, e.objects_per_span());
  }

  e.central_freelist().InsertRange(absl::MakeSpan(&batch[0], allocated));
  // Skip the check for objects_per_span = 1 since such spans skip most of the
  // central freelist's logic.
  if (e.objects_per_span() != 1) {
    SpanStats stats = e.central_freelist().GetSpanStats();
    EXPECT_EQ(stats.num_spans_requested, 1);
    EXPECT_EQ(stats.num_spans_returned, 1);
    EXPECT_EQ(stats.obj_capacity, 0);
  }

  // Span captured in the histogram with the earlier utilization should have
  // been removed.
  for (int i = 1; i <= absl::bit_width(e.objects_per_span()); ++i) {
    EXPECT_EQ(e.central_freelist().NumSpansWith(i), 0);
  }
}

TEST_P(CentralFreeListTest, SameSpanTracking) {
#if ABSL_HAVE_HWADDRESS_SANITIZER
  GTEST_SKIP()
      << "Skipping under HWASan, which uses the top bits of the pointer.";
#endif

  TypeParam e(std::get<0>(GetParam()).size, std::get<0>(GetParam()).bytes,
              std::get<0>(GetParam()).num_to_move, std::get<1>(GetParam()));
  if (e.objects_per_span() <= 1) {
    GTEST_SKIP() << "Single-object spans skip CentralFreeList InsertRange";
  }

  EXPECT_CALL(e.forwarder(), AllocateSpan).Times(1);

  absl::FixedArray<void*> batch(e.batch_size());
  int allocated = e.central_freelist().RemoveRange(
      absl::MakeSpan(&batch[0], e.batch_size()));
  ASSERT_GT(allocated, 0);

  EXPECT_CALL(e.forwarder(), MapObjectsToSpans).Times(1);
  EXPECT_CALL(e.forwarder(), DeallocateSpans).Times(testing::AtLeast(0));

  e.central_freelist().InsertRange(absl::MakeSpan(&batch[0], allocated));

  const int expected_same_span = allocated - 1;
  EXPECT_GE(central_freelist_internal::CentralFreeListTestPeer::num_same_spans(
                e.central_freelist(), expected_same_span),
            1);
}

TEST_P(CentralFreeListTest, SpanUtilizationHistogram) {
#if ABSL_HAVE_HWADDRESS_SANITIZER
  GTEST_SKIP()
      << "Skipping under HWASan, which uses the top bits of the pointer.";
#endif

  TypeParam e(std::get<0>(GetParam()).size, std::get<0>(GetParam()).bytes,
              std::get<0>(GetParam()).num_to_move, std::get<1>(GetParam()));
  constexpr size_t kNumSpans = 10;

  // Request kNumSpans spans.
  void* batch[kMaxObjectsToMove];
  const int num_objects_to_fetch = kNumSpans * e.objects_per_span();
  int total_fetched = 0;
  // Tracks object and corresponding span from which it was allocated.
  std::vector<std::pair<void*, Span*>> object_to_span;
  // Tracks number of objects allocated per span.
  absl::flat_hash_map<Span*, size_t> allocated_per_span;
  int span_idx = 0;

  while (total_fetched < num_objects_to_fetch) {
    size_t n = num_objects_to_fetch - total_fetched;
    int got = e.central_freelist().RemoveRange(
        absl::MakeSpan(batch, std::min(n, e.batch_size())));
    total_fetched += got;

    // Increment span_idx if current objects have been fetched from the new
    // span.
    if (total_fetched > (span_idx + 1) * e.objects_per_span()) {
      ++span_idx;
    }
    // Record fetched object and the associated span.
    for (int i = 0; i < got; ++i) {
      Span* s = e.forwarder().MapObjectToSpan(batch[i]);
      object_to_span.emplace_back(batch[i], s);
      allocated_per_span[s] += 1;
    }
    TC_ASSERT_LT(span_idx, kNumSpans);
  }

  // Make sure that we have fetched exactly from kNumSpans spans.
  EXPECT_EQ(span_idx + 1, kNumSpans);

  // We should have kNumSpans spans in the histogram with number of allocated
  // objects equal to e.objects_per_span() (i.e. in the last bucket).
  // Rest of the buckets should be empty.
  const int expected_bitwidth = absl::bit_width(e.objects_per_span());
  // Skip the check when objects_per_span = 1 as those spans skip most of the
  // central freelist's logic.
  if (e.objects_per_span() != 1) {
    EXPECT_EQ(e.central_freelist().NumSpansWith(expected_bitwidth), kNumSpans);
  }
  for (int i = 1; i < expected_bitwidth; ++i) {
    EXPECT_EQ(e.central_freelist().NumSpansWith(i), 0);
  }

  // Shuffle.
  absl::BitGen rng;
  std::shuffle(object_to_span.begin(), object_to_span.end(), rng);

  // Return objects, a fraction at a time, each time checking that histogram is
  // correct.
  int total_returned = 0;
  const int last_bucket = absl::bit_width(e.objects_per_span()) - 1;
  while (total_returned < num_objects_to_fetch) {
    uint64_t size_to_pop =
        std::min(object_to_span.size() - total_returned, e.batch_size());

    for (int i = 0; i < size_to_pop; ++i) {
      const auto [ptr, span] = object_to_span[i + total_returned];
      batch[i] = ptr;
      --allocated_per_span[span];
    }
    total_returned += size_to_pop;
    e.central_freelist().InsertRange({batch, size_to_pop});

    // Calculate expected histogram.
    std::vector<size_t> expected(absl::bit_width(e.objects_per_span()), 0);
    for (const auto& span_and_count : allocated_per_span) {
      // If span has non-zero allocated objects, include it in the histogram.
      if (span_and_count.second > 0) {
        const size_t bucket = absl::bit_width(span_and_count.second) - 1;
        TC_ASSERT_LE(bucket, last_bucket);
        ++expected[bucket];
      }
    }

    // Fetch number of spans logged in the histogram and compare it with the
    // expected histogram that we calculated using the tracked allocated
    // objects per span.
    for (int i = 1; i <= last_bucket; ++i) {
      EXPECT_EQ(e.central_freelist().NumSpansWith(i), expected[i - 1]);
    }
  }

  // Since no span is live here, histogram must be empty.
  for (int i = 1; i <= last_bucket; ++i) {
    EXPECT_EQ(e.central_freelist().NumSpansWith(i), 0);
  }
}

// Confirms that a call to RemoveRange returns at most kObjectsPerSpan objects
// in cases when there are no non-empty spans in the central freelist. This
// makes sure that we populate, and subsequently allocate from a single span.
// This avoids memory regression due to multiple Populate calls observed in
// b/225880278.
TEST_P(CentralFreeListTest, SinglePopulate) {
#if ABSL_HAVE_HWADDRESS_SANITIZER
  GTEST_SKIP()
      << "Skipping under HWASan, which uses the top bits of the pointer.";
#endif

  // Make sure that we allocate up to kObjectsPerSpan objects in both the span
  // prioritization states.
  TypeParam e(std::get<0>(GetParam()).size, std::get<0>(GetParam()).bytes,
              std::get<0>(GetParam()).num_to_move, std::get<1>(GetParam()));
  // Try to fetch sufficiently large number of objects at startup.
  const int num_objects_to_fetch = kMaxObjectsToMove;
  std::vector<void*> objects(num_objects_to_fetch, nullptr);
  const size_t got = e.central_freelist().RemoveRange(
      absl::MakeSpan(objects.data(), num_objects_to_fetch));
  // Confirm we allocated at most kObjectsPerSpan number of objects.
  EXPECT_GT(got, 0);
  EXPECT_LE(got, e.objects_per_span());
  size_t returned = 0;
  while (returned < got) {
    const size_t to_return = std::min(got - returned, e.batch_size());
    e.central_freelist().InsertRange({&objects[returned], to_return});
    returned += to_return;
  }
}

void* AllocateOne(TypeParam& e) {
  void* ptr = nullptr;
  EXPECT_EQ(e.central_freelist().RemoveRange(absl::MakeSpan(&ptr, 1)), 1);
  return ptr;
}

// Allocates all objects of a new span.  No other span may have free objects.
std::vector<void*> AllocateFullSpan(TypeParam& e) {
  std::vector<void*> objects(e.objects_per_span());
  for (void*& ptr : objects) ptr = AllocateOne(e);
  return objects;
}

// Releases objects in batches until `allocated` of them remain.
void ReleaseDownTo(TypeParam& e, std::vector<void*>& objects,
                   size_t allocated) {
  while (objects.size() > allocated) {
    const size_t n = std::min(objects.size() - allocated, kMaxObjectsToMove);
    e.central_freelist().InsertRange(
        absl::MakeSpan(&objects[objects.size() - n], n));
    objects.resize(objects.size() - n);
  }
}

// The two ways a span with `allocated` allocated objects gets onto a priority
// list.  No other span may have free objects.
using PlaceSpanFn = std::vector<void*> (*)(TypeParam& e, size_t allocated);

// Places a new span via Populate.  Requires allocated <= kMaxObjectsToMove.
std::vector<void*> PopulateSpan(TypeParam& e, size_t allocated) {
  TC_CHECK_LE(allocated, kMaxObjectsToMove);
  std::vector<void*> objects(allocated);
  EXPECT_EQ(e.central_freelist().RemoveRange(absl::MakeSpan(objects)),
            allocated);
  return objects;
}

// Places a new span via InsertRange.
std::vector<void*> InsertSpan(TypeParam& e, size_t allocated) {
  TC_CHECK_LE(allocated, e.objects_per_span());
  std::vector<void*> objects = AllocateFullSpan(e);
  ReleaseDownTo(e, objects, allocated);
  return objects;
}

// Places a span with `first_allocated` objects (via `place_first`) and then a
// span with `second_allocated` objects (via InsertRange), and returns whether
// the first span serves the next allocation.  Because spans of equal priority
// are served FIFO, this returns true iff priority(first) >= priority(second).
bool FirstSpanServed(TypeParam& e, size_t first_allocated,
                     size_t second_allocated, PlaceSpanFn place_first) {
  // Fill `second` first so it stays off nonempty_ while `first` is placed.
  std::vector<void*> second = AllocateFullSpan(e);
  std::vector<void*> first = place_first(e, first_allocated);
  // Release `second` onto its priority list (appended behind `first` on a tie).
  ReleaseDownTo(e, second, second_allocated);

  // Check which span is at the head of the highest-priority list.
  Span* first_span = e.forwarder().MapObjectToSpan(first[0]);
  void* ptr = AllocateOne(e);
  const bool first_served = e.forwarder().MapObjectToSpan(ptr) == first_span;

  // Drain both spans so nonempty_ is empty for the next call.
  e.central_freelist().InsertRange({&ptr, 1});
  ReleaseDownTo(e, first, 0);
  ReleaseDownTo(e, second, 0);
  return first_served;
}

enum class PriorityOrder { kLower, kEqual, kHigher };

// Compares the allocation priority of a span with `a` allocated objects against
// one with `b` by placing `a` before `b` and `b` before `a` in separate runs.
// Because ties go to the span placed first, their priorities are equal iff the
// first-placed span is served in each run.
PriorityOrder ComparePriority(TypeParam& e, size_t a, size_t b,
                              PlaceSpanFn place_first) {
  const bool a_ge_b = FirstSpanServed(e, a, b, place_first);
  const bool b_ge_a = FirstSpanServed(e, b, a, place_first);
  EXPECT_TRUE(a_ge_b || b_ge_a);  // Second-placed span cannot win both ways.
  if (a_ge_b && b_ge_a) return PriorityOrder::kEqual;
  return a_ge_b ? PriorityOrder::kHigher : PriorityOrder::kLower;
}

// A span gains priority as more of its objects are allocated.  Without hugepage
// occupancy prioritization, spans with few objects strictly gain priority with
// each allocated object up to kNumLists, and other spans do so at each power of
// two up to 2^(kNumLists - 1).  With hugepage occupancy prioritization,
// utilization buckets are folded into fewer span tiers, so priority is
// non-decreasing across those boundaries and strictly increases at least once.
TEST_P(CentralFreeListTest, FullerSpanIsPreferred) {
#if ABSL_HAVE_HWADDRESS_SANITIZER
  GTEST_SKIP()
      << "Skipping under HWASan, which uses the top bits of the pointer.";
#endif

  const CflHugepageOccupancyPrioritization prioritization =
      std::get<1>(GetParam());
  TypeParam e(std::get<0>(GetParam()).size, std::get<0>(GetParam()).bytes,
              std::get<0>(GetParam()).num_to_move, prioritization);
  const bool few_objects = e.objects_per_span() <= 2 * SpanPriority::kNumLists;
  const size_t max_allocated = few_objects
                                   ? SpanPriority::kNumLists
                                   : size_t{1} << (SpanPriority::kNumLists - 1);
  const bool strict_every_step =
      prioritization == CflHugepageOccupancyPrioritization::kDisabled;
  bool saw_strict_increase = false;

  // Step through each utilization bucket boundary, linearly for few-object
  // spans and by powers of two otherwise. At each boundary, compare `allocated`
  // against `allocated - 1` to verify that InsertRange and Populate agree.
  // Priority must strictly increase at each step, or remain non-decreasing when
  // buckets are folded into span tiers.
  for (size_t allocated = 2;
       allocated < e.objects_per_span() && allocated <= max_allocated;
       allocated = few_objects ? allocated + 1 : 2 * allocated) {
    const PriorityOrder insert_order =
        ComparePriority(e, allocated, allocated - 1, InsertSpan);
    const PriorityOrder populate_order =
        ComparePriority(e, allocated, allocated - 1, PopulateSpan);
    EXPECT_EQ(populate_order, insert_order)
        << allocated << " allocated objects";
    if (strict_every_step) {
      EXPECT_EQ(insert_order, PriorityOrder::kHigher)
          << allocated << " allocated objects";
    } else {
      EXPECT_NE(insert_order, PriorityOrder::kLower)
          << allocated << " allocated objects";
    }
    if (insert_order == PriorityOrder::kHigher) {
      saw_strict_increase = true;
    }
  }
  if (e.objects_per_span() >= 3) {
    EXPECT_TRUE(saw_strict_increase);
  }
}

// Checks that spans of equal utilization are served in the order they were
// released to (FIFO), and confirms that the fullest non-full span strictly
// beats the emptiest non-empty span on the same hugepage occupancy.
TEST_P(CentralFreeListTest, SpanPriority) {
#if ABSL_HAVE_HWADDRESS_SANITIZER
  GTEST_SKIP()
      << "Skipping under HWASan, which uses the top bits of the pointer.";
#endif

  TypeParam e(std::get<0>(GetParam()).size, std::get<0>(GetParam()).bytes,
              std::get<0>(GetParam()).num_to_move, std::get<1>(GetParam()));

  // Single-object spans skip CentralFreeList's nonempty_ lists entirely.
  const size_t objects_per_span = e.objects_per_span();
  if (objects_per_span < 2) return;

  // 1. Intra-bucket ordering: both spans have the same utilization (1 allocated
  // object); span0 enters the list first and span1 second. Spans are appended
  // on release (FIFO), so the next allocation draws from span0.
  {
    std::vector<void*> objects0 = AllocateFullSpan(e);
    std::vector<void*> objects1 = AllocateFullSpan(e);
    Span* span0 = e.forwarder().MapObjectToSpan(objects0[0]);
    Span* span1 = e.forwarder().MapObjectToSpan(objects1[0]);
    ASSERT_NE(span0, span1);

    ReleaseDownTo(e, objects0, 1);
    ReleaseDownTo(e, objects1, 1);

    void* ptr = AllocateOne(e);
    EXPECT_EQ(e.forwarder().MapObjectToSpan(ptr), span0);

    e.central_freelist().InsertRange({&ptr, 1});
    ReleaseDownTo(e, objects0, 0);
    ReleaseDownTo(e, objects1, 0);
  }

  // With fewer than 3 objects per span, a non-full span can only have 1
  // allocated object, so spans cannot be differentiated by utilization.
  if (objects_per_span < 3) return;

  // 2. Inter-bucket ordering: the fullest non-full span (objects_per_span - 1
  // allocated) strictly beats the emptiest non-empty span (1 allocated), even
  // though the emptier span enters its list first.
  {
    std::vector<void*> fuller = AllocateFullSpan(e);
    std::vector<void*> emptier = AllocateFullSpan(e);
    Span* fuller_span = e.forwarder().MapObjectToSpan(fuller[0]);
    Span* emptier_span = e.forwarder().MapObjectToSpan(emptier[0]);
    ASSERT_NE(fuller_span, emptier_span);

    ReleaseDownTo(e, emptier, 1);
    ReleaseDownTo(e, fuller, objects_per_span - 1);

    // First allocation must come from `fuller`, filling it completely.
    fuller.push_back(AllocateOne(e));
    EXPECT_EQ(e.forwarder().MapObjectToSpan(fuller.back()), fuller_span);

    // Now that `fuller` is completely full (and removed from nonempty_), the
    // next allocation must come from `emptier`.
    emptier.push_back(AllocateOne(e));
    EXPECT_EQ(e.forwarder().MapObjectToSpan(emptier.back()), emptier_span);

    ReleaseDownTo(e, fuller, 0);
    ReleaseDownTo(e, emptier, 0);
  }
}

// Verifies that returning an object to a span via InsertRange does not alter
// its intra-bucket priority if the span remains in the same nonempty_ bucket.
TEST_P(CentralFreeListTest, InsertRangeSameBucketDoesNotChangePriority) {
#if ABSL_HAVE_HWADDRESS_SANITIZER
  GTEST_SKIP()
      << "Skipping under HWASan, which uses the top bits of the pointer.";
#endif

  TypeParam e(std::get<0>(GetParam()).size, std::get<0>(GetParam()).bytes,
              std::get<0>(GetParam()).num_to_move, std::get<1>(GetParam()));

  const size_t objects_per_span = e.objects_per_span();
  if (objects_per_span < 3) return;

  // Find an allocated count `a` where releasing one object keeps the span in
  // the same priority bucket.
  size_t target_allocated = 0;
  for (size_t a = objects_per_span - 1; a >= 2; --a) {
    if (ComparePriority(e, a, a - 1, InsertSpan) == PriorityOrder::kEqual) {
      target_allocated = a;
      break;
    }
  }

  if (target_allocated == 0) {
    GTEST_SKIP() << "Skipping test as no two allocated counts share a bucket.";
  }

  // Helper lambda to test that releasing an object to a span in the same bucket
  // preserves intra-bucket priority.
  auto test_release_keeps_priority = [&](bool release_to_front) {
    std::vector<void*> objects0 = AllocateFullSpan(e);
    std::vector<void*> objects1 = AllocateFullSpan(e);
    Span* span0 = e.forwarder().MapObjectToSpan(objects0[0]);
    Span* span1 = e.forwarder().MapObjectToSpan(objects1[0]);
    ASSERT_NE(span0, span1);

    // Place both spans into the same nonempty_ bucket with target_allocated
    // allocated objects.  span0 enters the bucket first and span1 second.
    // Spans are appended on release, so span0 is at the front.
    ReleaseDownTo(e, objects0, target_allocated);
    ReleaseDownTo(e, objects1, target_allocated);

    // Release 1 object to the chosen span; since target_allocated and
    // target_allocated - 1 share a bucket, the span stays in the same bucket.
    ReleaseDownTo(e, release_to_front ? objects0 : objects1,
                  target_allocated - 1);

    // Remove 1 object. The intra-bucket priority must remain unchanged, so the
    // object must be drawn from span0.
    void* ptr = AllocateOne(e);
    EXPECT_EQ(e.forwarder().MapObjectToSpan(ptr), span0);

    // Clean up by returning all remaining allocated objects.
    e.central_freelist().InsertRange({&ptr, 1});
    ReleaseDownTo(e, objects0, 0);
    ReleaseDownTo(e, objects1, 0);
  };

  // Test releasing to the front span (verifies it is not demoted to the back).
  test_release_keeps_priority(/*release_to_front=*/true);

  // Test releasing to the back span (verifies it is not promoted to the front).
  test_release_keeps_priority(/*release_to_front=*/false);
}

// Confirms that hugepage occupancy is taken into account when prioritizing
// spans, and that a span's hugepage occupancy is set on populate and refreshed
// by frees, but not by allocations from an existing span.
TEST_P(CentralFreeListTest, HugepageOccupancyPrioritization) {
#if ABSL_HAVE_HWADDRESS_SANITIZER
  GTEST_SKIP()
      << "Skipping under HWASan, which uses the top bits of the pointer.";
#endif

  if (std::get<1>(GetParam()) ==
      CflHugepageOccupancyPrioritization::kDisabled) {
    GTEST_SKIP() << "Hugepage occupancy prioritization is disabled.";
  }

  TypeParam e(std::get<0>(GetParam()).size, std::get<0>(GetParam()).bytes,
              std::get<0>(GetParam()).num_to_move, std::get<1>(GetParam()));

  const size_t n = e.objects_per_span();
  const Length pages_per_span =
      e.forwarder().class_to_pages(TypeParam::kSizeClass);
  if (n < 3 || pages_per_span >= kPagesPerHugePage) {
    GTEST_SKIP() << "Needs spans of 3+ objects, smaller than a hugepage.";
  }
  const Length kFull = kPagesPerHugePage;
  // A hugepage holds at least the span.
  const Length kLight = std::max(kPagesPerHugePage / 4, pages_per_span);

  // Allocates the rest of `span`, which must serve every allocation.
  auto fill = [&](std::vector<void*>& objects, Span* span) {
    while (objects.size() < n) {
      objects.push_back(AllocateOne(e));
      EXPECT_EQ(e.forwarder().MapObjectToSpan(objects.back()), span);
    }
  };

  // Occupancy and utilization are weighed together, starting on Populate:
  // `light` populated with multiple objects on a lightly used hugepage still
  // loses to `full` with one allocated object.
  e.forwarder().set_default_hugepage_used_pages(kFull);
  std::vector<void*> full = AllocateFullSpan(e);
  e.forwarder().set_default_hugepage_used_pages(kLight);
  std::vector<void*> light =
      PopulateSpan(e, std::min(n - 1, kMaxObjectsToMove));
  Span* full_span = e.forwarder().MapObjectToSpan(full[0]);
  Span* light_span = e.forwarder().MapObjectToSpan(light[0]);
  ASSERT_NE(full_span, light_span);
  ReleaseDownTo(e, full, 1);
  fill(full, full_span);
  fill(light, light_span);

  // Likewise, `full` populated on a full hugepage beats `light` even when
  // `full` is the least utilized span and `light` the most.
  ReleaseDownTo(e, full, 0);
  e.forwarder().set_default_hugepage_used_pages(kFull);
  full = PopulateSpan(e, 1);
  full_span = e.forwarder().MapObjectToSpan(full[0]);
  ASSERT_NE(full_span, light_span);
  ReleaseDownTo(e, light, n - 1);
  fill(full, full_span);

  // Allocating from a span does not refresh its hugepage occupancy: `light`
  // still loses after its hugepage filled up.
  ReleaseDownTo(e, light, n - 2);
  e.forwarder().SetHugepageUsedPages(light_span, kFull);
  light.push_back(AllocateOne(e));
  ReleaseDownTo(e, full, 1);
  fill(full, full_span);

  // Releasing an object to it does, and the allocation that follows keeps
  // that occupancy although the hugepage emptied again: `light` now counts as
  // being on a full hugepage, where the more utilized span wins.
  ReleaseDownTo(e, light, n - 2);
  e.forwarder().SetHugepageUsedPages(light_span, kLight);
  light.push_back(AllocateOne(e));
  ReleaseDownTo(e, full, 1);
  fill(light, light_span);

  // Releasing an object to a full span, which is on no list, also refreshes
  // its hugepage occupancy.
  ReleaseDownTo(e, light, n - 1);
  fill(full, full_span);

  // A smaller difference in occupancy does not decide by itself: with its
  // hugepage one page short of full, `light` wins as the more utilized span.
  // This takes spans with enough objects for the utilization difference to be
  // the larger of the two.  It takes more of them where hugepages have few
  // pages, as one page short of full is then a larger difference.
  const Length kNearlyFull = kPagesPerHugePage - Length(1);
  const bool few_pages_per_hugepage = kPagesPerHugePage < Length(10);
  const size_t min_objects = few_pages_per_hugepage ? 33 : 5;
  if (n >= min_objects) {
    e.forwarder().SetHugepageUsedPages(light_span, kNearlyFull);
    ReleaseDownTo(e, light, n - 2);
    light.push_back(AllocateOne(e));
    ReleaseDownTo(e, full, 1);
    fill(light, light_span);
  }

  ReleaseDownTo(e, light, 0);
  ReleaseDownTo(e, full, 0);
}

TEST_P(CentralFreeListTest, HookTracing) {
#if ABSL_HAVE_HWADDRESS_SANITIZER
  GTEST_SKIP()
      << "Skipping under HWASan, which uses the top bits of the pointer.";
#endif

  TypeParam e(std::get<0>(GetParam()).size, std::get<0>(GetParam()).bytes,
              std::get<0>(GetParam()).num_to_move, std::get<1>(GetParam()));

  static int insert_count = 0;
  static int remove_count = 0;
  insert_count = 0;
  remove_count = 0;
  auto insert_hook = [](size_t size_class, absl::Span<void*> batch) {
    insert_count += batch.size();
  };
  auto remove_hook = [](size_t size_class, absl::Span<void*> batch) {
    remove_count += batch.size();
  };

  EXPECT_TRUE(e.forwarder().insert_range_hooks_.Add(insert_hook));
  EXPECT_TRUE(e.forwarder().remove_range_hooks_.Add(remove_hook));

  void* batch[kMaxObjectsToMove];
  int got = e.central_freelist().RemoveRange(
      absl::MakeSpan(batch, std::min(size_t{1}, e.batch_size())));
  EXPECT_GT(got, 0);
  EXPECT_EQ(remove_count, got);

  e.central_freelist().InsertRange({batch, static_cast<size_t>(got)});
  EXPECT_EQ(insert_count, got);

  EXPECT_TRUE(e.forwarder().insert_range_hooks_.Remove(insert_hook));
  EXPECT_TRUE(e.forwarder().remove_range_hooks_.Remove(remove_hook));
}


TEST_P(CentralFreeListTest, SpanAllocationTracker) {
#if ABSL_HAVE_HWADDRESS_SANITIZER
  GTEST_SKIP()
      << "Skipping under HWASan, which uses the top bits of the pointer.";
#endif

  TypeParam e(std::get<0>(GetParam()).size, std::get<0>(GetParam()).bytes,
              std::get<0>(GetParam()).num_to_move, std::get<1>(GetParam()));

  const int objects_per_span = e.objects_per_span();
  if (objects_per_span == 1) return;

  constexpr int kNumSpans = 5;
  // Track objects allocated per span.
  absl::FixedArray<std::vector<void*>> objects(kNumSpans);
  void* batch[kMaxObjectsToMove];

  const size_t to_fetch = objects_per_span;
  // Allocate all objects from kNumSpans.
  for (int span = 0; span < kNumSpans; ++span) {
    size_t fetched = 0;
    while (fetched < to_fetch) {
      const size_t n = to_fetch - fetched;
      int got = e.central_freelist().RemoveRange(
          absl::MakeSpan(batch, std::min(n, e.batch_size())));
      for (int i = 0; i < got; ++i) {
        objects[span].push_back(batch[i]);
      }
      fetched += got;
    }
  }

  // Perform deallocations so that each span contains only one free object.
  for (int span = 0; span < kNumSpans; ++span) {
    batch[0] = objects[span][0];
    e.central_freelist().InsertRange({batch, 1});
    objects[span].erase(objects[span].begin(), objects[span].begin() + 1);
  }

  // Calculate the expected number of allocations served by 1 span. These all
  // come from the case where there are no non-empty spans and a new span has to
  // be allocated.
  int single_spans = objects_per_span / e.batch_size();
  if (objects_per_span % e.batch_size() != 0) {
    single_spans++;
  }
  single_spans *= kNumSpans;

  size_t max_lower_bound = 1 << (absl::bit_width<size_t>(kNumSpans) - 1);
  size_t max_upper_bound = max_lower_bound * 2;

  // Check txt stats
  int got = e.central_freelist().RemoveRange(absl::MakeSpan(batch, kNumSpans));
  EXPECT_EQ(got, kNumSpans);
  std::string buffer = PrintToString(1024 * 1024, [&](Printer& printer) {
    e.central_freelist().PrintNumSpansUsed(printer);
  });
  EXPECT_THAT(
      buffer,
      testing::AllOf(
          testing::HasSubstr(absl::StrFormat("%v :        1", max_lower_bound)),
          testing::ContainsRegex(absl::StrFormat("1 : *%v, ", single_spans))));

  // Check pbtxt stats
  std::string buffer_pbtxt =
      PrintToString(1024 * 1024, [&](PbtxtRegion& region) {
        e.central_freelist().PrintNumSpansUsedInPbtxt(region);
      });
  EXPECT_THAT(buffer_pbtxt,
              testing::AllOf(testing::HasSubstr(absl::StrFormat(
                                 "{ lower_bound: %v upper_bound: %v value: 1}",
                                 max_lower_bound, max_upper_bound)),
                             testing::HasSubstr(absl::StrFormat(
                                 "{ lower_bound: 1 upper_bound: 2 value: %v}",
                                 single_spans))));
}

TEST_P(CentralFreeListTest, SameSpans) {
  const int num_to_move = std::get<0>(GetParam()).num_to_move;
  TypeParam e(std::get<0>(GetParam()).size, std::get<0>(GetParam()).bytes,
              num_to_move, std::get<1>(GetParam()));

  // Roundtrip a batch.
  void* batch[kMaxObjectsToMove];
  const int got =
      e.central_freelist().RemoveRange(absl::MakeSpan(batch, num_to_move));
  ASSERT_GT(got, 0);

  Span* spans[kMaxObjectsToMove];
  e.forwarder().MapObjectsToSpans(absl::MakeSpan(batch, got), spans,
                                  e.kSizeClass);
  absl::flat_hash_set<Span*> pseudo_spans;
  for (int i = 0; i < got; ++i) {
    pseudo_spans.insert(spans[i]);
  }

  e.central_freelist().InsertRange(absl::MakeSpan(batch, got));

  // Check the stats after the first insertion.
  {
    std::string expected_stats =
        absl::StrFormat("class %3d [ %8zu bytes ] :", e.kSizeClass,
                        std::get<0>(GetParam()).size);
    for (int i = 0; i < CentralFreeList::kSameSpanBucketCapacity; ++i) {
      const bool first_batch = e.objects_per_span() > 1 &&
                               i == absl::bit_width(static_cast<unsigned int>(
                                        got - pseudo_spans.size()));
      const int count = first_batch ? 1 : 0;
      absl::StrAppendFormat(&expected_stats, " %6d", count);
    }
    absl::StrAppend(&expected_stats, "\n");

    std::string buffer = PrintToString(1024 * 1024, [&](Printer& printer) {
      e.central_freelist().PrintSameSpanStats(printer);
    });
    EXPECT_EQ(buffer, expected_stats) << got;
  }
  {
    std::string expected_pbtxt = "";
    if (e.objects_per_span() > 1) {
      int same_span_val = got - pseudo_spans.size();
      int bucket = absl::bit_width(static_cast<unsigned int>(same_span_val));
      int lower_bound = bucket == 0 ? 0 : (1 << (bucket - 1));
      int upper_bound = bucket == 0 ? 0 : ((1 << bucket) - 1);
      expected_pbtxt = absl::StrFormat(
          " same_span_stats { lower_bound: %d upper_bound: %d value: 1}",
          lower_bound, upper_bound);
    }

    std::string buffer_pbtxt =
        PrintToString(1024 * 1024, [&](PbtxtRegion& region) {
          e.central_freelist().PrintSameSpanStatsInPbtxt(region);
        });
    EXPECT_EQ(buffer_pbtxt, expected_pbtxt) << got;
  }
}

TEST_P(CentralFreeListTest, MultipleSpans) {
#if ABSL_HAVE_HWADDRESS_SANITIZER
  GTEST_SKIP()
      << "Skipping under HWASan, which uses the top bits of the pointer.";
#endif

  TypeParam e(std::get<0>(GetParam()).size, std::get<0>(GetParam()).bytes,
              std::get<0>(GetParam()).num_to_move, std::get<1>(GetParam()));
  std::vector<void*> all_objects;
  constexpr size_t kNumSpans = 10;

  // Request kNumSpans spans.
  void* batch[kMaxObjectsToMove];
  ASSERT_GT(e.objects_per_span(), 0);
  const int num_objects_to_fetch = kNumSpans * e.objects_per_span();
  int total_fetched = 0;
  while (total_fetched < num_objects_to_fetch) {
    size_t n = num_objects_to_fetch - total_fetched;
    int got = e.central_freelist().RemoveRange(
        absl::MakeSpan(batch, std::min(n, e.batch_size())));
    for (int i = 0; i < got; ++i) {
      all_objects.push_back(batch[i]);
    }
    total_fetched += got;
  }

  // We should have kNumSpans spans in the histogram with number of
  // allocated objects equal to e.objects_per_span() (i.e. in the last
  // bucket). Rest of the buckets should be empty.
  const int expected_bitwidth = absl::bit_width(e.objects_per_span());
  // Skip the check for objects_per_span = 1 since such spans skip most of the
  // central freelist's logic.
  if (e.objects_per_span() != 1) {
    EXPECT_EQ(e.central_freelist().NumSpansWith(expected_bitwidth), kNumSpans);
  }
  for (int i = 1; i < expected_bitwidth; ++i) {
    EXPECT_EQ(e.central_freelist().NumSpansWith(i), 0);
  }

  // Skip the check for objects_per_span = 1 since such spans skip most of the
  // central freelist's logic.
  if (e.objects_per_span() != 1) {
    SpanStats stats = e.central_freelist().GetSpanStats();
    EXPECT_EQ(stats.num_spans_requested, kNumSpans);
    EXPECT_EQ(stats.num_spans_returned, 0);
  }

  EXPECT_EQ(all_objects.size(), num_objects_to_fetch);

  // Shuffle
  absl::BitGen rng;
  std::shuffle(all_objects.begin(), all_objects.end(), rng);

  // Return all
  int total_returned = 0;
  while (total_returned < num_objects_to_fetch) {
    uint64_t size_to_pop =
        std::min(all_objects.size() - total_returned, e.batch_size());
    for (int i = 0; i < size_to_pop; ++i) {
      batch[i] = all_objects[i + total_returned];
    }
    total_returned += size_to_pop;
    e.central_freelist().InsertRange({batch, size_to_pop});
    // sanity check
    if (e.objects_per_span() != 1 && total_returned < num_objects_to_fetch) {
      SpanStats stats = e.central_freelist().GetSpanStats();
      EXPECT_GT(stats.num_spans_requested, stats.num_spans_returned);
      EXPECT_NE(stats.obj_capacity, 0);
      // Total spans recorded in the histogram must be equal to the number of
      // live spans.
      size_t spans_in_histogram = 0;
      for (int i = 1; i <= absl::bit_width(e.objects_per_span()); ++i) {
        spans_in_histogram += e.central_freelist().NumSpansWith(i);
      }
      EXPECT_EQ(spans_in_histogram, stats.num_live_spans());
    }
  }

  SpanStats stats = e.central_freelist().GetSpanStats();
  EXPECT_EQ(stats.num_spans_requested, stats.num_spans_returned);
  // Since no span is live, histogram must be empty.
  for (int i = 1; i <= absl::bit_width(e.objects_per_span()); ++i) {
    EXPECT_EQ(e.central_freelist().NumSpansWith(i), 0);
  }
  EXPECT_EQ(stats.obj_capacity, 0);
}

TEST_P(CentralFreeListTest, PassSpanDensityToPageheap) {
#if ABSL_HAVE_HWADDRESS_SANITIZER
  GTEST_SKIP()
      << "Skipping under HWASan, which uses the top bits of the pointer.";
#endif

  TypeParam e(std::get<0>(GetParam()).size, std::get<0>(GetParam()).bytes,
              std::get<0>(GetParam()).num_to_move, std::get<1>(GetParam()));
  ASSERT_GE(e.objects_per_span(), 1);
  auto test_function = [&](size_t num_objects,
                           AccessDensityPrediction density) {
    std::vector<void*> objects(e.objects_per_span());
    EXPECT_CALL(e.forwarder(), AllocateSpan(testing::_, testing::_, testing::_))
        .Times(1);
    const size_t to_fetch = std::min(e.objects_per_span(), e.batch_size());
    const size_t fetched =
        e.central_freelist().RemoveRange(absl::MakeSpan(&objects[0], to_fetch));
    size_t returned = 0;
    while (returned < fetched) {
      EXPECT_CALL(e.forwarder(),
                  DeallocateSpans(testing::_, testing::_, testing::_))
          .Times(1);
      const size_t to_return = std::min(fetched - returned, e.batch_size());
      e.central_freelist().InsertRange({&objects[returned], to_return});
      returned += to_return;
    }
  };
  test_function(1, AccessDensityPrediction::kDense);
  test_function(e.objects_per_span(), AccessDensityPrediction::kDense);
}

// Concurrently removes and inserts objects from several threads so that spans
// are shared between threads. InsertRange maps objects to indices outside of
// the CentralFreeList lock, which reads Span metadata (first_page_) while other
// threads mutate the span's freelist under the lock. Under TSan this checks
// that the unlocked reads never share a memory location with locked writes
// (b/582305627).
TEST_P(CentralFreeListTest, ConcurrentRemoveAndInsert) {
#if ABSL_HAVE_HWADDRESS_SANITIZER
  GTEST_SKIP()
      << "Skipping under HWASan, which uses the top bits of the pointer.";
#endif

  TypeParam e(std::get<0>(GetParam()).size, std::get<0>(GetParam()).bytes,
              std::get<0>(GetParam()).num_to_move, std::get<1>(GetParam()));
  constexpr int kThreads = 4;
  constexpr int kIterations = 200;

  std::atomic<int> failed_removes{0};
  std::vector<std::thread> threads;
  threads.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&e, &failed_removes]() {
      void* batch[kMaxObjectsToMove];
      for (int i = 0; i < kIterations; ++i) {
        const int got = e.central_freelist().RemoveRange(
            absl::MakeSpan(batch, e.batch_size()));
        if (got <= 0) {
          failed_removes.fetch_add(1, std::memory_order_relaxed);
          continue;
        }
        e.central_freelist().InsertRange(
            absl::MakeSpan(batch, static_cast<size_t>(got)));
      }
    });
  }
  for (std::thread& t : threads) {
    t.join();
  }

  EXPECT_EQ(failed_removes.load(std::memory_order_relaxed), 0);
  // Single-object spans skip most of the central freelist's logic.
  if (e.objects_per_span() != 1) {
    const SpanStats stats = e.central_freelist().GetSpanStats();
    EXPECT_EQ(stats.num_spans_requested, stats.num_spans_returned);
    EXPECT_EQ(stats.obj_capacity, 0);
  }
}

void ReturnObjectsInBatches(TypeParam& e, absl::Span<void*> objects) {
  size_t returned = 0;
  while (returned < objects.size()) {
    const size_t n = std::min(objects.size() - returned, e.batch_size());
    e.central_freelist().InsertRange(objects.subspan(returned, n));
    returned += n;
  }
}

std::vector<void*> FetchObjectsInBatches(TypeParam& e, size_t count) {
  std::vector<void*> objects;
  objects.reserve(count);
  void* batch[kMaxObjectsToMove];
  while (objects.size() < count) {
    const size_t n = std::min(count - objects.size(), e.batch_size());
    const int got = e.central_freelist().RemoveRange(absl::MakeSpan(batch, n));
    TC_CHECK_GT(got, 0);
    objects.insert(objects.end(), batch, batch + got);
  }
  return objects;
}

TEST_P(CentralFreeListTest, SubspanSubreleaseReclaimsFreeHardwarePages) {
#if ABSL_HAVE_HWADDRESS_SANITIZER
  GTEST_SKIP()
      << "Skipping under HWASan, which uses the top bits of the pointer.";
#endif

  const SizeClassInfo info = std::get<0>(GetParam());
  TypeParam e(info.size, info.bytes, info.num_to_move, std::get<1>(GetParam()));
  if (e.objects_per_span() <= 1) {
    GTEST_SKIP() << "Single-object spans skip CentralFreeList.";
  }

  const Span::BitmapMode mode =
      central_freelist_internal::CentralFreeListTestPeer::bitmap_mode(
          e.central_freelist());
  const Length pages_per_span =
      central_freelist_internal::CentralFreeListTestPeer::pages_per_span(
          e.central_freelist());
  const size_t hw_page_size = e.forwarder().HardwarePageSize();

  std::vector<void*> objects = FetchObjectsInBatches(e, e.objects_per_span());
  ASSERT_EQ(objects.size(), e.objects_per_span());

  // Keep the last object live and fill it with a distinct non-zero pattern.
  // Because FakeStaticForwarder zeroes every released hardware page, any
  // overlap with the live object or outline bitmap is detected immediately.
  void* live_obj = objects.back();
  memset(live_obj, 0xA5, info.size);
  objects.pop_back();
  ReturnObjectsInBatches(e, absl::MakeSpan(objects));

  // If hugepage occupancy prioritization is enabled, put the span on a low-
  // occupancy hugepage so it resides in the tail priority list.
  Span* span = e.forwarder().MapObjectToSpan(live_obj);
  ASSERT_NE(span, nullptr);
  if (std::get<1>(GetParam()) == CflHugepageOccupancyPrioritization::kEnabled) {
    e.forwarder().SetHugepageUsedPages(
        span, std::min(pages_per_span, kPagesPerHugePage));
    // Re-insert one object to refresh the span's priority list index.
    void* tmp = nullptr;
    ASSERT_EQ(e.central_freelist().RemoveRange(absl::MakeSpan(&tmp, 1)), 1);
    e.central_freelist().InsertRange(absl::MakeSpan(&tmp, 1));
  }

  const size_t usable_bytes = Span::UsableSubspanBytes(
      pages_per_span, e.objects_per_span(), mode, hw_page_size);
  const size_t released = e.central_freelist().SubreleaseStrandedSpans(64);
  EXPECT_EQ(e.central_freelist().SubspanUnmappedBytes(), released);
  EXPECT_EQ(e.forwarder().subspan_released_bytes(), released);

  if (mode != Span::BitmapMode::kDisabled && usable_bytes > 0 &&
      e.central_freelist().NumSpansInList(SpanPriority::kNumLists - 1) > 0) {
    const uintptr_t span_start =
        reinterpret_cast<uintptr_t>(span->start_address());
    const uintptr_t live_offset =
        reinterpret_cast<uintptr_t>(live_obj) - span_start;
    if (live_offset >= hw_page_size) {
      EXPECT_GT(released, 0);
    }
  }

  // Verify the live object was not touched by sub-span release.
  const unsigned char* bytes = static_cast<const unsigned char*>(live_obj);
  for (size_t i = 0; i < info.size; ++i) {
    ASSERT_EQ(bytes[i], 0xA5) << "Corrupted live object byte " << i;
  }

  // A second immediate sweep must be a no-op (subspan_purged_ skips the span).
  EXPECT_EQ(e.central_freelist().SubreleaseStrandedSpans(64), 0);

  // Reallocate all free objects from the span and return everything.
  std::vector<void*> reallocated =
      FetchObjectsInBatches(e, e.objects_per_span() - 1);
  for (void* p : reallocated) {
    memset(p, 0x5A, info.size);
  }
  reallocated.push_back(live_obj);
  ReturnObjectsInBatches(e, absl::MakeSpan(reallocated));
  EXPECT_EQ(e.central_freelist().length(), 0);
  EXPECT_EQ(e.central_freelist().GetSpanStats().num_live_spans(), 0);
}

TEST(CentralFreeListSubspanTest, RespectsUnbrokenHugepageAndFailureRecovery) {
#if ABSL_HAVE_HWADDRESS_SANITIZER
  GTEST_SKIP()
      << "Skipping under HWASan, which uses the top bits of the pointer.";
#endif

  // Choose a valid size class whose span spans multiple hardware pages and uses
  // a dynamic bitmap.
  const size_t hw_page_size = FakeStaticForwarder().HardwarePageSize();
  const SizeClassInfo* chosen = nullptr;
  for (size_t i = 1; i < kSizeClasses.classes.size(); ++i) {
    const auto& c = kSizeClasses.classes[i];
    if (c.size == 0) continue;
    const Length pages = BytesToLengthCeil(c.bytes);
    const auto [ops, mode] =
        Span::CalcBitmapInfo(/*use_bitmap_for_small=*/true, pages, c.size);
    if (ops >= 4 && mode != Span::BitmapMode::kDisabled &&
        Span::UsableSubspanBytes(pages, ops, mode, hw_page_size) >=
            2 * hw_page_size) {
      chosen = &c;
      break;
    }
  }
  if (chosen == nullptr) {
    GTEST_SKIP() << "No multi-hardware-page bitmap size class available.";
  }

  TypeParam e(chosen->size, chosen->bytes, chosen->num_to_move,
              CflHugepageOccupancyPrioritization::kDisabled);
  if (central_freelist_internal::CentralFreeListTestPeer::bitmap_mode(
          e.central_freelist()) == Span::BitmapMode::kDisabled) {
    GTEST_SKIP() << "Dynamic bitmap disabled by environment/experiment.";
  }

  // Place each span on its own 2 MiB hugepage so marking unbroken_span as
  // unbroken never shares a hugepage with broken_span in ineligible_hps.
  e.forwarder().set_align_spans_to_hugepage(true);

  // Allocate two full spans, keep 1 object per span live.
  std::vector<void*> all = FetchObjectsInBatches(e, 2 * e.objects_per_span());
  absl::flat_hash_map<Span*, std::vector<void*>> by_span;
  for (void* p : all) {
    by_span[e.forwarder().MapObjectToSpan(p)].push_back(p);
  }
  ASSERT_EQ(by_span.size(), 2);
  auto it = by_span.begin();
  Span* unbroken_span = it->first;
  void* live_unbroken = it->second.back();
  it->second.pop_back();
  ++it;
  Span* broken_span = it->first;
  void* live_broken = it->second.back();
  it->second.pop_back();
  ASSERT_NE(HugePageContaining(unbroken_span->first_page()),
            HugePageContaining(broken_span->first_page()));

  memset(live_unbroken, 0x33, chosen->size);
  memset(live_broken, 0x44, chosen->size);

  e.forwarder().SetHugepageBroken(unbroken_span, false);
  e.forwarder().SetHugepageBroken(broken_span, true);

  for (auto& [sp, objs] : by_span) {
    ReturnObjectsInBatches(e, absl::MakeSpan(objs));
  }

  // First sweep with simulated release failure: nothing released, purged bit
  // must stay clear so retry succeeds, and a failing span is tried at most once
  // per sweep (no 64x retry storm).
  e.forwarder().set_fail_subspan_release(true);
  EXPECT_EQ(e.central_freelist().SubreleaseStrandedSpans(64), 0);
  EXPECT_EQ(e.central_freelist().SubspanUnmappedBytes(), 0);
  EXPECT_EQ(e.forwarder().subspan_release_attempts(), 1);
  e.forwarder().set_fail_subspan_release(false);

  // Second sweep: unbroken_span is skipped, broken_span is released.
  const size_t first_released =
      e.central_freelist().SubreleaseStrandedSpans(64);
  EXPECT_GT(first_released, 0);
  // Repeating while unbroken_span is still unbroken releases nothing further.
  EXPECT_EQ(e.central_freelist().SubreleaseStrandedSpans(64), 0);

  // If hardware page size exceeds kPageSize (e.g. 8/32 KiB builds on 64 KiB
  // ARM64), sub-span subrelease must be a no-op with zero release attempts.
  e.forwarder().SetHugepageBroken(unbroken_span, true);
  const size_t attempts_before_large_hw =
      e.forwarder().subspan_release_attempts();
  e.forwarder().set_hw_page_size(kPageSize * 2);
  EXPECT_EQ(e.central_freelist().SubreleaseStrandedSpans(64), 0);
  EXPECT_EQ(e.forwarder().subspan_release_attempts(), attempts_before_large_hw);
  e.forwarder().set_hw_page_size(hw_page_size);

  // A zero byte budget releases nothing.
  EXPECT_EQ(e.central_freelist().SubreleaseStrandedSpans(64, /*max_bytes=*/0),
            0);

  // Once unbroken_span's hugepage breaks, the next sweep reclaims it too.
  const size_t second_released =
      e.central_freelist().SubreleaseStrandedSpans(64);
  EXPECT_GT(second_released, 0);
  EXPECT_EQ(e.central_freelist().SubspanUnmappedBytes(),
            first_released + second_released);

  // Live objects on both spans must be untouched.
  for (size_t i = 0; i < chosen->size; ++i) {
    ASSERT_EQ(static_cast<unsigned char*>(live_unbroken)[i], 0x33);
    ASSERT_EQ(static_cast<unsigned char*>(live_broken)[i], 0x44);
  }

  void* final_live[2] = {live_unbroken, live_broken};
  ReturnObjectsInBatches(e, absl::MakeSpan(final_live, 2));
  EXPECT_EQ(e.central_freelist().length(), 0);
  EXPECT_EQ(e.central_freelist().GetSpanStats().num_live_spans(), 0);
}

TEST(CentralFreeListSubspanTest, InterleavingLockDropScenarios) {
#if ABSL_HAVE_HWADDRESS_SANITIZER
  GTEST_SKIP()
      << "Skipping under HWASan, which uses the top bits of the pointer.";
#endif

  const size_t hw_page_size = FakeStaticForwarder().HardwarePageSize();
  const SizeClassInfo* chosen = nullptr;
  for (size_t i = 1; i < kSizeClasses.classes.size(); ++i) {
    const auto& c = kSizeClasses.classes[i];
    if (c.size == 0) continue;
    const Length pages = BytesToLengthCeil(c.bytes);
    const auto [ops, mode] =
        Span::CalcBitmapInfo(/*use_bitmap_for_small=*/true, pages, c.size);
    if (ops >= 8 && mode != Span::BitmapMode::kDisabled &&
        Span::UsableSubspanBytes(pages, ops, mode, hw_page_size) >=
            2 * hw_page_size) {
      chosen = &c;
      break;
    }
  }
  if (chosen == nullptr) {
    GTEST_SKIP() << "No suitable multi-hardware-page bitmap size class.";
  }

  // Scenario 1: Concurrent InsertRange frees the LAST live object on the span
  // while lock_ is dropped inside ReleaseSubspanPages. The reservation must
  // keep the span alive during MADV_DONTNEED and SubreleaseStrandedSpans must
  // deallocate the now-empty span after reacquiring lock_.
  {
    TypeParam e(chosen->size, chosen->bytes, chosen->num_to_move,
                CflHugepageOccupancyPrioritization::kDisabled);
    if (central_freelist_internal::CentralFreeListTestPeer::bitmap_mode(
            e.central_freelist()) == Span::BitmapMode::kDisabled) {
      GTEST_SKIP() << "Dynamic bitmap disabled by environment/experiment.";
    }
    std::vector<void*> objs = FetchObjectsInBatches(e, e.objects_per_span());
    void* live = objs.back();
    objs.pop_back();
    memset(live, 0x77, chosen->size);
    ReturnObjectsInBatches(e, absl::MakeSpan(objs));

    bool freed_during_release = false;
    e.forwarder().set_on_subspan_release([&](void*, size_t) {
      if (!freed_during_release) {
        freed_during_release = true;
        e.central_freelist().InsertRange(absl::MakeSpan(&live, 1));
        // Span must still be pinned alive by our reservation while unlocked.
        EXPECT_EQ(e.central_freelist().GetSpanStats().num_live_spans(), 1);
      }
    });

    EXPECT_GT(e.central_freelist().SubreleaseStrandedSpans(64), 0);
    EXPECT_TRUE(freed_during_release);
    // Once unreserved, the empty span must have been returned to the page heap.
    EXPECT_EQ(e.central_freelist().GetSpanStats().num_live_spans(), 0);
    EXPECT_EQ(e.central_freelist().length(), 0);
  }

  // Scenario 2: Concurrent RemoveRange pops ALL remaining non-reserved free
  // objects on the span while lock_ is dropped (temporarily emptying the span's
  // freelist and removing it from nonempty_).
  {
    TypeParam e(chosen->size, chosen->bytes, chosen->num_to_move,
                CflHugepageOccupancyPrioritization::kDisabled);
    std::vector<void*> objs = FetchObjectsInBatches(e, e.objects_per_span());
    void* live = objs.back();
    objs.pop_back();
    memset(live, 0x88, chosen->size);
    ReturnObjectsInBatches(e, absl::MakeSpan(objs));

    std::vector<void*> popped_during_release;
    bool popped = false;
    e.forwarder().set_on_subspan_release([&](void*, size_t) {
      if (!popped) {
        popped = true;
        // Pop up to objects_per_span - 1 objects; RemoveRange may allocate a
        // fresh span if the remaining unreserved objects on this span run out,
        // which also exercises full-span removal during the unlocked window.
        void* batch[kMaxObjectsToMove];
        const int got = e.central_freelist().RemoveRange(
            absl::MakeSpan(batch, std::min<size_t>(e.batch_size(), 8)));
        EXPECT_GT(got, 0);
        popped_during_release.insert(popped_during_release.end(), batch,
                                     batch + got);
      }
    });

    EXPECT_GT(e.central_freelist().SubreleaseStrandedSpans(64), 0);
    EXPECT_TRUE(popped);
    for (size_t i = 0; i < chosen->size; ++i) {
      ASSERT_EQ(static_cast<unsigned char*>(live)[i], 0x88);
    }
    popped_during_release.push_back(live);
    ReturnObjectsInBatches(e, absl::MakeSpan(popped_during_release));
    EXPECT_EQ(e.central_freelist().GetSpanStats().num_live_spans(), 0);
    EXPECT_EQ(e.central_freelist().length(), 0);
  }
}

TEST(CentralFreeListSubspanTest, ConcurrentSubreleaseWithAllocAndFree) {
#if ABSL_HAVE_HWADDRESS_SANITIZER
  GTEST_SKIP()
      << "Skipping under HWASan, which uses the top bits of the pointer.";
#endif

  const size_t hw_page_size = FakeStaticForwarder().HardwarePageSize();
  const SizeClassInfo* chosen = nullptr;
  for (size_t i = 1; i < kSizeClasses.classes.size(); ++i) {
    const auto& c = kSizeClasses.classes[i];
    if (c.size == 0) continue;
    const Length pages = BytesToLengthCeil(c.bytes);
    const auto [ops, mode] =
        Span::CalcBitmapInfo(/*use_bitmap_for_small=*/true, pages, c.size);
    if (ops >= 8 && mode != Span::BitmapMode::kDisabled &&
        Span::UsableSubspanBytes(pages, ops, mode, hw_page_size) >=
            2 * hw_page_size) {
      chosen = &c;
      break;
    }
  }
  if (chosen == nullptr) {
    GTEST_SKIP() << "No suitable multi-hardware-page bitmap size class.";
  }

  TypeParam e(chosen->size, chosen->bytes, chosen->num_to_move,
              CflHugepageOccupancyPrioritization::kDisabled);
  std::atomic<bool> stop{false};
  std::atomic<size_t> total_swept{0};

  // Two concurrent background sweepers racing against each other and workers.
  std::vector<std::thread> sweepers;
  for (int s = 0; s < 2; ++s) {
    sweepers.emplace_back([&]() {
      while (!stop.load(std::memory_order_relaxed)) {
        total_swept.fetch_add(e.central_freelist().SubreleaseStrandedSpans(8),
                              std::memory_order_relaxed);
      }
    });
  }

  // Four worker threads allocating, stamping, verifying, and freeing objects.
  std::vector<std::thread> workers;
  for (int w = 0; w < 4; ++w) {
    workers.emplace_back([&, w]() {
      const unsigned char tag = static_cast<unsigned char>(0xC0 + w);
      std::vector<void*> held;
      void* batch[kMaxObjectsToMove];
      for (int iter = 0; iter < 150; ++iter) {
        const size_t n = std::min<size_t>(e.batch_size(), 16);
        const int got =
            e.central_freelist().RemoveRange(absl::MakeSpan(batch, n));
        ASSERT_GT(got, 0);
        for (int i = 0; i < got; ++i) {
          memset(batch[i], tag, chosen->size);
          held.push_back(batch[i]);
        }
        // Keep 1 object per ~span alive briefly so spans land in tail list.
        if (held.size() > e.objects_per_span()) {
          std::vector<void*> to_free;
          const size_t release_n = held.size() - 2;
          to_free.assign(held.end() - release_n, held.end());
          held.resize(held.size() - release_n);
          for (void* p : to_free) {
            ASSERT_EQ(static_cast<unsigned char*>(p)[0], tag);
            ASSERT_EQ(static_cast<unsigned char*>(p)[chosen->size - 1], tag);
          }
          ReturnObjectsInBatches(e, absl::MakeSpan(to_free));
        }
      }
      for (void* p : held) {
        ASSERT_EQ(static_cast<unsigned char*>(p)[0], tag);
        ASSERT_EQ(static_cast<unsigned char*>(p)[chosen->size - 1], tag);
      }
      ReturnObjectsInBatches(e, absl::MakeSpan(held));
    });
  }

  for (std::thread& t : workers) {
    t.join();
  }
  stop.store(true, std::memory_order_relaxed);
  for (std::thread& t : sweepers) {
    t.join();
  }

  EXPECT_EQ(e.central_freelist().length(), 0);
  EXPECT_EQ(e.central_freelist().GetSpanStats().num_live_spans(), 0);
}
INSTANTIATE_TEST_SUITE_P(
    CentralFreeList, CentralFreeListTest,
    testing::Combine(
        // We skip the first size class since it is set to 0.
        testing::ValuesIn(kSizeClasses.classes.begin() + 1,
                          kSizeClasses.classes.end()),
        testing::Values(CflHugepageOccupancyPrioritization::kDisabled,
                        CflHugepageOccupancyPrioritization::kEnabled)));

}  // namespace
}  // namespace tcmalloc_internal
}  // namespace tcmalloc

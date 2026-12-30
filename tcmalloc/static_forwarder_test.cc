// Copyright 2026 The TCMalloc Authors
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

#include "tcmalloc/static_forwarder.h"

#include <stddef.h>
#include <stdint.h>

#include <algorithm>
#include <array>
#include <new>
#include <random>
#include <variant>
#include <vector>

#include "gtest/gtest.h"
#include "fuzztest/fuzztest.h"
#include "absl/algorithm/container.h"
#include "absl/base/attributes.h"
#include "absl/container/fixed_array.h"
#include "absl/strings/str_format.h"
#include "absl/types/span.h"
#include "tcmalloc/arena.h"
#include "tcmalloc/common.h"
#include "tcmalloc/experiment.h"
#include "tcmalloc/experiment_config.h"
#include "tcmalloc/huge_page_tracker.h"
#include "tcmalloc/huge_pages.h"
#include "tcmalloc/internal/logging.h"
#include "tcmalloc/pagemap.h"
#include "tcmalloc/pages.h"
#include "tcmalloc/parameters.h"
#include "tcmalloc/sizemap.h"
#include "tcmalloc/span.h"
#include "tcmalloc/static_vars.h"
#include "tcmalloc/stats.h"
#include "tcmalloc/testing/testutil.h"

namespace tcmalloc {
namespace tcmalloc_internal {
namespace {

// Stand-in for Static, so that allocations can be observed on an Arena that is
// not shared with the running allocator.
class FakeState {
 public:
  class FakePageMap {
   public:
    [[nodiscard]] void* GetHugepage(PageId) const { return nullptr; }
  };

  [[nodiscard]] Arena& arena() { return arena_; }
  [[nodiscard]] const FakePageMap& pagemap() const { return pagemap_; }

 private:
  Arena arena_;
  FakePageMap pagemap_;
};

ABSL_CONST_INIT FakeState fake_state;

using FakeForwarder = StaticForwarder<FakeState, fake_state>;
using ProdForwarder = StaticForwarder<Static, tc_globals>;

size_t TestBytes(const ArenaStats& stats) {
  return stats.bytes_allocated_per_type[static_cast<size_t>(ArenaAlloc::kTest)];
}

TEST(StaticForwarderTest, SizeMap) {
  tc_globals.InitIfNecessary();
  for (int size_class = 0; size_class < kNumClasses; ++size_class) {
    EXPECT_EQ(ProdForwarder::class_to_size(size_class),
              tc_globals.sizemap().class_to_size(size_class));
    EXPECT_EQ(ProdForwarder::num_objects_to_move(size_class),
              tc_globals.sizemap().num_objects_to_move(size_class));
  }
}

TEST(StaticForwarderTest, AllocUsesStateArena) {
  constexpr size_t kSize = 24;
  size_t total = 0;
  for (size_t alignment : {size_t{8}, size_t{64}, size_t{4096}}) {
    void* p = FakeForwarder::Alloc(ArenaAlloc::kTest, kSize,
                                   std::align_val_t{alignment});
    EXPECT_EQ(reinterpret_cast<uintptr_t>(p) % alignment, 0);
    total += kSize;
  }

  // Every byte allocated from fake_state's arena is accounted to the tag passed
  // to Alloc.
  const ArenaStats stats = fake_state.arena().stats();
  EXPECT_GE(TestBytes(stats), total);
  EXPECT_EQ(TestBytes(stats), stats.bytes_allocated);
}

TEST(StaticForwarderTest, AllocWithPageHeapLockHeld) {
  tc_globals.InitIfNecessary();
  constexpr size_t kSize = 16;
  const size_t before = TestBytes(tc_globals.arena().stats());

  // TransferCacheManager::Init allocates while holding pageheap_lock, so Alloc
  // must not acquire it.
  void* p;
  {
    PageHeapSpinLockHolder l;
    p = ProdForwarder::Alloc(ArenaAlloc::kTest, kSize, kAlignment);
  }
  EXPECT_EQ(reinterpret_cast<uintptr_t>(p) % static_cast<size_t>(kAlignment),
            0);
  EXPECT_GE(TestBytes(tc_globals.arena().stats()) - before, kSize);
}

TEST(StaticForwarderTest, AllocCpuCache) {
  tc_globals.InitIfNecessary();
  constexpr size_t kSize = 64;
  const ArenaStats before = tc_globals.arena().stats();

  void* p = ProdForwarder::AllocCpuCache(kSize, kAlignment);
  EXPECT_EQ(reinterpret_cast<uintptr_t>(p) % static_cast<size_t>(kAlignment),
            0);

  const ArenaStats after = tc_globals.arena().stats();
  constexpr size_t kCpuCache = static_cast<size_t>(ArenaAlloc::kCpuCache);
  EXPECT_GE(after.bytes_allocated_per_type[kCpuCache] -
                before.bytes_allocated_per_type[kCpuCache],
            kSize);
}

TEST(StaticForwarderTest, AllocReportedImpending) {
  tc_globals.InitIfNecessary();
  constexpr size_t kSize = 64;
  const ArenaStats before = tc_globals.arena().stats();

  void* p = ProdForwarder::AllocReportedImpending(kSize, kAlignment);
  EXPECT_EQ(reinterpret_cast<uintptr_t>(p) % static_cast<size_t>(kAlignment),
            0);

  // The allocation is accounted to kCpuCache, but bytes_allocated excludes
  // kSize, which the caller already reported via
  // ArenaUpdateAllocatedAndNonresident.
  const ArenaStats after = tc_globals.arena().stats();
  constexpr size_t kCpuCache = static_cast<size_t>(ArenaAlloc::kCpuCache);
  const size_t cpu_cache_bytes = after.bytes_allocated_per_type[kCpuCache] -
                                 before.bytes_allocated_per_type[kCpuCache];
  EXPECT_GE(cpu_cache_bytes, kSize);
  EXPECT_EQ(after.bytes_allocated - before.bytes_allocated,
            cpu_cache_bytes - kSize);
}

TEST(StaticForwarderTest, ArenaUpdateAllocatedAndNonresident) {
  tc_globals.InitIfNecessary();
  constexpr int64_t kBytes = 1 << 20;
  const ArenaStats before = tc_globals.arena().stats();

  ProdForwarder::ArenaUpdateAllocatedAndNonresident(kBytes, kBytes);
  ArenaStats stats = tc_globals.arena().stats();
  EXPECT_EQ(stats.bytes_allocated - before.bytes_allocated, kBytes);
  EXPECT_EQ(stats.bytes_nonresident - before.bytes_nonresident, kBytes);

  ProdForwarder::ArenaUpdateAllocatedAndNonresident(-kBytes, -kBytes);
  stats = tc_globals.arena().stats();
  EXPECT_EQ(stats.bytes_allocated, before.bytes_allocated);
  EXPECT_EQ(stats.bytes_nonresident, before.bytes_nonresident);
}

TEST(StaticForwarderTest, Accessors) {
  tc_globals.InitIfNecessary();
  EXPECT_EQ(ProdForwarder::reuse_size_classes(),
            Static::size_class_configuration() ==
                SizeClassConfiguration::kReuseRelaxedBelow64);
  EXPECT_EQ(&ProdForwarder::numa_topology(), &tc_globals.numa_topology());
  EXPECT_EQ(&ProdForwarder::sharded_transfer_cache(),
            &tc_globals.sharded_transfer_cache());
  EXPECT_EQ(&ProdForwarder::transfer_cache(), &tc_globals.transfer_cache());
  EXPECT_FALSE(ProdForwarder::UseGenericShardedCache());
  EXPECT_EQ(ProdForwarder::UseShardedCacheForLargeClassesOnly(),
            IsExperimentActive(
                Experiment::TEST_ONLY_TCMALLOC_SHARDED_TRANSFER_CACHE));
#ifndef TCMALLOC_INTERNAL_SMALL_BUT_SLOW
  // The sharded transfer cache captures its configuration during Init.  The
  // small-but-slow build has no sharded transfer cache.
  EXPECT_EQ(ProdForwarder::UseGenericShardedCache(),
            tc_globals.sharded_transfer_cache().UseGenericCache());
  EXPECT_EQ(ProdForwarder::UseShardedCacheForLargeClassesOnly(),
            tc_globals.sharded_transfer_cache().UseCacheForLargeClassesOnly());
#endif  // TCMALLOC_INTERNAL_SMALL_BUT_SLOW
  EXPECT_EQ(ProdForwarder::active_partitions(), tc_globals.active_partitions());
  EXPECT_EQ(ProdForwarder::multiple_non_numa_partitions(),
            Static::multiple_non_numa_partitions());
  EXPECT_EQ(ProdForwarder::HaveHooks(), Static::HaveHooks());
  EXPECT_EQ(&ProdForwarder::arena(), &tc_globals.arena());
}

TEST(StaticForwarderTest, PageMap) {
  tc_globals.InitIfNecessary();
  constexpr int kSizeClass = 1;
  const Length pages_per_span = ProdForwarder::class_to_pages(kSizeClass);
  const size_t objects_per_span =
      pages_per_span.in_bytes() / ProdForwarder::class_to_size(kSizeClass);
  Span* span =
      ProdForwarder::AllocateSpan(kSizeClass, objects_per_span, pages_per_span);
  ASSERT_NE(span, nullptr);
  const PageId p = span->first_page();
  const HugePage hp = HugePageContaining(p);

  EXPECT_EQ(ProdForwarder::GetHugepage(hp).Raw(),
            tc_globals.pagemap().GetHugepage(hp.first_page()));
  // HugepageUsedPages does not require pageheap_lock.  Hold it across both
  // reads anyway, so that no other thread can allocate from or free to this
  // hugepage between them.
  const PageTracker* tracker = ProdForwarder::GetHugepage(hp).Get();
  ASSERT_NE(tracker, nullptr);
  Length used, expected;
  {
    PageHeapSpinLockHolder l;
    used = ProdForwarder::HugepageUsedPages(p);
    expected = tracker->used_pages();
  }
  EXPECT_EQ(used, expected);
  EXPECT_GE(used, pages_per_span);
  {
    PageHeapSpinLockHolder l;
    EXPECT_TRUE(ProdForwarder::Ensure(Range(p, pages_per_span)));
  }

  ProdForwarder::DeallocateSpans(objects_per_span, pages_per_span,
                                 absl::MakeSpan(&span, 1));
}

TEST(StaticForwarderTest, HugepageUsedPagesWithoutTracker) {
  EXPECT_EQ(FakeForwarder::HugepageUsedPages(PageId(0)), kPagesPerHugePage);
}

TEST(StaticForwarderTest, Parameters) {
  EXPECT_EQ(ProdForwarder::back_size_threshold_bytes(),
            Parameters::back_size_threshold_bytes());
  EXPECT_EQ(ProdForwarder::back_small_allocations(),
            Parameters::back_small_allocations());
  EXPECT_EQ(ProdForwarder::background_release_rate(),
            Parameters::background_release_rate());
  EXPECT_EQ(ProdForwarder::enable_unfiltered_collapse(),
            Parameters::enable_unfiltered_collapse());
  EXPECT_EQ(ProdForwarder::filler_prefer_released_over_donated(),
            Parameters::filler_prefer_released_over_donated());
  EXPECT_EQ(ProdForwarder::filler_skip_subrelease_cold_long_interval(),
            Parameters::filler_skip_subrelease_cold_long_interval());
  EXPECT_EQ(ProdForwarder::filler_skip_subrelease_cold_short_interval(),
            Parameters::filler_skip_subrelease_cold_short_interval());
  EXPECT_EQ(ProdForwarder::filler_skip_subrelease_long_interval(),
            Parameters::filler_skip_subrelease_long_interval());
  EXPECT_EQ(ProdForwarder::filler_skip_subrelease_short_interval(),
            Parameters::filler_skip_subrelease_short_interval());
  EXPECT_EQ(ProdForwarder::hpaa_subrelease(), Parameters::hpaa_subrelease());
  EXPECT_EQ(ProdForwarder::huge_region_adaptive_release(),
            Parameters::huge_region_adaptive_release());
  EXPECT_EQ(ProdForwarder::madvise_cold_regions_nohugepage(),
            Parameters::madvise_cold_regions_nohugepage());
  EXPECT_EQ(ProdForwarder::per_cpu_caches_dynamic_slab_enabled(),
            Parameters::per_cpu_caches_dynamic_slab_enabled());
  EXPECT_EQ(ProdForwarder::per_cpu_caches_dynamic_slab_grow_threshold(),
            Parameters::per_cpu_caches_dynamic_slab_grow_threshold());
  EXPECT_EQ(ProdForwarder::per_cpu_caches_dynamic_slab_shrink_threshold(),
            Parameters::per_cpu_caches_dynamic_slab_shrink_threshold());
  EXPECT_EQ(ProdForwarder::preserve_donated_on_collapse(),
            Parameters::preserve_donated_on_collapse());
  EXPECT_EQ(ProdForwarder::release_max_filler_pages(),
            Parameters::release_max_filler_pages());
  EXPECT_EQ(ProdForwarder::release_partial_alloc_pages(),
            Parameters::release_partial_alloc_pages());
  EXPECT_EQ(ProdForwarder::subrelease_order_by_allocation_time(),
            Parameters::subrelease_order_by_allocation_time());
  EXPECT_EQ(ProdForwarder::subrelease_unbacked_hugepages(),
            Parameters::subrelease_unbacked_hugepages());
  EXPECT_EQ(ProdForwarder::track_broken_hugepages(),
            Parameters::track_broken_hugepages());
  EXPECT_EQ(ProdForwarder::fix_max_capacity_bug(),
            Parameters::fix_max_capacity_bug());
  EXPECT_EQ(
      ProdForwarder::min_free_pages_to_break_dense_hugepage(),
      std::clamp(BytesToLengthCeil(
                     Parameters::min_free_bytes_to_break_dense_hugepage()),
                 Length(1), kPagesPerHugePage));
  EXPECT_EQ(
      ProdForwarder::min_free_pages_to_break_sparse_hugepage(),
      std::clamp(BytesToLengthCeil(
                     Parameters::min_free_bytes_to_break_sparse_hugepage()),
                 Length(1), kPagesPerHugePage));

  const size_t initial_dense =
      Parameters::min_free_bytes_to_break_dense_hugepage();
  const size_t initial_sparse =
      Parameters::min_free_bytes_to_break_sparse_hugepage();

  TCMalloc_Internal_SetMinFreeBytesToBreakDenseHugepage(0);
  TCMalloc_Internal_SetMinFreeBytesToBreakSparseHugepage(0);
  EXPECT_EQ(TCMalloc_Internal_GetMinFreeBytesToBreakDenseHugepage(), 0);
  EXPECT_EQ(TCMalloc_Internal_GetMinFreeBytesToBreakSparseHugepage(), 0);
  EXPECT_EQ(ProdForwarder::min_free_pages_to_break_dense_hugepage(), Length(1));
  EXPECT_EQ(ProdForwarder::min_free_pages_to_break_sparse_hugepage(),
            Length(1));

  Parameters::set_min_free_bytes_to_break_dense_hugepage(1);
  Parameters::set_min_free_bytes_to_break_sparse_hugepage(kPageSize);
  EXPECT_EQ(ProdForwarder::min_free_pages_to_break_dense_hugepage(), Length(1));
  EXPECT_EQ(ProdForwarder::min_free_pages_to_break_sparse_hugepage(),
            Length(1));

  Parameters::set_min_free_bytes_to_break_dense_hugepage(7 * kPageSize + 1);
  Parameters::set_min_free_bytes_to_break_sparse_hugepage(8 * kPageSize);
  EXPECT_EQ(ProdForwarder::min_free_pages_to_break_dense_hugepage(), Length(8));
  EXPECT_EQ(ProdForwarder::min_free_pages_to_break_sparse_hugepage(),
            Length(8));
  EXPECT_EQ(TCMalloc_Internal_GetMinFreeBytesToBreakDenseHugepage(),
            7 * kPageSize + 1);
  EXPECT_EQ(TCMalloc_Internal_GetMinFreeBytesToBreakSparseHugepage(),
            8 * kPageSize);

  Parameters::set_min_free_bytes_to_break_dense_hugepage(kHugePageSize);
  Parameters::set_min_free_bytes_to_break_sparse_hugepage(2 * kHugePageSize);
  EXPECT_EQ(ProdForwarder::min_free_pages_to_break_dense_hugepage(),
            kPagesPerHugePage);
  EXPECT_EQ(ProdForwarder::min_free_pages_to_break_sparse_hugepage(),
            kPagesPerHugePage);

  Parameters::set_min_free_bytes_to_break_dense_hugepage(initial_dense);
  Parameters::set_min_free_bytes_to_break_sparse_hugepage(initial_sparse);

  EXPECT_EQ(
      ProdForwarder::max_free_pages_to_collapse_dense_hugepage(),
      std::min(BytesToLengthFloor(
                   Parameters::max_free_bytes_to_collapse_dense_hugepage()),
               kPagesPerHugePage));
  EXPECT_EQ(
      ProdForwarder::max_free_pages_to_collapse_sparse_hugepage(),
      std::min(BytesToLengthFloor(
                   Parameters::max_free_bytes_to_collapse_sparse_hugepage()),
               kPagesPerHugePage));

  const size_t initial_collapse_dense =
      Parameters::max_free_bytes_to_collapse_dense_hugepage();
  const size_t initial_collapse_sparse =
      Parameters::max_free_bytes_to_collapse_sparse_hugepage();

  TCMalloc_Internal_SetMaxFreeBytesToCollapseDenseHugepage(0);
  TCMalloc_Internal_SetMaxFreeBytesToCollapseSparseHugepage(0);
  EXPECT_EQ(TCMalloc_Internal_GetMaxFreeBytesToCollapseDenseHugepage(), 0);
  EXPECT_EQ(TCMalloc_Internal_GetMaxFreeBytesToCollapseSparseHugepage(), 0);
  EXPECT_EQ(ProdForwarder::max_free_pages_to_collapse_dense_hugepage(),
            Length(0));
  EXPECT_EQ(ProdForwarder::max_free_pages_to_collapse_sparse_hugepage(),
            Length(0));

  Parameters::set_max_free_bytes_to_collapse_dense_hugepage(kPageSize - 1);
  Parameters::set_max_free_bytes_to_collapse_sparse_hugepage(kPageSize);
  EXPECT_EQ(ProdForwarder::max_free_pages_to_collapse_dense_hugepage(),
            Length(0));
  EXPECT_EQ(ProdForwarder::max_free_pages_to_collapse_sparse_hugepage(),
            Length(1));

  Parameters::set_max_free_bytes_to_collapse_dense_hugepage(8 * kPageSize - 1);
  Parameters::set_max_free_bytes_to_collapse_sparse_hugepage(8 * kPageSize);
  EXPECT_EQ(ProdForwarder::max_free_pages_to_collapse_dense_hugepage(),
            Length(7));
  EXPECT_EQ(ProdForwarder::max_free_pages_to_collapse_sparse_hugepage(),
            Length(8));
  EXPECT_EQ(TCMalloc_Internal_GetMaxFreeBytesToCollapseDenseHugepage(),
            8 * kPageSize - 1);
  EXPECT_EQ(TCMalloc_Internal_GetMaxFreeBytesToCollapseSparseHugepage(),
            8 * kPageSize);

  Parameters::set_max_free_bytes_to_collapse_dense_hugepage(kHugePageSize);
  Parameters::set_max_free_bytes_to_collapse_sparse_hugepage(2 * kHugePageSize);
  EXPECT_EQ(ProdForwarder::max_free_pages_to_collapse_dense_hugepage(),
            kPagesPerHugePage);
  EXPECT_EQ(ProdForwarder::max_free_pages_to_collapse_sparse_hugepage(),
            kPagesPerHugePage);

  Parameters::set_max_free_bytes_to_collapse_dense_hugepage(
      initial_collapse_dense);
  Parameters::set_max_free_bytes_to_collapse_sparse_hugepage(
      initial_collapse_sparse);

  const bool initial_order_by_alloc_time =
      TCMalloc_Internal_GetSubreleaseOrderByAllocationTime();
  Parameters::set_subrelease_order_by_allocation_time(true);
  EXPECT_TRUE(TCMalloc_Internal_GetSubreleaseOrderByAllocationTime());
  EXPECT_EQ(ProdForwarder::subrelease_order_by_allocation_time(),
            SubreleaseOrderByAllocationTime::kEnabled);
  Parameters::set_subrelease_order_by_allocation_time(false);
  EXPECT_FALSE(TCMalloc_Internal_GetSubreleaseOrderByAllocationTime());
  EXPECT_EQ(ProdForwarder::subrelease_order_by_allocation_time(),
            SubreleaseOrderByAllocationTime::kDisabled);
  Parameters::set_subrelease_order_by_allocation_time(
      initial_order_by_alloc_time);
}

class StaticForwarderSpanTest : public testing::TestWithParam<size_t> {
 protected:
  size_t size_class_;
  size_t object_size_;
  Length pages_per_span_;
  size_t batch_size_;
  size_t objects_per_span_;
  uint32_t size_reciprocal_;
  Span::BitmapMode bitmap_mode_;

 private:
  void SetUp() override {
    size_class_ = GetParam();
    if (IsColdSizeClass(size_class_)) {
#if ABSL_HAVE_THREAD_SANITIZER || ABSL_HAVE_HWADDRESS_SANITIZER
      GTEST_SKIP() << "Skipping test under sanitizers that conflict with "
                      "address placement";
#endif

      if (!ColdFeatureActive()) {
        // If !ColdFeatureActive(), we will use the normal page heap, which will
        // keep us from seeing memory get the expected tags.
        GTEST_SKIP() << "Skipping cold size classes without cold experiment";
      }
    }
    object_size_ = tc_globals.sizemap().class_to_size(size_class_);
    if (object_size_ == 0) {
      GTEST_SKIP() << "Skipping empty size class.";
    }

    pages_per_span_ = tc_globals.sizemap().class_to_pages(size_class_);
    batch_size_ = tc_globals.sizemap().num_objects_to_move(size_class_);
    const auto [objects_per_span, bitmap_mode] = Span::CalcBitmapInfo(
        /*use_bitmap_for_small=*/true, pages_per_span_, object_size_);
    objects_per_span_ = objects_per_span;
    bitmap_mode_ = bitmap_mode;
    size_reciprocal_ = CalcReciprocal(object_size_);
  }
};

TEST_P(StaticForwarderSpanTest, Simple) {
  Span* span = ProdForwarder::AllocateSpan(size_class_, objects_per_span_,
                                           pages_per_span_);
  ASSERT_NE(span, nullptr);

  absl::FixedArray<void*> batch(objects_per_span_);
  size_t allocated = span->BuildFreelist(object_size_, objects_per_span_,
                                         absl::MakeSpan(batch), bitmap_mode_);
  ASSERT_EQ(allocated, objects_per_span_);

  EXPECT_EQ(size_class_, tc_globals.pagemap().sizeclass(span->first_page()));
  EXPECT_EQ(size_class_, tc_globals.pagemap().sizeclass(
                             span->first_page() + pages_per_span_ - Length(1)));

  // span_test.cc provides test coverage for Span, but we need to obtain several
  // objects to confirm we can map back to the Span pointer from the PageMap.
  for (void* ptr : batch) {
    Span* got;
    ProdForwarder::MapObjectsToSpans({&ptr, 1}, &got, size_class_);
    EXPECT_EQ(span, got);
  }

  for (void* ptr : batch) {
    Span::ObjIdx idx;
    Span::ObjectsToIdx({&ptr, 1}, span, object_size_, size_reciprocal_, &idx,
                       bitmap_mode_);
    EXPECT_EQ(span->FreelistPushBatch(absl::MakeSpan(&idx, 1), object_size_,
                                      bitmap_mode_),
              ptr != batch.back());
  }

  ProdForwarder::DeallocateSpans(objects_per_span_, pages_per_span_,
                                 absl::MakeSpan(&span, 1));
}

TEST(StaticForwarderDeathTest, MapObjectsToSpansErrors) {
  constexpr int size_class = 1;
  const size_t object_size = tc_globals.sizemap().class_to_size(size_class);
  const Length pages_per_span = tc_globals.sizemap().class_to_pages(size_class);
  const auto [objects_per_span, bitmap_mode] = Span::CalcBitmapInfo(
      /*use_bitmap_for_small=*/true, pages_per_span, object_size);
  const size_t size_reciprocal = CalcReciprocal(object_size);

  Span* span =
      ProdForwarder::AllocateSpan(size_class, objects_per_span, pages_per_span);
  ASSERT_NE(span, nullptr);

  absl::FixedArray<void*> batch(objects_per_span);
  size_t allocated = span->BuildFreelist(object_size, objects_per_span,
                                         absl::MakeSpan(batch), bitmap_mode);
  ASSERT_EQ(allocated, objects_per_span);

  // Mismatched size class
  void* ptr = batch[0];
  Span* got = nullptr;
  EXPECT_DEATH(ProdForwarder::MapObjectsToSpans({&ptr, 1}, &got,
                                                /*expected_size_class=*/2),
               "Mismatched-size-class");

  // Corrupted / unallocated pointer
  void* invalid_ptr = nullptr;
  EXPECT_DEATH(
      ProdForwarder::MapObjectsToSpans({&invalid_ptr, 1}, &got, size_class),
      "Attempted to free corrupted pointer");

  for (void* p : batch) {
    Span::ObjIdx idx;
    Span::ObjectsToIdx({&p, 1}, span, object_size, size_reciprocal, &idx,
                       bitmap_mode);
    (void)span->FreelistPushBatch(absl::MakeSpan(&idx, 1), object_size,
                                  bitmap_mode);
  }
  ProdForwarder::DeallocateSpans(objects_per_span, pages_per_span,
                                 absl::MakeSpan(&span, 1));

  // Double free (after deallocation, span descriptor is invalid)
  EXPECT_DEATH(ProdForwarder::MapObjectsToSpans({&ptr, 1}, &got, size_class),
               "Possible double free detected|Mismatched-size-class");
}

TEST_P(StaticForwarderSpanTest, DeallocateManySpans) {
  std::array<Span*, kMaxObjectsToMove> spans;
  for (unsigned i = 0; i < kMaxObjectsToMove; ++i) {
    spans[i] = ProdForwarder::AllocateSpan(size_class_, objects_per_span_,
                                           pages_per_span_);
    ASSERT_NE(spans[i], nullptr);
  }

  ProdForwarder::DeallocateSpans(objects_per_span_, pages_per_span_,
                                 absl::MakeSpan(spans));
}

class StaticForwarderEnvironment {
  struct SpanData {
    Span* span;
    void* first_object;
  };

 public:
  StaticForwarderEnvironment(int size_class, size_t object_size,
                             size_t objects_per_span,
                             Span::BitmapMode bitmap_mode,
                             Length pages_per_span, int batch_size,
                             size_t max_spans)
      : size_class_(size_class),
        object_size_(object_size),
        objects_per_span_(objects_per_span),
        bitmap_mode_(bitmap_mode),
        pages_per_span_(pages_per_span),
        batch_size_(batch_size) {
    data_.reserve(max_spans);
    free_spans_.reserve(max_spans);
  }

  ~StaticForwarderEnvironment() { Drain(); }

  void Drain() { Shrink(data_.size()); }

  void Grow() {
    // Allocate a Span
    Span* span = ProdForwarder::AllocateSpan(size_class_, objects_per_span_,
                                             pages_per_span_);
    ASSERT_NE(span, nullptr);

    void* batch[kMaxObjectsToMove];
    size_t allocated =
        span->BuildFreelist(object_size_, objects_per_span_,
                            absl::MakeSpan(batch, batch_size_), bitmap_mode_);
    EXPECT_LE(allocated, objects_per_span_);

    EXPECT_EQ(size_class_, tc_globals.pagemap().sizeclass(span->first_page()));
    EXPECT_EQ(size_class_,
              tc_globals.pagemap().sizeclass(span->first_page() +
                                             pages_per_span_ - Length(1)));
    // Confirm we can map at least one object back.
    Span* got;
    ProdForwarder::MapObjectsToSpans({&batch[0], 1}, &got, size_class_);
    EXPECT_EQ(span, got);

    data_.push_back(SpanData{span, batch[0]});
  }

  void Shrink(size_t count) {
    if (data_.empty() || count == 0) {
      return;
    }

    count = std::min(count, data_.size());
    free_spans_.clear();
    for (size_t i = data_.size() - count; i < data_.size(); ++i) {
      SpanData& data = data_[i];
      EXPECT_EQ(size_class_,
                tc_globals.pagemap().sizeclass(data.span->first_page()));
      EXPECT_EQ(size_class_,
                tc_globals.pagemap().sizeclass(data.span->first_page() +
                                               pages_per_span_ - Length(1)));
      // Confirm we can map at least one object back.
      Span* got;
      ProdForwarder::MapObjectsToSpans({&data.first_object, 1}, &got,
                                       size_class_);
      EXPECT_EQ(data.span, got);

      free_spans_.push_back(data.span);
    }
    data_.resize(data_.size() - count);

    auto span_span = absl::MakeSpan(free_spans_);
    for (size_t i = 0; i < free_spans_.size(); i += kMaxObjectsToMove) {
      ProdForwarder::DeallocateSpans(objects_per_span_, pages_per_span_,
                                     span_span.subspan(i, kMaxObjectsToMove));
    }
  }

  void Shuffle(uint32_t seed) {
    std::mt19937 rng(seed);
    absl::c_shuffle(data_, rng);
  }

 private:
  int size_class_;
  size_t object_size_;
  size_t objects_per_span_;
  Span::BitmapMode bitmap_mode_;
  Length pages_per_span_;
  int batch_size_;

  std::vector<SpanData> data_;
  std::vector<Span*> free_spans_;
};

static BackingStats PageHeapStats() {
  PageHeapSpinLockHolder l;
  return tc_globals.page_allocator().stats();
}

static uint64_t InUseBytes(const BackingStats& s) {
  return s.system_bytes - s.free_bytes - s.unmapped_bytes;
}

struct GrowOp {
  template <typename Sink>
  friend void AbslStringify(Sink& sink, const GrowOp&) {
    absl::Format(&sink, "GrowOp{}");
  }

  void Perform(StaticForwarderEnvironment& env) const { env.Grow(); }
};

struct ShrinkOp {
  uint8_t count;

  template <typename Sink>
  friend void AbslStringify(Sink& sink, const ShrinkOp& s) {
    absl::Format(&sink, "ShrinkOp{.count=%v}", s.count);
  }

  void Perform(StaticForwarderEnvironment& env) const { env.Shrink(count); }
};

struct ShuffleOp {
  uint32_t seed;

  template <typename Sink>
  friend void AbslStringify(Sink& sink, const ShuffleOp& s) {
    absl::Format(&sink, "ShuffleOp{.seed=%v}", s.seed);
  }

  void Perform(StaticForwarderEnvironment& env) const { env.Shuffle(seed); }
};

using FuzzOp = std::variant<GrowOp, ShrinkOp, ShuffleOp>;

template <typename Sink>
void AbslStringify(Sink& sink, const FuzzOp& op) {
  std::visit([&](const auto& arg) { absl::Format(&sink, "%v", arg); }, op);
}

void Fuzz(size_t size_class, const std::vector<FuzzOp>& ops) {
#if ABSL_HAVE_THREAD_SANITIZER || ABSL_HAVE_HWADDRESS_SANITIZER
  // TODO(b/193887621):  Enable this test under TSan after addressing benign
  // true positives.
  return;
#endif  // ABSL_HAVE_THREAD_SANITIZER || ABSL_HAVE_HWADDRESS_SANITIZER

  if (IsColdSizeClass(size_class) && !ColdFeatureActive()) {
    return;
  }

  ScopedBackgroundProcessActionsEnabled disable_background_actions(false);

  tc_globals.InitIfNecessary();
  const size_t object_size = tc_globals.sizemap().class_to_size(size_class);
  if (object_size == 0) {
    return;
  }

  const Length pages_per_span = tc_globals.sizemap().class_to_pages(size_class);
  const size_t batch_size =
      tc_globals.sizemap().num_objects_to_move(size_class);
  const auto [objects_per_span, bitmap_mode] = Span::CalcBitmapInfo(
      /*use_bitmap_for_small=*/true, pages_per_span, object_size);

  StaticForwarderEnvironment env(size_class, object_size, objects_per_span,
                                 bitmap_mode, pages_per_span, batch_size,
                                 ops.size());
  const BackingStats page_heap_before = PageHeapStats();
  const size_t spans_in_use_before = tc_globals.span_allocator().stats().in_use;

  for (const FuzzOp& op : ops) {
    std::visit([&](const auto& arg) { arg.Perform(env); }, op);
  }
  env.Drain();

  // Confirm we did not leak Spans or page heap allocations after draining.
  const BackingStats page_heap_after = PageHeapStats();
  EXPECT_EQ(InUseBytes(page_heap_after), InUseBytes(page_heap_before));
  EXPECT_EQ(tc_globals.span_allocator().stats().in_use, spans_in_use_before);
}

FUZZ_TEST(StaticForwarderTest, Fuzz)
    .WithDomains(
        fuzztest::InRange<size_t>(1, kNumClasses - 1),
        fuzztest::VectorOf(fuzztest::Arbitrary<FuzzOp>()).WithMaxSize(128));

INSTANTIATE_TEST_SUITE_P(All, StaticForwarderSpanTest,
                         testing::Range(size_t(1), kNumClasses));

}  // namespace
}  // namespace tcmalloc_internal
}  // namespace tcmalloc

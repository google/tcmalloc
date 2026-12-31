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

#include "tcmalloc/huge_page_aware_allocator.h"

#include <errno.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/types.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <thread>  // NOLINT(build/c++11)
#include <tuple>
#include <utility>
#include <vector>

#include "benchmark/benchmark.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/base/internal/spinlock.h"
#include "absl/base/nullability.h"
#include "absl/base/optimization.h"
#include "absl/base/thread_annotations.h"
#include "absl/container/btree_map.h"
#include "absl/container/flat_hash_map.h"
#include "absl/random/bit_gen_ref.h"
#include "absl/random/distributions.h"
#include "absl/random/random.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/barrier.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "tcmalloc/common.h"
#include "tcmalloc/huge_page_filler.h"
#include "tcmalloc/huge_page_options.h"
#include "tcmalloc/huge_page_tracker.h"
#include "tcmalloc/huge_page_treatment.h"
#include "tcmalloc/huge_pages.h"
#include "tcmalloc/huge_region.h"
#include "tcmalloc/internal/config.h"
#include "tcmalloc/internal/fake_residency.h"
#include "tcmalloc/internal/logging.h"
#include "tcmalloc/internal/memory_tag.h"
#include "tcmalloc/internal/page_allocation_status.h"
#include "tcmalloc/internal/page_size.h"
#include "tcmalloc/internal/pageflags.h"
#include "tcmalloc/internal/system_allocator.h"
#include "tcmalloc/malloc_extension.h"
#include "tcmalloc/mock_huge_page_static_forwarder.h"
#include "tcmalloc/page_allocator_interface.h"
#include "tcmalloc/page_allocator_test_util.h"
#include "tcmalloc/pages.h"
#include "tcmalloc/parameters.h"
#include "tcmalloc/span.h"
#include "tcmalloc/static_forwarder.h"
#include "tcmalloc/static_vars.h"
#include "tcmalloc/stats.h"
#include "tcmalloc/testing/testutil.h"
#include "tcmalloc/testing/thread_manager.h"

namespace tcmalloc {
namespace tcmalloc_internal {
namespace {

using huge_page_allocator_internal::HugePageAwareAllocatorOptions;
using testing::HasSubstr;
using AllocationState = PageAllocatorInterface::AllocationState;

class HugePageAwareAllocatorTest
    : public ::testing::TestWithParam<std::tuple<HugeRegionUsageOption, bool>> {
  class FakeStaticForwarderWithReleaseCheck
      : public huge_page_allocator_internal::FakeHugePageStaticForwarder {
   public:
    [[nodiscard]] MemoryModifyStatus ReleasePages(Range r) {
      const uintptr_t start = reinterpret_cast<uintptr_t>(r.p.start_addr());
      MemoryModifyStatus ret = huge_page_allocator_internal::
          FakeHugePageStaticForwarder::ReleasePages(r);
      // Try to acquire the lock. It is possible that we are holding
      // pageheap_lock while calling ReleasePages, so it might result in a
      // deadlock as RecordAllocation/RecordDeallocation may allocate.
      // This makes the release check a best effort.
      if (!lock_.try_lock()) return ret;

      // Remove from the list of allocations, if the address was previously
      // allocated.
      auto it = std::find(allocations_.begin(), allocations_.end(), start);
      if (it != allocations_.end()) {
        *it = allocations_.back();
        allocations_.pop_back();
      }
      lock_.unlock();
      return ret;
    }

    bool Back(Range r) {
      EXPECT_TRUE(back_small_allocations());
      TC_CHECK_LE(r.in_bytes(), back_size_threshold_bytes());
      back_calls_.fetch_add(1, std::memory_order_relaxed);
      return huge_page_allocator_internal::FakeHugePageStaticForwarder::Back(r);
    }

    [[nodiscard]] size_t back_calls() const {
      return back_calls_.load(std::memory_order_relaxed);
    }
    void clear_back_calls() { back_calls_.store(0, std::memory_order_relaxed); }

    void RecordAllocation(uintptr_t start_addr) {
      absl::base_internal::SpinLockHolder h(lock_);
      allocations_.push_back(start_addr);
    }
    void RecordDeallocation(uintptr_t start_addr) {
      absl::base_internal::SpinLockHolder h(lock_);
      // Make sure the address was previously allocated and wasn't removed from
      // the list when it was released.
      auto it = std::find(allocations_.begin(), allocations_.end(), start_addr);
      TC_CHECK(it != allocations_.end());
      *it = allocations_.back();
      allocations_.pop_back();
    }

   private:
    std::vector<uintptr_t> allocations_;
    std::atomic<size_t> back_calls_{0};
    absl::base_internal::SpinLock lock_;
  };
  using MockedHugePageAwareAllocator =
      huge_page_allocator_internal::HugePageAwareAllocator<
          FakeStaticForwarderWithReleaseCheck>;

 protected:
  HugePageAwareAllocatorTest() {
    before_ = MallocExtension::GetRegionFactory();
    if (before_ != nullptr) {
      extra_ = new ExtraRegionFactory(before_);
      MallocExtension::SetRegionFactory(extra_);
    }

    HugePageAwareAllocatorOptions options;
    options.tag = MemoryTag::kNormal;
    // TODO(b/242550501): Parameterize other parts of the options.
    options.use_huge_region_more_often = std::get<0>(GetParam());
    allocator_.emplace(options);
    allocator_->forwarder().back_small_allocations.set(std::get<1>(GetParam()));
    absl::BitGen rng;
    allocator_->forwarder().back_size_threshold_bytes.set(
        absl::Uniform<int32_t>(rng, 0, kHugePageSize));
  }

  ~HugePageAwareAllocatorTest() override {
    TC_CHECK(ids_.empty());
    TC_CHECK(present_.empty());
    TC_CHECK_EQ(total_, Length(0));
    // We end up leaking both the backing allocations and the metadata.
    // The backing allocations are unmapped--it's silly, but not
    // costing us muchin a 64-bit address space.
    // The metadata is real memory, but there's barely any of it.
    // It'd be very complicated to rebuild the allocator to support
    // teardown, so we just put up with it.
    {
      PageHeapSpinLockHolder l;
      auto stats = allocator_->stats();
      TC_CHECK_EQ(stats.free_bytes + stats.unmapped_bytes, stats.system_bytes);
    }

    if (before_ != nullptr) {
      MallocExtension::SetRegionFactory(before_);
      delete extra_;
    }
  }

  void CheckStats() {
    size_t actual_used_bytes = total_.in_bytes();
    BackingStats stats;
    {
      PageHeapSpinLockHolder l;
      stats = allocator_->stats();
    }
    uint64_t used_bytes =
        stats.system_bytes - stats.free_bytes - stats.unmapped_bytes;
    ASSERT_EQ(used_bytes, actual_used_bytes);
  }

  uint64_t GetFreeBytes() {
    BackingStats stats;
    {
      PageHeapSpinLockHolder l;
      stats = allocator_->stats();
    }
    return stats.free_bytes;
  }

  AllocationState AllocatorNew(Length n, SpanAllocInfo span_alloc_info) {
    AllocationState s = allocator_->New(n, span_alloc_info);
    uintptr_t start = reinterpret_cast<uintptr_t>(s.r.start_addr());
    allocator_->forwarder().RecordAllocation(
        reinterpret_cast<uintptr_t>(start));
    return s;
  }

  void AllocatorDeleteWithInfo(AllocationState s,
                               SpanAllocInfo span_alloc_info) {
    uintptr_t start = reinterpret_cast<uintptr_t>(s.r.start_addr());
    allocator_->forwarder().RecordDeallocation(start);
    PageHeapSpinLockHolder l;
    allocator_->Delete(s, span_alloc_info);
  }

  void AllocatorDelete(AllocationState s, size_t objects_per_span) {
    AllocatorDeleteWithInfo(s, {.objects_per_span = objects_per_span,
                                .density = AccessDensityPrediction::kSparse});
  }

  AllocationState New(Length n, SpanAllocInfo span_alloc_info) {
    absl::base_internal::SpinLockHolder h(lock_);
    AllocationState span = AllocatorNew(n, span_alloc_info);
    TC_CHECK(span);
    EXPECT_GE(span.r.n, n);
    const PageId p = span.r.p;
    const PageId end = p + span.r.n;
    const size_t id = next_id_++;
    total_ += span.r.n;
    CheckStats();
    // Ensure all live allocations get distinct
    // ranges, without touching the memory itself
    TC_CHECK(IsEmptyRange(p, end));
    // and distinct spans...
    TC_CHECK(ids_.insert({span.r.start_addr(), id}).second);
    TC_CHECK(present_.insert({p, {end, id}}).second);
    return span;
  }

  void DeleteWithInfo(AllocationState span, SpanAllocInfo span_alloc_info) {
    Length n = span.r.n;
    {
      absl::base_internal::SpinLockHolder h(lock_);
      const PageId p = span.r.p;
      const PageId end = p + span.r.n;
      auto i = ids_.find(span.r.start_addr());
      TC_CHECK(i != ids_.end());
      const size_t id = i->second;
      ids_.erase(i);
      // Make sure no one has scrobbled on our memory
      auto it = present_.find(p);
      ASSERT_NE(it, present_.end());
      ASSERT_EQ(it->second.first, end);
      ASSERT_EQ(it->second.second, id);
      present_.erase(it);
      AllocatorDeleteWithInfo(span, span_alloc_info);
      total_ -= n;
      CheckStats();
    }
  }

  void Delete(AllocationState span, size_t objects_per_span) {
    DeleteWithInfo(span, {.objects_per_span = objects_per_span,
                          .density = AccessDensityPrediction::kSparse});
  }

  // Returns true if no live allocation overlaps [p, end).
  [[nodiscard]] bool IsEmptyRange(PageId p, PageId end) const {
    auto it = present_.lower_bound(p);
    if (it != present_.end() && it->first < end) return false;
    if (it == present_.begin()) return true;
    --it;
    return it->second.first <= p;
  }

  // Mostly small things, some large ones.
  std::pair<Length, SpanAllocInfo> RandomAllocSize(absl::BitGenRef rng) {
    Length n;
    if (absl::Bernoulli(rng, 1.0 / 1000)) {
      n = Length(1024) * (1 + absl::LogUniform<int32_t>(rng, 0, (1 << 8) - 1));
      n += Length(absl::Uniform<int32_t>(rng, 0, 1024));
    } else {
      n = Length(1 + absl::LogUniform<int32_t>(rng, 0, (1 << 9) - 1));
    }
    // The condition used here ensures that if the allocated hugepage is donated
    // to the HugePageFiller, then it is expected to be short lived.
    size_t objects = (n <= kPagesPerHugePage / 2)
                         ? absl::Uniform<size_t>(rng, 1, 256)
                         : absl::Uniform<size_t>(rng, 1, 16);

    AccessDensityPrediction density =
        (n > Length(1) || absl::Bernoulli(rng, 0.5))
            ? AccessDensityPrediction::kSparse
            : AccessDensityPrediction::kDense;
    return {n, {objects, density}};
  }

  Length ReleasePages(Length k, PageReleaseReason reason) {
    PageHeapSpinLockHolder l;
    return allocator_->ReleaseAtLeastNPages(k, reason);
  }

  void TreatHugepageTrackers(EnableCollapse enable_collapse) {
    allocator_->TreatHugepageTrackers(enable_collapse, /*pageflags=*/nullptr,
                                      /*residency=*/nullptr);
  }

  Length ReleaseAtLeastNPagesBreakingHugepages(Length n,
                                               PageReleaseReason reason) {
    PageHeapSpinLockHolder l;
    return allocator_->ReleaseAtLeastNPagesBreakingHugepages(n, reason);
  }

  bool UseHugeRegionMoreOften() {
    PageHeapSpinLockHolder l;
    return allocator_->region().UseHugeRegionMoreOften();
  }

  struct HugepageEntryState {
    PageTracker* tracker = nullptr;
    uint64_t bits = 0;
    bool unbroken = false;
    bool donated = false;
    bool released = false;
    bool was_released = false;
    Length released_pages;
  };

  [[nodiscard]] HugepageEntryState GetHugepageState(HugePage hp) {
    PageHeapSpinLockHolder l;
    const auto packed = allocator_->forwarder().GetHugepage(hp);
    HugepageEntryState state;
    state.tracker = packed.Get();
    state.bits = packed.Bits();
    if (state.tracker != nullptr) {
      state.unbroken = state.tracker->unbroken();
      state.donated = state.tracker->donated();
      state.released = state.tracker->released();
      state.was_released = state.tracker->was_released();
      state.released_pages = state.tracker->released_pages();
    }
    return state;
  }

  void ExpectReusedBrokenHugePages(HugeLength expected) {
    HugeLength actual;
    {
      PageHeapSpinLockHolder l;
      actual = allocator_->ReusedBrokenHugePages();
    }
    EXPECT_EQ(actual, expected);
    EXPECT_THAT(Print(), HasSubstr(absl::StrCat(
                             "HugePageAware: filler reused broken hugepages ",
                             expected.raw_num())));
    EXPECT_THAT(PrintInPbtxt(),
                HasSubstr(absl::StrCat("filler_reused_broken_huge_pages: ",
                                       expected.raw_num())));
  }

  std::string Print() {
    return PrintToString(1 << 20, [&](Printer& p) {
      PageFlags pageflags;
      allocator_->Print(p, pageflags);
    });
  }

  std::string PrintInPbtxt() {
    return PrintToString(1 << 20, [&](PbtxtRegion& region) {
      PageFlags pageflags;
      allocator_->PrintInPbtxt(region, pageflags);
    });
  }

  // TODO(b/242550501):  Replace this with one templated with a different
  // forwarder, as to facilitate mocks.
  std::optional<MockedHugePageAwareAllocator> allocator_;
  ExtraRegionFactory* extra_ = nullptr;
  AddressRegionFactory* before_ = nullptr;
  absl::base_internal::SpinLock lock_;
  // Live allocations: first page -> (end page, allocation id).
  absl::btree_map<PageId, std::pair<PageId, size_t>> present_;
  absl::flat_hash_map<void*, size_t> ids_;
  size_t next_id_{0};
  Length total_;
};

struct SpanInfo {
  AllocationState span;
  SpanAllocInfo span_alloc_info;
};

// Prevent regression of the fragmentation problem that was reported in
// b/63301358, reproduced in CL/161345659 and (partially) fixed in CL/161305971.
TEST_P(HugePageAwareAllocatorTest, JustUnderMultipleOfHugepages) {
  const SpanAllocInfo kSpanInfo = {1, AccessDensityPrediction::kSparse};
  std::vector<AllocationState> big_allocs, small_allocs;
  // Trigger creation of a hugepage with more than one allocation and plenty of
  // free space.
  small_allocs.push_back(New(Length(1), kSpanInfo));
  small_allocs.push_back(New(Length(10), kSpanInfo));
  // Limit iterations so that the huge page with the small allocs doesn't fill
  // up.
  size_t n_iter = (kPagesPerHugePage - Length(2)).raw_num();
  // Also limit memory usage to ~1 GB.
  n_iter = std::min((1 << 30) / (2 * kHugePageSize), n_iter);
  for (int i = 0; i < n_iter; ++i) {
    Length n = 2 * kPagesPerHugePage - Length(1);
    big_allocs.push_back(New(n, kSpanInfo));
    small_allocs.push_back(New(Length(1), kSpanInfo));
  }
  for (auto span : big_allocs) {
    Delete(span, kSpanInfo.objects_per_span);
  }
  // We should have one hugepage that's full of small allocations and a bunch
  // of empty hugepages. The HugeCache will keep some of the empty hugepages
  // backed so free space should drop to a small multiple of the huge page size.
  EXPECT_LE(GetFreeBytes(), 20 * kHugePageSize);
  for (auto span : small_allocs) {
    Delete(span, kSpanInfo.objects_per_span);
  }
}

TEST_P(HugePageAwareAllocatorTest, Multithreaded) {
  static const size_t kThreads = 16;
  std::vector<std::thread> threads;
  threads.reserve(kThreads);
  absl::Barrier b1(kThreads);
  absl::Barrier b2(kThreads);
  for (int i = 0; i < kThreads; ++i) {
    threads.push_back(std::thread([this, &b1, &b2]() {
      absl::BitGen rng;
      std::vector<SpanInfo> allocs;
      for (int i = 0; i < 150; ++i) {
        auto [n, span_alloc_info] = RandomAllocSize(rng);
        allocs.push_back(SpanInfo{New(n, span_alloc_info), span_alloc_info});
      }
      b1.Block();
      static const size_t kReps = 1 * 1000;
      for (int i = 0; i < kReps; ++i) {
        size_t index = absl::Uniform<int32_t>(rng, 0, allocs.size());
        Delete(allocs[index].span,
               allocs[index].span_alloc_info.objects_per_span);
        auto [n, span_alloc_info] = RandomAllocSize(rng);
        allocs[index] = SpanInfo{New(n, span_alloc_info), span_alloc_info};
      }
      b2.Block();
      for (auto s : allocs) {
        Delete(s.span, s.span_alloc_info.objects_per_span);
      }
    }));
  }

  for (auto& t : threads) {
    t.join();
  }
}

TEST_P(HugePageAwareAllocatorTest, ReleasingSmall) {
  const bool old_subrelease = allocator_->forwarder().hpaa_subrelease();
  allocator_->forwarder().hpaa_subrelease.set(/*value=*/true);

  absl::Duration old_skip_subrelease_short_interval =
      allocator_->forwarder().filler_skip_subrelease_short_interval();
  allocator_->forwarder().filler_skip_subrelease_short_interval.set(
      absl::ZeroDuration());

  absl::Duration old_skip_subrelease_long_interval =
      allocator_->forwarder().filler_skip_subrelease_long_interval();
  allocator_->forwarder().filler_skip_subrelease_long_interval.set(
      absl::ZeroDuration());

  std::vector<AllocationState> live, dead;
  static const size_t N = kPagesPerHugePage.raw_num() * 32;
  const SpanAllocInfo kSpanInfo = {1, AccessDensityPrediction::kSparse};
  for (int i = 0; i < N; ++i) {
    AllocationState span = New(Length(1), kSpanInfo);
    ((i % 2 == 0) ? live : dead).push_back(span);
  }

  for (auto d : dead) {
    Delete(d, kSpanInfo.objects_per_span);
  }

  EXPECT_EQ(allocator_->forwarder().release_max_filler_pages()
                ? Length(N / 2)
                : kPagesPerHugePage / 2,
            ReleasePages(Length(1),
                         /*reason=*/PageReleaseReason::kReleaseMemoryToSystem));

  for (auto l : live) {
    Delete(l, kSpanInfo.objects_per_span);
  }

  allocator_->forwarder().hpaa_subrelease.set(old_subrelease);
  allocator_->forwarder().filler_skip_subrelease_short_interval.set(
      old_skip_subrelease_short_interval);
  allocator_->forwarder().filler_skip_subrelease_long_interval.set(
      old_skip_subrelease_long_interval);
}

TEST_P(HugePageAwareAllocatorTest, HardReleaseSmall) {
  std::vector<AllocationState> live, dead;
  static const size_t N = kPagesPerHugePage.raw_num() * 32;
  const SpanAllocInfo kSpanInfo = {1, AccessDensityPrediction::kSparse};
  for (int i = 0; i < N; ++i) {
    AllocationState span = New(Length(1), kSpanInfo);
    ((i % 2 == 0) ? live : dead).push_back(span);
  }

  for (auto d : dead) {
    Delete(d, kSpanInfo.objects_per_span);
  }

  // Subrelease shouldn't release any pages by itself, but hard release using
  // ReleaseAtLeastNPagesBreakingHugepages should release all the free pages.
  EXPECT_EQ(ReleasePages(Length(1),
                         /*reason=*/PageReleaseReason::kReleaseMemoryToSystem),
            Length(0));
  EXPECT_EQ(ReleaseAtLeastNPagesBreakingHugepages(
                Length(1), /*reason=*/PageReleaseReason::kSoftLimitExceeded),
            kPagesPerHugePage / 2);

  for (auto l : live) {
    Delete(l, kSpanInfo.objects_per_span);
  }
}

TEST_P(HugePageAwareAllocatorTest, UseHugeRegion) {
  // This test verifies that we use HugeRegion for large allocations as soon as
  // the abandoned pages exceed 64MB, when we use abandoned count in addition to
  // slack for determining when to use region. If we use slack for computation,
  // this test should not trigger use of HugeRegion.
  static constexpr Length kSlack = kPagesPerHugePage / 2 - Length(2);
  static constexpr Length kSmallSize = kSlack;
  static constexpr Length kLargeSize = kPagesPerHugePage - kSlack;
  const SpanAllocInfo kSpanInfo = {1, AccessDensityPrediction::kSparse};

  Length slack;
  Length small_pages;
  HugeLength donated_huge_pages;
  Length abandoned_pages;
  size_t active_regions;
  BackingStats region_stats;

  auto RefreshStats = [&]() {
    PageHeapSpinLockHolder l;
    slack = allocator_->info().slack();
    small_pages = allocator_->info().small();
    donated_huge_pages = allocator_->DonatedHugePages();
    abandoned_pages = allocator_->AbandonedPages();
    active_regions = allocator_->region().ActiveRegions();
    region_stats = allocator_->region().stats();
  };

  std::vector<AllocationState> small_spans;
  std::vector<AllocationState> large_spans;
  const Length small_binary_size = HLFromBytes(64 * 1024 * 1024).in_pages();
  Length expected_abandoned;
  Length expected_slack;
  int huge_pages = 0;

  // We first allocate large objects such that expected abandoned pages (once we
  // deallocate those large objects) exceed the 64MB threshold. We place small
  // allocations on the donated pages so that the hugepages aren't released.
  while (true) {
    AllocationState large = New(kLargeSize, kSpanInfo);
    AllocationState small = New(kSmallSize, kSpanInfo);
    large_spans.emplace_back(large);
    small_spans.emplace_back(small);
    ++huge_pages;
    expected_abandoned += kLargeSize;
    expected_slack += kSlack;

    RefreshStats();
    EXPECT_EQ(abandoned_pages, Length(0));
    EXPECT_EQ(donated_huge_pages, NHugePages(huge_pages));
    EXPECT_EQ(slack, expected_slack);
    EXPECT_EQ(active_regions, 0);
    if (expected_abandoned >= small_binary_size) break;
  }

  // Reset the abandoned count and start releasing huge allocations. We should
  // start accumulating abandoned pages in filler. As we don't expect to trigger
  // HugeRegion yet, the number of active regions should be zero throughout.
  expected_abandoned = Length(0);
  for (auto l : large_spans) {
    Delete(l, kSpanInfo.objects_per_span);
    expected_abandoned += kLargeSize;
    expected_slack -= kSlack;
    RefreshStats();
    EXPECT_EQ(abandoned_pages, expected_abandoned);
    EXPECT_EQ(donated_huge_pages, NHugePages(huge_pages));
    EXPECT_EQ(slack, expected_slack);
    EXPECT_EQ(active_regions, 0);
  }
  large_spans.clear();

  RefreshStats();
  EXPECT_EQ(slack, Length(0));
  EXPECT_GE(abandoned_pages, small_binary_size);

  // At this point, we have exhausted the 64MB slack for the donated pages to
  // the filler. A large allocation should trigger allocation from a huge
  // region if we are using huge regions more often. If we are using slack for
  // determining when to use region, we should allocate from filler and the
  // number of donated pages should continue to grow.
  //
  // We allocate a slightly larger object than before (kLargeSize + Length(1))
  // to make sure that filler doesn't try to pack it on the pages we released
  // due to deallocations in the previous step.
  static constexpr Length kSmallSize2 = kSmallSize - Length(1);
  static constexpr Length kLargeSize2 = kLargeSize + Length(1);

  for (int i = 0; i < 100; ++i) {
    AllocationState large = New(kLargeSize2, kSpanInfo);
    AllocationState small = New(kSmallSize2, kSpanInfo);
    large_spans.emplace_back(large);
    small_spans.emplace_back(small);
    RefreshStats();
    if (UseHugeRegionMoreOften()) {
      EXPECT_EQ(abandoned_pages, expected_abandoned);
      EXPECT_EQ(donated_huge_pages, NHugePages(huge_pages));
      EXPECT_EQ(active_regions, 1);
    } else {
      ASSERT_LT(slack, small_pages);
      ++huge_pages;
      EXPECT_EQ(abandoned_pages, expected_abandoned);
      EXPECT_EQ(donated_huge_pages, NHugePages(huge_pages));
      EXPECT_EQ(active_regions, 0);
    }
  }
  // Check stats to confirm that pages have been allocated from huge regions.
  RefreshStats();
  size_t unmapped_bytes = region_stats.unmapped_bytes;
  if (UseHugeRegionMoreOften()) {
    EXPECT_GT(unmapped_bytes, 0);
  }

  // Deallocate large spans and make sure that HugeRegion does not unback that
  // memory. This is because we do not unback objects during deallocation when a
  // configuration to use huge region often is enabled.
  for (auto l : large_spans) {
    Delete(l, kSpanInfo.objects_per_span);
    RefreshStats();
    EXPECT_EQ(region_stats.unmapped_bytes, unmapped_bytes);
  }

  size_t backed_bytes = region_stats.system_bytes - region_stats.unmapped_bytes;

  // Release pages and make sure we release a few free-but-backed pages from
  // huge region. As we release pages from HugeRegion gradually, first make sure
  // that we do not release all the free pages.
  if (UseHugeRegionMoreOften()) {
    Length released;
    {
      PageHeapSpinLockHolder l;
      released = allocator_->ReleaseAtLeastNPages(
          Length(1), /*reason=*/PageReleaseReason::kReleaseMemoryToSystem);
    }
    EXPECT_GT(released.in_bytes(), 0);
    EXPECT_LT(released.in_bytes(), backed_bytes);
    RefreshStats();
    backed_bytes = region_stats.system_bytes - region_stats.unmapped_bytes;

    {
      PageHeapSpinLockHolder l;
      released = allocator_->ReleaseAtLeastNPages(
          Length(1), /*reason=*/PageReleaseReason::kReleaseMemoryToSystem);
    }
    EXPECT_GT(released.in_bytes(), 0);
    RefreshStats();
    backed_bytes = region_stats.system_bytes - region_stats.unmapped_bytes;

    Length backed_in_pages = LengthFromBytes(backed_bytes);
    {
      PageHeapSpinLockHolder l;
      released = allocator_->ReleaseAtLeastNPagesBreakingHugepages(
          backed_in_pages, /*reason=*/PageReleaseReason::kSoftLimitExceeded);
    }
    EXPECT_EQ(released, backed_in_pages);
    RefreshStats();
    backed_bytes = region_stats.system_bytes - region_stats.unmapped_bytes;
    EXPECT_EQ(backed_bytes, 0);
  }

  for (auto s : small_spans) {
    Delete(s, kSpanInfo.objects_per_span);
  }
}

TEST_P(HugePageAwareAllocatorTest, ReleaseFromHugeRegionWhenCacheSatisfies) {
  // We only care about the case where UseHugeRegionMoreOften is true.
  if (!UseHugeRegionMoreOften()) {
    return;
  }

  // Disable adaptive release for huge region.
  allocator_->forwarder().huge_region_adaptive_release.set(
      HugeRegionAdaptiveRelease::kDisabled);

  static constexpr Length kSlack = kPagesPerHugePage / 2 - Length(2);
  static constexpr Length kSmallSize = kSlack;
  static constexpr Length kLargeSize = kPagesPerHugePage - kSlack;
  const SpanAllocInfo kSpanInfo = {1, AccessDensityPrediction::kSparse};

  Length slack;
  Length small_pages;
  HugeLength donated_huge_pages;
  Length abandoned_pages;
  size_t active_regions;
  BackingStats region_stats;

  auto RefreshStats = [&]() {
    PageHeapSpinLockHolder l;
    slack = allocator_->info().slack();
    small_pages = allocator_->info().small();
    donated_huge_pages = allocator_->DonatedHugePages();
    abandoned_pages = allocator_->AbandonedPages();
    active_regions = allocator_->region().ActiveRegions();
    region_stats = allocator_->region().stats();
  };

  std::vector<AllocationState> small_spans;
  std::vector<AllocationState> large_spans;
  const Length small_binary_size = HLFromBytes(64 * 1024 * 1024).in_pages();
  Length expected_abandoned;
  Length expected_slack;

  // 1. Accumulate abandoned pages to exceed the 64MB threshold to trigger
  // HugeRegion.
  while (true) {
    AllocationState large = New(kLargeSize, kSpanInfo);
    AllocationState small = New(kSmallSize, kSpanInfo);
    large_spans.emplace_back(large);
    small_spans.emplace_back(small);
    expected_abandoned += kLargeSize;
    expected_slack += kSlack;

    RefreshStats();
    if (expected_abandoned >= small_binary_size) break;
  }

  for (auto l : large_spans) {
    Delete(l, kSpanInfo.objects_per_span);
  }
  large_spans.clear();

  // 2. Allocate large spans that will go to HugeRegion (since
  // UseHugeRegionMoreOften is true).
  static constexpr Length kSmallSize2 = kSmallSize - Length(1);
  static constexpr Length kLargeSize2 = kLargeSize + Length(1);

  for (int i = 0; i < 100; ++i) {
    AllocationState large = New(kLargeSize2, kSpanInfo);
    AllocationState small = New(kSmallSize2, kSpanInfo);
    large_spans.emplace_back(large);
    small_spans.emplace_back(small);
  }

  // Deallocate large spans so they become free and backed in HugeRegion.
  for (auto l : large_spans) {
    Delete(l, kSpanInfo.objects_per_span);
  }
  large_spans.clear();

  RefreshStats();
  size_t backed_bytes = region_stats.system_bytes - region_stats.unmapped_bytes;
  ASSERT_GT(backed_bytes, 0);

  // 3. Populate HugeCache with 1 hugepage.
  AllocationState cache_span = New(kPagesPerHugePage, kSpanInfo);
  Delete(cache_span, kSpanInfo.objects_per_span);

  {
    PageHeapSpinLockHolder l;
    EXPECT_EQ(allocator_->cache()->size(), NHugePages(1));
  }

  // 4. Call ReleaseAtLeastNPages with 1 page.
  // Since cache has 1 hugepage, it will satisfy the request (released >= 1).
  // from_huge_region will be Length(0).
  // Since adaptive release is false, it should still release from region.
  Length released;
  {
    PageHeapSpinLockHolder l;
    released = allocator_->ReleaseAtLeastNPages(
        Length(1), /*reason=*/PageReleaseReason::kReleaseMemoryToSystem);
  }

  // Verify that we released more than what was in the cache.
  EXPECT_GT(released, kPagesPerHugePage);

  // Verify that HugeRegion stats reflect the release.
  RefreshStats();
  size_t backed_after = region_stats.system_bytes - region_stats.unmapped_bytes;
  EXPECT_LT(backed_after, backed_bytes);

  // Cleanup remaining small spans.
  for (auto s : small_spans) {
    Delete(s, kSpanInfo.objects_per_span);
  }
}

TEST_P(HugePageAwareAllocatorTest, DonatedHugePages) {
  // This test verifies that we accurately measure the amount of RAM that we
  // donate to the huge page filler when making large allocations, including
  // those kept alive after we deallocate.
  static constexpr Length kSlack = Length(2);
  static constexpr Length kLargeSize = 2 * kPagesPerHugePage - kSlack;
  static constexpr Length kSmallSize = Length(1);
  const SpanAllocInfo kSpanInfo = {1, AccessDensityPrediction::kSparse};

  AllocationState large1 = New(kLargeSize, kSpanInfo);
  Length slack;
  HugeLength donated_huge_pages;
  Length abandoned_pages;

  auto RefreshStats = [&]() {
    PageHeapSpinLockHolder l;
    slack = allocator_->info().slack();
    donated_huge_pages = allocator_->DonatedHugePages();
    abandoned_pages = allocator_->AbandonedPages();
  };
  RefreshStats();

  EXPECT_EQ(slack, kSlack);
  EXPECT_EQ(donated_huge_pages, NHugePages(1));
  EXPECT_EQ(abandoned_pages, Length(0));
  EXPECT_THAT(Print(), HasSubstr("filler donations 1"));
  EXPECT_THAT(PrintInPbtxt(), HasSubstr("filler_donated_huge_pages: 1"));
  EXPECT_THAT(PrintInPbtxt(), HasSubstr("filler_abandoned_pages: 0"));

  // Make a small allocation and then free the large allocation.  Slack should
  // fall, but we've kept alive our donation to the filler.
  AllocationState small = New(kSmallSize, kSpanInfo);
  Delete(large1, kSpanInfo.objects_per_span);

  RefreshStats();

  EXPECT_EQ(slack, Length(0));
  EXPECT_EQ(donated_huge_pages, NHugePages(1));
  EXPECT_EQ(abandoned_pages, kPagesPerHugePage - kSlack);

  EXPECT_THAT(Print(), HasSubstr(absl::StrCat("filler donations 1")));
  EXPECT_THAT(PrintInPbtxt(), HasSubstr("filler_donated_huge_pages: 1"));
  EXPECT_THAT(PrintInPbtxt(),
              HasSubstr(absl::StrCat("filler_abandoned_pages: ",
                                     (kPagesPerHugePage - kSlack).raw_num())));

  // Make another large allocation.  The number of donated huge pages should
  // continue to increase.
  AllocationState large2 = New(kLargeSize, kSpanInfo);

  RefreshStats();

  EXPECT_EQ(slack, kSlack);
  EXPECT_EQ(donated_huge_pages, NHugePages(2));
  EXPECT_EQ(abandoned_pages, kPagesPerHugePage - kSlack);

  EXPECT_THAT(Print(), HasSubstr(absl::StrCat("filler donations 2")));
  EXPECT_THAT(PrintInPbtxt(), HasSubstr("filler_donated_huge_pages: 2"));
  EXPECT_THAT(PrintInPbtxt(),
              HasSubstr(absl::StrCat("filler_abandoned_pages: ",
                                     (kPagesPerHugePage - kSlack).raw_num())));

  // Deallocating the small allocation finally reduces the reduce the number of
  // donations, as we were able reassemble the huge page for large1.
  Delete(small, kSpanInfo.objects_per_span);

  RefreshStats();

  EXPECT_EQ(slack, kSlack);
  EXPECT_EQ(donated_huge_pages, NHugePages(1));
  EXPECT_EQ(abandoned_pages, Length(0));

  EXPECT_THAT(Print(), HasSubstr(absl::StrCat("filler donations 1")));
  EXPECT_THAT(PrintInPbtxt(), HasSubstr("filler_donated_huge_pages: 1"));
  EXPECT_THAT(PrintInPbtxt(), HasSubstr("filler_abandoned_pages: 0"));

  // Deallocating everything should return slack to 0 and allow large2's
  // contiguous VSS to be reassembled.
  Delete(large2, kSpanInfo.objects_per_span);

  RefreshStats();

  EXPECT_EQ(slack, Length(0));
  EXPECT_EQ(donated_huge_pages, NHugePages(0));
  EXPECT_EQ(abandoned_pages, Length(0));

  EXPECT_THAT(Print(), HasSubstr(absl::StrCat("filler donations 0")));
  EXPECT_THAT(PrintInPbtxt(), HasSubstr("filler_donated_huge_pages: 0"));
  EXPECT_THAT(PrintInPbtxt(), HasSubstr("filler_abandoned_pages: 0"));
}

// Returning a donated hugepage's large allocation while a treatment holds its
// tracker pinned leaves the hugepage fully free but parked in the filler until
// the pin is cleared.  Nothing was abandoned to the filler: the hugepage is
// reassembled as soon as it is drained.
TEST_P(HugePageAwareAllocatorTest, ParkedDonatedHugepageIsNotAbandoned) {
  static constexpr Length kSlack = Length(2);
  static constexpr Length kLargeSize = kPagesPerHugePage - kSlack;
  const SpanAllocInfo kSpanInfo = {1, AccessDensityPrediction::kSparse};

  AllocationState large = AllocatorNew(kLargeSize, kSpanInfo);
  ASSERT_TRUE(large);
  ASSERT_TRUE(large.donated);
  const HugePage hp = HugePageContaining(large.r.p);
  PageTracker* pt = allocator_->forwarder().GetHugepage(hp).Get();
  ASSERT_NE(pt, nullptr);

  HugeLength donated_huge_pages;
  Length abandoned_pages;
  auto RefreshStats = [&]() {
    PageHeapSpinLockHolder l;
    donated_huge_pages = allocator_->DonatedHugePages();
    abandoned_pages = allocator_->AbandonedPages();
  };
  RefreshStats();
  EXPECT_EQ(donated_huge_pages, NHugePages(1));
  EXPECT_EQ(abandoned_pages, Length(0));

  pt->SetDontFreeTracker(HugePageTreatmentType::kCollapse);
  AllocatorDelete(large, kSpanInfo.objects_per_span);
  RefreshStats();
  EXPECT_EQ(donated_huge_pages, NHugePages(1));
  EXPECT_EQ(abandoned_pages, Length(0));

  pt->ClearDontFreeTracker(HugePageTreatmentType::kCollapse);
  TreatHugepageTrackers(EnableCollapse::kDisabled);
  RefreshStats();
  EXPECT_EQ(donated_huge_pages, NHugePages(0));
  EXPECT_EQ(abandoned_pages, Length(0));
  CheckStats();
}

TEST_P(HugePageAwareAllocatorTest, SmallDonations) {
  // This test works with small donations (kHugePageSize/2,kHugePageSize]-bytes
  // in size to check statistics.
  static constexpr Length kSlack = Length(2);
  static constexpr Length kLargeSize = kPagesPerHugePage - kSlack;
  static constexpr Length kSmallSize = Length(1);
  static constexpr Length kSmallSize2 = kSlack;
  const SpanAllocInfo kSpanInfo = {1, AccessDensityPrediction::kSparse};

  AllocationState large1 = New(kLargeSize, kSpanInfo);
  AllocationState large2 = New(kLargeSize, kSpanInfo);

  Length slack;
  HugeLength donated_huge_pages;
  Length abandoned_pages;

  auto RefreshStats = [&]() {
    PageHeapSpinLockHolder l;
    slack = allocator_->info().slack();
    donated_huge_pages = allocator_->DonatedHugePages();
    abandoned_pages = allocator_->AbandonedPages();
  };
  RefreshStats();

  EXPECT_EQ(slack, 2 * kSlack);
  EXPECT_EQ(donated_huge_pages, NHugePages(2));
  EXPECT_EQ(abandoned_pages, Length(0));
  EXPECT_TRUE(large1.donated);
  EXPECT_TRUE(large2.donated);
  // HugePageAwareAllocatorTest.DonatedHugePages verifies Print works correctly
  // for these stats.

  // Create two small allocations.  They will be placed on different huge pages
  // since kSmallSize+kSmallSize2 > kSlack for any single huge page.
  AllocationState small1 = New(kSmallSize, kSpanInfo);
  AllocationState small2 = New(kSmallSize2, kSpanInfo);

  RefreshStats();
  EXPECT_EQ(slack, 2 * kSlack);
  EXPECT_EQ(donated_huge_pages, NHugePages(2));
  EXPECT_EQ(abandoned_pages, Length(0));
  EXPECT_FALSE(small1.donated);
  EXPECT_FALSE(small2.donated);

  // To simplify the rest of the test, swap small1/small2 as required such that
  // small1 is on the same huge page as large1, etc.  This allows us to release
  // 2 allocations from the same huge page.
  if (HugePageContaining(large1.r.p) != HugePageContaining(small1.r.p)) {
    std::swap(small1, small2);
  }
  EXPECT_EQ(HugePageContaining(large1.r.p), HugePageContaining(small1.r.p));
  EXPECT_EQ(HugePageContaining(large2.r.p), HugePageContaining(small2.r.p));

  // Release both allocations from one huge page.  Donations should tick down
  // and no pages should be considered abandoned.
  Delete(large1, kSpanInfo.objects_per_span);
  Delete(small1, kSpanInfo.objects_per_span);

  RefreshStats();
  EXPECT_EQ(slack, kSlack);
  EXPECT_EQ(donated_huge_pages, NHugePages(1));
  EXPECT_EQ(abandoned_pages, Length(0));

  // Delete the large allocation on the second huge page.  Abandoned should tick
  // up.
  Delete(large2, kSpanInfo.objects_per_span);

  RefreshStats();
  EXPECT_EQ(slack, Length(0));
  EXPECT_EQ(donated_huge_pages, NHugePages(1));
  EXPECT_EQ(abandoned_pages, kLargeSize);

  // Reuse large2 and then deallocate it.  Our abandoned count stats should not
  // be double counted.
  large2 = New(kLargeSize, kSpanInfo);

  RefreshStats();
  EXPECT_EQ(slack, kSlack);
  EXPECT_EQ(donated_huge_pages, NHugePages(1));
  EXPECT_EQ(abandoned_pages, kLargeSize);

  Delete(large2, kSpanInfo.objects_per_span);
  RefreshStats();
  EXPECT_EQ(slack, Length(0));
  EXPECT_EQ(donated_huge_pages, NHugePages(1));
  EXPECT_EQ(abandoned_pages, kLargeSize);

  // Cleanup
  Delete(small2, kSpanInfo.objects_per_span);

  RefreshStats();
  EXPECT_EQ(slack, Length(0));
  EXPECT_EQ(donated_huge_pages, NHugePages(0));
  EXPECT_EQ(abandoned_pages, Length(0));
}

TEST_P(HugePageAwareAllocatorTest, LargeDonations) {
  // A small allocation of size (kHugePageSize/2,kHugePageSize]-bytes can be
  // considered not donated if it filled in a gap on an otherwise mostly free
  // huge page that came from a donation.
  static constexpr Length kSmallSize = kPagesPerHugePage - Length(1);
  static constexpr Length kLargeSize = kPagesPerHugePage + Length(1);
  const SpanAllocInfo kSpanInfo = {1, AccessDensityPrediction::kSparse};

  // large1 donates kSmallSize bytes to the filler.
  AllocationState large = New(kLargeSize, kSpanInfo);
  Length slack;
  HugeLength donated_huge_pages;
  Length abandoned_pages;

  auto RefreshStats = [&]() {
    PageHeapSpinLockHolder l;
    slack = allocator_->info().slack();
    donated_huge_pages = allocator_->DonatedHugePages();
    abandoned_pages = allocator_->AbandonedPages();
  };
  RefreshStats();

  EXPECT_EQ(slack, kSmallSize);
  EXPECT_EQ(donated_huge_pages, NHugePages(1));
  EXPECT_EQ(abandoned_pages, Length(0));
  EXPECT_TRUE(large.donated);
  // HugePageAwareAllocatorTest.DonatedHugePages verifies Print works correctly
  // for these stats.

  AllocationState small = New(kSmallSize, kSpanInfo);
  RefreshStats();

  // TODO(b/199203282): Current slack computation is unaware that this
  // allocation is on a donated page. It assumes that kSmallSize allocation
  // would also result in a slack. We would eliminate this once abandoned count
  // subsumes slack computation.
  EXPECT_EQ(slack, kSmallSize + Length(1));
  EXPECT_EQ(donated_huge_pages, NHugePages(1));
  EXPECT_EQ(abandoned_pages, Length(0));
  EXPECT_FALSE(small.donated);

  // small is on a donated hugepage.  None of the stats should change when it is
  // deallocated.
  Delete(small, kSpanInfo.objects_per_span);
  RefreshStats();
  EXPECT_EQ(slack, kSmallSize);
  EXPECT_EQ(donated_huge_pages, NHugePages(1));
  EXPECT_EQ(abandoned_pages, Length(0));

  // Cleanup.  Deallocate large.
  Delete(large, kSpanInfo.objects_per_span);
  RefreshStats();
  EXPECT_EQ(slack, Length(0));
  EXPECT_EQ(donated_huge_pages, NHugePages(0));
  EXPECT_EQ(abandoned_pages, Length(0));
}

TEST_P(HugePageAwareAllocatorTest, TailDonation) {
  // This test makes sure that we account for tail donations alone in the
  // abandoned pages.
  static constexpr Length kSmallSize = Length(1);
  static constexpr Length kSlack = kPagesPerHugePage - Length(1);
  static constexpr Length kLargeSize = 2 * kPagesPerHugePage - kSlack;
  const SpanAllocInfo kSpanInfo = {1, AccessDensityPrediction::kSparse};

  // large donates kSlack to the filler.
  AllocationState large = New(kLargeSize, kSpanInfo);
  Length slack;
  HugeLength donated_huge_pages;
  Length abandoned_pages;

  auto RefreshStats = [&]() {
    PageHeapSpinLockHolder l;
    slack = allocator_->info().slack();
    donated_huge_pages = allocator_->DonatedHugePages();
    abandoned_pages = allocator_->AbandonedPages();
  };
  RefreshStats();

  EXPECT_EQ(slack, kSlack);
  EXPECT_EQ(donated_huge_pages, NHugePages(1));
  EXPECT_EQ(abandoned_pages, Length(0));
  EXPECT_TRUE(large.donated);

  // We should allocate small on the donated page.
  AllocationState small = New(kSmallSize, kSpanInfo);
  RefreshStats();
  EXPECT_EQ(slack, kSlack);
  EXPECT_EQ(donated_huge_pages, NHugePages(1));
  EXPECT_EQ(abandoned_pages, Length(0));
  EXPECT_FALSE(small.donated);

  // When we deallocate large, abandoned count should only account for the
  // abandoned pages from the tail huge page.
  Delete(large, kSpanInfo.objects_per_span);
  RefreshStats();
  EXPECT_EQ(slack, Length(0));
  EXPECT_EQ(donated_huge_pages, NHugePages(1));
  EXPECT_EQ(abandoned_pages, Length(1));

  // small is on a donated hugepage. Cleanup.
  Delete(small, kSpanInfo.objects_per_span);
  RefreshStats();
  EXPECT_EQ(slack, Length(0));
  EXPECT_EQ(donated_huge_pages, NHugePages(0));
  EXPECT_EQ(abandoned_pages, Length(0));

  // large donates kSlack to the filler.
  large = New(kLargeSize, kSpanInfo);
  RefreshStats();
  EXPECT_EQ(slack, kSlack);
  EXPECT_EQ(donated_huge_pages, NHugePages(1));
  EXPECT_EQ(abandoned_pages, Length(0));
  EXPECT_TRUE(large.donated);

  // We should allocate small on the donated page.
  small = New(kSmallSize, kSpanInfo);
  RefreshStats();
  EXPECT_EQ(slack, kSlack);
  EXPECT_EQ(donated_huge_pages, NHugePages(1));
  EXPECT_EQ(abandoned_pages, Length(0));

  // If we delete small first, abandoned_pages should not tick up.
  Delete(small, kSpanInfo.objects_per_span);
  RefreshStats();
  EXPECT_EQ(slack, kSlack);
  EXPECT_EQ(donated_huge_pages, NHugePages(1));
  EXPECT_EQ(abandoned_pages, Length(0));

  // Deallocating large. Cleanup. All stats should reset to zero.
  Delete(large, kSpanInfo.objects_per_span);
  RefreshStats();
  EXPECT_EQ(slack, Length(0));
  EXPECT_EQ(donated_huge_pages, NHugePages(0));
  EXPECT_EQ(abandoned_pages, Length(0));
}

TEST_P(HugePageAwareAllocatorTest, UnbackFailureOnPutClearsReleased) {
  // Setup: Pack two sparse allocations onto a single hugepage and partially
  // subrelease it.
  const SpanAllocInfo kSpanInfo = {1, AccessDensityPrediction::kSparse};
  AllocationState s1 = New(Length(10), kSpanInfo);
  AllocationState s2 = New(Length(10), kSpanInfo);
  ASSERT_EQ(HugePageContaining(s1.r.start_addr()),
            HugePageContaining(s2.r.start_addr()));

  auto GetStats = [&]() {
    PageHeapSpinLockHolder l;
    return allocator_->stats();
  };
  ASSERT_EQ(GetStats().system_bytes, kHugePageSize);
  ASSERT_EQ(GetStats().free_bytes, (kPagesPerHugePage - Length(20)).in_bytes());
  ASSERT_EQ(GetStats().unmapped_bytes, 0);

  Delete(s1, 1);
  ASSERT_EQ(GetStats().system_bytes, kHugePageSize);
  ASSERT_EQ(GetStats().free_bytes, (kPagesPerHugePage - Length(10)).in_bytes());
  ASSERT_EQ(GetStats().unmapped_bytes, 0);

  Length released =
      ReleasePages(Length(10), PageReleaseReason::kProcessBackgroundActions);
  ASSERT_GT(released, Length(0));
  ASSERT_EQ(GetStats().system_bytes, kHugePageSize);
  ASSERT_EQ(GetStats().free_bytes, 0);
  ASSERT_EQ(GetStats().unmapped_bytes, released.in_bytes());

  // Simulate system-level unback/page-release failures.
  allocator_->forwarder().set_release_succeeds(false);

  // Deallocate the last active chunk. This triggers a full unback of the
  // remaining pages. We expect to have no unmapped memory as unbacking failed
  // and we would rather err high on RSS usage than err low.
  Delete(s2, 1);

  EXPECT_EQ(GetStats().system_bytes, kHugePageSize);
  EXPECT_EQ(GetStats().free_bytes, kHugePageSize);
  EXPECT_EQ(GetStats().unmapped_bytes, 0);

  allocator_->forwarder().set_release_succeeds(true);
}

TEST_P(HugePageAwareAllocatorTest, NotDonated) {
  // A small allocation of size (kHugePageSize/2,kHugePageSize]-bytes can be
  // considered not donated if it filled in a gap on an otherwise mostly free
  // huge page.
  static constexpr Length kSmallSize = Length(1);
  static constexpr Length kLargeSize = kPagesPerHugePage - kSmallSize;
  const SpanAllocInfo kSpanInfo = {1, AccessDensityPrediction::kSparse};

  AllocationState small = New(kSmallSize, kSpanInfo);

  Length slack;
  HugeLength donated_huge_pages;
  Length abandoned_pages;

  auto RefreshStats = [&]() {
    PageHeapSpinLockHolder l;
    slack = allocator_->info().slack();
    donated_huge_pages = allocator_->DonatedHugePages();
    abandoned_pages = allocator_->AbandonedPages();
  };
  RefreshStats();

  EXPECT_EQ(slack, Length(0));
  EXPECT_EQ(donated_huge_pages, NHugePages(0));
  EXPECT_EQ(abandoned_pages, Length(0));
  EXPECT_FALSE(small.donated);

  // We should allocate large on the free huge page. That is, this allocation
  // should not cause any donations to filler.
  AllocationState large = New(kLargeSize, kSpanInfo);

  RefreshStats();
  // large contributes slack, but isn't donated.
  EXPECT_EQ(slack, kSmallSize);
  EXPECT_EQ(donated_huge_pages, NHugePages(0));
  EXPECT_FALSE(large.donated);
  EXPECT_EQ(abandoned_pages, Length(0));

  Delete(large, kSpanInfo.objects_per_span);
  RefreshStats();
  // large contributes slack, but isn't donated.
  EXPECT_EQ(slack, Length(0));
  EXPECT_EQ(donated_huge_pages, NHugePages(0));
  EXPECT_EQ(abandoned_pages, Length(0));

  // Cleanup.
  Delete(small, kSpanInfo.objects_per_span);
  RefreshStats();
  EXPECT_EQ(slack, Length(0));
  EXPECT_EQ(donated_huge_pages, NHugePages(0));
  EXPECT_EQ(abandoned_pages, Length(0));
}

TEST_P(HugePageAwareAllocatorTest, ReassembleCoalescedDonation) {
  const Length kOneAndHalfHugePages = kPagesPerHugePage + kPagesPerHugePage / 2;
  const Length kTwoHugePages = 2 * kPagesPerHugePage;
  const SpanAllocInfo kSpanInfo = {1, AccessDensityPrediction::kSparse};

  auto GetStats = [&]() {
    PageHeapSpinLockHolder l;
    return allocator_->stats();
  };

  AllocationState span1 = New(kOneAndHalfHugePages, kSpanInfo);
  ASSERT_TRUE(span1);
  EXPECT_EQ(GetStats().system_bytes, 2 * kHugePageSize);

  Delete(span1, kSpanInfo.objects_per_span);

  // Allocate 2 full huge pages. Because the 1-hugepage run and 0.5-hugepage
  // donated run coalesced back into a contiguous 2-hugepage range in HugeCache,
  // this allocation should be satisfied from HugeCache without expanding
  // system_bytes.
  AllocationState span2 = New(kTwoHugePages, kSpanInfo);
  ASSERT_TRUE(span2);
  EXPECT_EQ(GetStats().system_bytes, 2 * kHugePageSize);

  Delete(span2, kSpanInfo.objects_per_span);
}

TEST_P(HugePageAwareAllocatorTest, PageMapInterference) {
  // This test manipulates the test HugePageAwareAllocator while making
  // allocations/deallocations that interact with the real PageAllocator. The
  // two share a global PageMap.
  //
  // If this test begins failing, the two are likely conflicting by violating
  // invariants in the PageMap.
  const SpanAllocInfo kSpanInfo = {1, AccessDensityPrediction::kSparse};
  std::vector<AllocationState> allocs;

  for (int i : {10, 20, 30}) {
    auto n = Length(i << 7);
    allocs.push_back(New(n, kSpanInfo));
  }

  for (auto a : allocs) {
    Delete(a, kSpanInfo.objects_per_span);
  }

  allocs.clear();

  // Do the same, but allocate something on the real page heap.
  for (int i : {10, 20, 30}) {
    auto n = Length(i << 7);
    allocs.push_back(New(n, kSpanInfo));

    ::operator delete(::operator new(1 << 20));
  }

  for (auto a : allocs) {
    Delete(a, kSpanInfo.objects_per_span);
  }
}

TEST_P(HugePageAwareAllocatorTest, LargeSmall) {
  const int kIters = 2000;
  const Length kSmallPages = Length(1);
  // Large block must be larger than 1 huge page.
  const Length kLargePages = 2 * kPagesPerHugePage - kSmallPages;
  const SpanAllocInfo kSpanInfo = {1, AccessDensityPrediction::kSparse};
  std::vector<AllocationState> small_allocs;

  // Repeatedly allocate large and small allocations that fit into a multiple of
  // huge pages.  The large allocations are short lived and the small
  // allocations are long-lived.  We want to refrain from growing the heap size
  // without bound, keeping many huge pages alive because of the small
  // allocations.
  for (int i = 0; i < kIters; i++) {
    AllocationState large = New(kLargePages, kSpanInfo);
    ASSERT_TRUE(large);
    AllocationState small = New(kSmallPages, kSpanInfo);
    ASSERT_TRUE(small);

    small_allocs.push_back(small);
    Delete(large, kSpanInfo.objects_per_span);
  }

  BackingStats stats;
  {
    PageHeapSpinLockHolder l;
    stats = allocator_->stats();
  }

  constexpr size_t kBufferSize = 1024 * 1024;
  char buffer[kBufferSize];
  PageFlags pageflags;
  Printer printer(buffer, kBufferSize);
  allocator_->Print(printer, pageflags);
  // Verify that we have less free memory than we allocated in total. We have
  // to account for bytes tied up in the cache.
  EXPECT_LE(stats.free_bytes - allocator_->cache()->size().in_bytes(),
            kSmallPages.in_bytes() * kIters)
      << printer.view();

  for (AllocationState small : small_allocs) {
    Delete(small, kSpanInfo.objects_per_span);
  }
}

// Tests an edge case in hugepage donation behavior.
TEST_P(HugePageAwareAllocatorTest, DonatedPageLists) {
  const Length kSmallPages = Length(1);
  // Large block must be larger than 1 huge page.
  const Length kLargePages = 2 * kPagesPerHugePage - 2 * kSmallPages;
  const SpanAllocInfo kSpanInfo = {1, AccessDensityPrediction::kSparse};

  AllocationState large = New(kLargePages, kSpanInfo);
  ASSERT_TRUE(large);

  // Allocating small1 moves the backing huge page off of the donated pages
  // list.
  AllocationState small1 = New(kSmallPages, kSpanInfo);
  ASSERT_TRUE(small1);
  // This delete needs to have put the origin PageTracker back onto the right
  // free list.
  Delete(small1, kSpanInfo.objects_per_span);

  // This otherwise fails.
  AllocationState small2 = New(kSmallPages, kSpanInfo);
  ASSERT_TRUE(small2);
  Delete(small2, kSpanInfo.objects_per_span);

  // Clean up.
  Delete(large, kSpanInfo.objects_per_span);
}

TEST_P(HugePageAwareAllocatorTest, DonationAccounting) {
  const Length kSmallPages = Length(2);
  const Length kOneHugePageDonation = kPagesPerHugePage - kSmallPages;
  const Length kMultipleHugePagesDonation = 3 * kPagesPerHugePage - kSmallPages;
  const SpanAllocInfo kSpanInfo = {1, AccessDensityPrediction::kSparse};

  // Each of these allocations should count as one donation, but only if they
  // are actually being reused.
  AllocationState large = New(kOneHugePageDonation, kSpanInfo);
  ASSERT_TRUE(large);

  // This allocation ensures that the donation is not counted.
  AllocationState small = New(kSmallPages, kSpanInfo);
  ASSERT_TRUE(small);

  AllocationState large2 = New(kMultipleHugePagesDonation, kSpanInfo);
  ASSERT_TRUE(large2);

  // This allocation ensures that the donation is not counted.
  AllocationState small2 = New(kSmallPages, kSpanInfo);
  ASSERT_TRUE(small2);

  AllocationState large3 = New(kOneHugePageDonation, kSpanInfo);
  ASSERT_TRUE(large3);

  AllocationState large4 = New(kMultipleHugePagesDonation, kSpanInfo);
  ASSERT_TRUE(large4);

  HugeLength donated;
  // Check donation count.
  {
    PageHeapSpinLockHolder l;
    donated = allocator_->DonatedHugePages();
  }
  EXPECT_EQ(donated, NHugePages(4));

  // Clean up.
  Delete(large, kSpanInfo.objects_per_span);
  Delete(large2, kSpanInfo.objects_per_span);
  Delete(large3, kSpanInfo.objects_per_span);
  Delete(large4, kSpanInfo.objects_per_span);
  Delete(small, kSpanInfo.objects_per_span);
  Delete(small2, kSpanInfo.objects_per_span);

  // Check donation count.
  {
    PageHeapSpinLockHolder l;
    donated = allocator_->DonatedHugePages();
  }
  EXPECT_EQ(donated, NHugePages(0));
}

// We'd like to test OOM behavior but this, err, OOMs. :)
// (Usable manually in controlled environments.
TEST_P(HugePageAwareAllocatorTest, DISABLED_OOM) {
  std::vector<AllocationState> objs;
  auto n = Length(1);
  const SpanAllocInfo kSpanInfo = {1, AccessDensityPrediction::kSparse};
  while (true) {
    AllocationState s = New(n, kSpanInfo);
    if (!s) break;
    objs.push_back(s);
    n *= 2;
  }
  for (auto s : objs) {
    Delete(s, kSpanInfo.objects_per_span);
  }
}

struct MemoryBytes {
  uint64_t virt;
  uint64_t phys;
};

int64_t pagesize = GetPageSize();

static size_t BytesInCore(void* p, size_t len) {
  static const size_t kBufSize = 1024;
  unsigned char buf[kBufSize];
  const size_t kChunk = pagesize * kBufSize;
  size_t resident = 0;
  while (len > 0) {
    // We call mincore in bounded size chunks (though typically one
    // chunk will cover an entire request.)
    const size_t chunk_len = std::min(kChunk, len);
    TC_CHECK_EQ(0, mincore(p, chunk_len, buf), "errno=%d", errno);
    const size_t lim = chunk_len / pagesize;
    for (size_t i = 0; i < lim; ++i) {
      if (buf[i] & 1) resident += pagesize;
    }
    len -= chunk_len;
    p = static_cast<char*>(p) + chunk_len;
  }

  return resident;
}

// Is any page of this hugepage resident?
bool HugePageResident(HugePage p) {
  return BytesInCore(p.start_addr(), kHugePageSize) > 0;
}

void Touch(PageId p) {
  // a tcmalloc-page may contain more than an actual kernel page
  volatile char* base = reinterpret_cast<char*>(p.start_addr());
  static size_t kActualPages = std::max<size_t>(kPageSize / pagesize, 1);
  for (int i = 0; i < kActualPages; ++i) {
    base[i * pagesize] = 1;
  }
}

// Fault an entire hugepage, as if THP chose to do so on an entirely
// empty hugepage. (In real life, this will usually, but not always,
// happen: we make sure it does so our accounting is accurate.)
void Touch(HugePage hp) {
  PageId p = hp.first_page();
  const PageId lim = p + kPagesPerHugePage;
  while (p < lim) {
    Touch(p);
    ++p;
  }
}

// Fault in memory across a span (SystemBack doesn't always do this.)
void TouchTHP(AllocationState s) {
  PageId p = s.r.p;
  PageId lim = s.r.p + s.r.n - Length(1);
  HugePage last = HugePageContaining(nullptr);
  while (p <= lim) {
    HugePage hp = HugePageContaining(p);
    // Suppose that we are touching a hugepage for the first time (it
    // is entirely non-resident.) The page fault we take will usually
    // be promoted to a full transparent hugepage, and our accounting
    // assumes this is true.  But we can't actually guarantee that
    // (the kernel won't wait if memory is too fragmented.)  Do it ourselves
    // by hand, to ensure our mincore() calculations return the right answers.
    if (hp != last && !HugePageResident(hp)) {
      last = hp;
      Touch(hp);
    }

    // Regardless of whether we've optimistically faulted in a
    // hugepage, we also touch each page in the span.
    Touch(p);
    ++p;
  }
}

// Similar to above but much more careful about touching memory / mallocing
// and without the validation
class StatTest : public testing::Test {
 protected:
  StatTest() = default;

  class Forwarder : public StaticForwarder<Static, tc_globals> {
   public:
    MemoryBytes Memory() {
      MemoryBytes b = {0, 0};
      for (int i = 0; i < n_; ++i) {
        void* p = allocs_[i].first;
        size_t len = allocs_[i].second;
        b.virt += len;
        b.phys += BytesInCore(p, len);
      }

      return b;
    }

    // Provide hooked versions of AllocatePages
    AddressRange AllocatePages(size_t bytes, size_t align, MemoryTag tag) {
      auto& underlying = *static_cast<StaticForwarder*>(this);
      auto range = underlying.AllocatePages(bytes, align, tag);

      // we only support so many allocations here for simplicity
      TC_CHECK_LT(n_, kNumAllocs);
      if (tag != MemoryTag::kMetadata) {
        allocs_[n_] = {range.ptr, range.bytes};
        n_++;
      }

      return range;
    }

    void ShrinkToUsageLimit(Length n, bool may_have_grown) {}

   private:
    static constexpr size_t kNumAllocs = 1000;
    size_t n_ = 0;
    std::pair<void*, size_t> allocs_[kNumAllocs] = {};
  };

  using HookedAllocator =
      huge_page_allocator_internal::HugePageAwareAllocator<Forwarder>;

  // Carefully get memory usage without touching anything.
  MemoryBytes GetSystemBytes() { return alloc_->forwarder().Memory(); }

  // This is essentially a test case set up, but run manually -
  // we can't guarantee gunit won't malloc between.
  void PrepTest() {
    memset(buf_, 0, sizeof(buf_));
    alloc_ = new (buf_)
        HookedAllocator(HugePageAwareAllocatorOptions{MemoryTag::kNormal});
  }

  ~StatTest() override = default;

  BackingStats Stats() {
    PageHeapSpinLockHolder l;
    BackingStats stats = alloc_->stats();
    return stats;
  }

  // Use bigger allocs here to ensure growth:
  Length RandomAllocSize(absl::BitGenRef rng) {
    // Since we touch all of the pages, try to avoid OOM'ing by limiting the
    // number of big allocations.
    const Length kMaxBigAllocs = Length(4096);

    if (big_allocs_ < kMaxBigAllocs && absl::Bernoulli(rng, 1.0 / 50)) {
      auto n =
          Length(1024 * (1 + absl::LogUniform<int32_t>(rng, 0, (1 << 9) - 1)));
      n += Length(absl::Uniform<int32_t>(rng, 0, 1024));
      big_allocs_ += n;
      return n;
    }
    return Length(1 + absl::LogUniform<int32_t>(rng, 0, (1 << 10) - 1));
  }

  AllocationState Alloc(Length n, SpanAllocInfo span_info) {
    AllocationState span = alloc_->New(n, span_info);
    TouchTHP(span);
    TC_CHECK_LE(n, span.r.n);
    n = span.r.n;
    if (n > longest_) longest_ = n;
    total_ += n;
    if (total_ > peak_) peak_ = total_;
    return span;
  }

  void Free(AllocationState s, SpanAllocInfo span_info) {
    Length n = s.r.n;
    total_ -= n;
    PageHeapSpinLockHolder l;
    alloc_->Delete(s, span_info);
  }

  void CheckStats() {
    MemoryBytes here = GetSystemBytes();
    BackingStats stats = Stats();
    SmallSpanStats small;
    LargeSpanStats large;
    {
      PageHeapSpinLockHolder l;
      alloc_->GetSmallSpanStats(&small);
      alloc_->GetLargeSpanStats(&large);
    }

    size_t span_stats_free_bytes = 0, span_stats_released_bytes = 0;
    for (auto i = Length(0); i < kMaxPages; ++i) {
      span_stats_free_bytes += i.in_bytes() * small.normal_length[i.raw_num()];
      span_stats_released_bytes +=
          i.in_bytes() * small.returned_length[i.raw_num()];
    }
    span_stats_free_bytes += large.normal_pages.in_bytes();
    span_stats_released_bytes += large.returned_pages.in_bytes();

    const size_t alloced_bytes = total_.in_bytes();
    ASSERT_EQ(here.virt, stats.system_bytes);
    const size_t actual_unmapped = here.virt - here.phys;
    ASSERT_EQ(actual_unmapped, stats.unmapped_bytes);
    ASSERT_EQ(here.phys, stats.free_bytes + alloced_bytes);
    ASSERT_EQ(alloced_bytes,
              stats.system_bytes - stats.free_bytes - stats.unmapped_bytes);
    ASSERT_EQ(stats.free_bytes, span_stats_free_bytes);
    ASSERT_EQ(stats.unmapped_bytes, span_stats_released_bytes);
  }

  char buf_[sizeof(HookedAllocator)];
  HookedAllocator* alloc_;

  Length total_;
  Length longest_;
  Length peak_;
  Length big_allocs_;
};

TEST_F(StatTest, Basic) {
  static const size_t kNumAllocs = 500;
  const SpanAllocInfo kSpanInfo = {1, AccessDensityPrediction::kSparse};
  absl::BitGen rng;
  AllocationState allocs[kNumAllocs];

  PrepTest();
  // DO NOT MALLOC ANYTHING BELOW THIS LINE!  WE'RE TRYING TO CAREFULLY COUNT
  // ALLOCATIONS.
  // (note we can't stop background threads, but hopefully they're idle enough.)

  for (int i = 0; i < kNumAllocs; ++i) {
    Length k = RandomAllocSize(rng);
    allocs[i] = Alloc(k, kSpanInfo);
    // stats are expensive, don't always check
    if (i % 10 != 0) continue;
    CheckStats();
  }

  static const size_t kReps = 1000;
  for (int i = 0; i < kReps; ++i) {
    size_t index = absl::Uniform<int32_t>(rng, 0, kNumAllocs);

    Free(allocs[index], kSpanInfo);
    Length k = RandomAllocSize(rng);
    allocs[index] = Alloc(k, kSpanInfo);

    if (absl::Bernoulli(rng, 1.0 / 3)) {
      Length pages(absl::LogUniform<int32_t>(rng, 0, (1 << 10) - 1) + 1);
      PageHeapSpinLockHolder l;
      (void)alloc_->ReleaseAtLeastNPages(
          pages, /*reason=*/PageReleaseReason::kReleaseMemoryToSystem);
    }

    // stats are expensive, don't always check
    if (i % 10 != 0) continue;
    CheckStats();
  }

  for (int i = 0; i < kNumAllocs; ++i) {
    Free(allocs[i], kSpanInfo);
    if (i % 10 != 0) continue;
    CheckStats();
  }

  {
    CheckStats();
    pageheap_lock.lock();
    auto final_stats = alloc_->stats();
    pageheap_lock.unlock();
    ASSERT_EQ(final_stats.free_bytes + final_stats.unmapped_bytes,
              final_stats.system_bytes);
  }

  // test over, malloc all you like
}

TEST_P(HugePageAwareAllocatorTest, ParallelRelease) {
  ThreadManager threads;
  constexpr int kThreads = 10;
  const SpanAllocInfo kSpanInfo = {1, AccessDensityPrediction::kSparse};

  struct ABSL_CACHELINE_ALIGNED Metadata {
    absl::BitGen rng;
    std::vector<AllocationState> spans;
  };

  std::vector<Metadata> metadata;
  metadata.resize(kThreads);

  threads.Start(kThreads, [&](int thread_id) {
    Metadata& m = metadata[thread_id];

    if (thread_id == 0) {
      ReleasePages(Length(absl::Uniform(m.rng, 1, 1 << 10)),
                   /*reason=*/PageReleaseReason::kReleaseMemoryToSystem);
      return;
    } else if (thread_id == 1) {
      benchmark::DoNotOptimize(Print());
      return;
    } else if (thread_id == 2) {
      TreatHugepageTrackers(EnableCollapse::kEnabled);
      return;
    }

    if (absl::Bernoulli(m.rng, 0.6) || m.spans.empty()) {
      AllocationState s =
          AllocatorNew(Length(absl::LogUniform(m.rng, 1, 1 << 10)), kSpanInfo);
      TC_CHECK(s);
      m.spans.push_back(s);
    } else {
      size_t index = absl::Uniform<size_t>(m.rng, 0, m.spans.size());

      AllocationState back = m.spans.back();
      AllocationState s = m.spans[index];
      m.spans[index] = back;
      m.spans.pop_back();

      AllocatorDelete(s, kSpanInfo.objects_per_span);
    }
  });

  absl::SleepFor(absl::Milliseconds(100));

  threads.Stop();

  for (auto& m : metadata) {
    for (AllocationState s : m.spans) {
      AllocatorDelete(s, kSpanInfo.objects_per_span);
    }
  }
}

TEST_P(HugePageAwareAllocatorTest, StressCollapse) {
  constexpr int kAllocThreads = 10;
  const SpanAllocInfo kSpanInfo = {1, AccessDensityPrediction::kSparse};

  struct ABSL_CACHELINE_ALIGNED Metadata {
    absl::BitGen rng;
    std::vector<AllocationState> spans;
  };

  std::vector<Metadata> metadata;
  metadata.resize(kAllocThreads);
  allocator_->forwarder().set_collapse_succeeds(true);
  allocator_->forwarder().set_error_number(0);

  auto collapse_func = [&](const std::atomic<bool>& done) {
    absl::BitGen rng;
    while (!done.load(std::memory_order_acquire)) {
      allocator_->forwarder().set_collapse_succeeds(absl::Bernoulli(rng, 0.5));
      int error = absl::Uniform(rng, 0, 5);
      switch (error) {
        case 0:
          allocator_->forwarder().set_error_number(ENOMEM);
          break;
        case 1:
          allocator_->forwarder().set_error_number(EAGAIN);
          break;
        case 2:
          allocator_->forwarder().set_error_number(EBUSY);
          break;
        case 3:
          allocator_->forwarder().set_error_number(EINVAL);
          break;
        default:
          allocator_->forwarder().set_error_number(error);
          break;
      }

      allocator_->forwarder().enable_unfiltered_collapse.set(
          absl::Bernoulli(rng, 0.5) ? EnableUnfilteredCollapse::kEnabled
                                    : EnableUnfilteredCollapse::kDisabled);
      allocator_->forwarder().preserve_donated_on_collapse.set(
          absl::Bernoulli(rng, 0.5) ? PreserveDonatedOnCollapse::kEnabled
                                    : PreserveDonatedOnCollapse::kDisabled);
      TreatHugepageTrackers(EnableCollapse::kEnabled);
    }
  };

  auto alloc_func = [&](int thread_id, const std::atomic<bool>& done) {
    Metadata& m = metadata[thread_id];

    while (!done.load(std::memory_order_acquire)) {
      if (absl::Bernoulli(m.rng, 0.6) || m.spans.empty()) {
        AllocationState s = AllocatorNew(
            Length(absl::LogUniform(m.rng, 1, 1 << 10)), kSpanInfo);
        TC_CHECK(s);
        m.spans.push_back(s);
      } else {
        size_t index = absl::Uniform<size_t>(m.rng, 0, m.spans.size());

        AllocationState back = m.spans.back();
        AllocationState s = m.spans[index];
        m.spans[index] = back;
        m.spans.pop_back();

        AllocatorDelete(s, kSpanInfo.objects_per_span);
      }
    }
  };

  auto release_func = [&](const std::atomic<bool>& done) {
    absl::BitGen rng;
    while (!done.load(std::memory_order_acquire)) {
      ReleasePages(Length(absl::Uniform(rng, 1, 1 << 10)),
                   /*reason=*/PageReleaseReason::kReleaseMemoryToSystem);
    }
  };

  std::atomic<bool> done(false);

  std::thread collapse_thread = std::thread(collapse_func, std::ref(done));
  std::thread release_thread = std::thread(release_func, std::ref(done));
  std::vector<std::thread> alloc_threads;
  for (int i = 0; i < kAllocThreads; ++i) {
    alloc_threads.push_back(std::thread(alloc_func, i, std::ref(done)));
  }
  absl::SleepFor(absl::Milliseconds(100));
  done.store(true, std::memory_order_release);

  collapse_thread.join();
  release_thread.join();
  for (auto& thread : alloc_threads) {
    thread.join();
  }

  for (auto& m : metadata) {
    for (AllocationState s : m.spans) {
      AllocatorDelete(s, kSpanInfo.objects_per_span);
    }
  }
}
INSTANTIATE_TEST_SUITE_P(
    All, HugePageAwareAllocatorTest,
    testing::Combine(
        testing::Values(HugeRegionUsageOption::kDefault,
                        HugeRegionUsageOption::kUseForAllLargeAllocs),
        testing::Bool()),
    [](const testing::TestParamInfo<HugePageAwareAllocatorTest::ParamType>&
           info) {
      return absl::StrCat(
          std::get<0>(info.param), "_",
          std::get<1>(info.param) ? "BackingEnabled" : "BackingDisabled");
    });

// This is set to ensure that .in_bytes() doesn't overflow 64-bit size_t.
inline constexpr Length kMaxLength =
    Length(std::numeric_limits<int32_t>::max());

using FakeHugePageAwareAllocator =
    huge_page_allocator_internal::HugePageAwareAllocator<
        huge_page_allocator_internal::FakeHugePageStaticForwarder>;
struct SpanDeleter {
  explicit SpanDeleter(FakeHugePageAwareAllocator* absl_nonnull allocator)
      : allocator(*allocator) {}

  void operator()(AllocationState s) ABSL_LOCKS_EXCLUDED(pageheap_lock) {
    PageHeapSpinLockHolder l;
    allocator.Delete(s, {.objects_per_span = 1,
                         .density = AccessDensityPrediction::kSparse});
  }

  FakeHugePageAwareAllocator& allocator;
};

class SpanHandle {
 public:
  SpanHandle() = default;
  SpanHandle(AllocationState res, FakeHugePageAwareAllocator* alloc)
      : res_(res), alloc_(alloc) {}
  ~SpanHandle() { reset(); }

  SpanHandle(const SpanHandle&) = delete;
  SpanHandle& operator=(const SpanHandle&) = delete;

  SpanHandle(SpanHandle&& o) noexcept : res_(o.res_), alloc_(o.alloc_) {
    o.res_ = {};
    o.alloc_ = nullptr;
  }
  SpanHandle& operator=(SpanHandle&& o) noexcept {
    if (this != &o) {
      reset();
      res_ = o.res_;
      alloc_ = o.alloc_;
      o.res_ = {};
      o.alloc_ = nullptr;
    }
    return *this;
  }

  void reset() {
    if (res_ && alloc_) {
      SpanDeleter deleter(alloc_);
      deleter(res_);
      res_ = {};
      alloc_ = nullptr;
    }
  }

  explicit operator bool() const { return static_cast<bool>(res_); }
  friend bool operator!=(const SpanHandle& h, std::nullptr_t) {
    return static_cast<bool>(h.res_);
  }

  AllocationState result() const { return res_; }

 private:
  AllocationState res_;
  FakeHugePageAwareAllocator* alloc_ = nullptr;
};

class GetReleaseStatsTest : public testing::Test {
 public:
  void SetUp() override {
    // Use SetUp instead of a constructor so that we can make assertions.
    if (previous_factory_ != nullptr) {
      MallocExtension::SetRegionFactory(&factory_);
    }

    allocator_ = new (allocator_storage_.data())
        FakeHugePageAwareAllocator({.tag = MemoryTag::kNormal});

    allocator_->forwarder().hpaa_subrelease.set(/*value=*/false);
    allocator_->forwarder().filler_skip_subrelease_short_interval.set(
        absl::ZeroDuration());
    allocator_->forwarder().filler_skip_subrelease_long_interval.set(
        absl::ZeroDuration());

    ASSERT_EQ(ReleaseAtLeastNPagesBreakingHugepages(
                  kMaxLength,
                  /*reason=*/PageReleaseReason::kReleaseMemoryToSystem),
              Length(0));

    ASSERT_EQ(GetReleaseStats(), PageReleaseStats{});
  }

  ~GetReleaseStatsTest() override {
    ReleaseAtLeastNPagesBreakingHugepages(
        Length(std::numeric_limits<size_t>::max()),
        /*reason=*/PageReleaseReason::kReleaseMemoryToSystem);

    if (previous_factory_ != nullptr) {
      MallocExtension::SetRegionFactory(previous_factory_);
    }
  };

  FakeHugePageAwareAllocator& allocator() { return *allocator_; }

  PageReleaseStats GetReleaseStats() ABSL_LOCKS_EXCLUDED(pageheap_lock) {
    const PageHeapSpinLockHolder l;
    return allocator().GetReleaseStats();
  }

  SpanHandle New(Length n, AccessDensityPrediction density =
                               AccessDensityPrediction::kDense)
      ABSL_LOCKS_EXCLUDED(pageheap_lock) {
    return SpanHandle(
        allocator().New(n, {.objects_per_span = 1, .density = density}),
        &allocator());
  }

  Length ReleaseAtLeastNPages(Length n, PageReleaseReason reason)
      ABSL_LOCKS_EXCLUDED(pageheap_lock) {
    const PageHeapSpinLockHolder l;
    return allocator().ReleaseAtLeastNPages(n, reason);
  }

  Length ReleaseAtLeastNPagesBreakingHugepages(Length n,
                                               PageReleaseReason reason)
      ABSL_LOCKS_EXCLUDED(pageheap_lock) {
    const PageHeapSpinLockHolder l;
    return allocator().ReleaseAtLeastNPagesBreakingHugepages(n, reason);
  }

 protected:
  AddressRegionFactory* const previous_factory_ =
      MallocExtension::GetRegionFactory();

  ExtraRegionFactory factory_{previous_factory_};

  alignas(FakeHugePageAwareAllocator) std::array<
      unsigned char, sizeof(FakeHugePageAwareAllocator)> allocator_storage_;
  FakeHugePageAwareAllocator* allocator_;
};

TEST_F(GetReleaseStatsTest, GetReleaseStats) {
  SpanHandle huge_page = New(kPagesPerHugePage);
  ASSERT_TRUE(huge_page != nullptr);
  EXPECT_EQ(GetReleaseStats(), PageReleaseStats{});

  EXPECT_EQ(ReleaseAtLeastNPages(
                kMaxLength,
                /*reason=*/PageReleaseReason::kReleaseMemoryToSystem),
            Length(0));
  EXPECT_EQ(GetReleaseStats(), PageReleaseStats{});

  huge_page.reset();
  EXPECT_EQ(GetReleaseStats(), PageReleaseStats{});

  EXPECT_EQ(ReleaseAtLeastNPages(
                kMaxLength,
                /*reason=*/PageReleaseReason::kReleaseMemoryToSystem),
            kPagesPerHugePage);
  EXPECT_EQ(GetReleaseStats(),
            (PageReleaseStats{
                .total = kPagesPerHugePage,
                .release_memory_to_system = kPagesPerHugePage,
            }));
}

TEST_F(GetReleaseStatsTest, ReasonsTrackedSeparately) {
  SpanHandle release_memory_to_system = New(kPagesPerHugePage);
  ASSERT_TRUE(release_memory_to_system != nullptr);

  SpanHandle process_background_actions = New(kPagesPerHugePage);
  ASSERT_TRUE(process_background_actions != nullptr);

  SpanHandle soft_limit_exceeded = New(kPagesPerHugePage);
  ASSERT_TRUE(soft_limit_exceeded != nullptr);

  SpanHandle hard_limit_exceeded = New(kPagesPerHugePage);
  ASSERT_TRUE(hard_limit_exceeded != nullptr);

  EXPECT_EQ(
      ReleaseAtLeastNPages(
          kMaxLength, /*reason=*/PageReleaseReason::kReleaseMemoryToSystem),
      Length(0));

  release_memory_to_system.reset();
  EXPECT_EQ(
      ReleaseAtLeastNPages(
          kMaxLength, /*reason=*/PageReleaseReason::kReleaseMemoryToSystem),
      kPagesPerHugePage);
  EXPECT_EQ(GetReleaseStats(),
            (PageReleaseStats{
                .total = kPagesPerHugePage,
                .release_memory_to_system = kPagesPerHugePage,
            }));

  process_background_actions.reset();
  EXPECT_EQ(
      ReleaseAtLeastNPages(
          kMaxLength, /*reason=*/PageReleaseReason::kProcessBackgroundActions),
      kPagesPerHugePage);
  EXPECT_EQ(GetReleaseStats(),
            (PageReleaseStats{
                .total = kPagesPerHugePage * 2,
                .release_memory_to_system = kPagesPerHugePage,
                .process_background_actions = kPagesPerHugePage,
            }));

  soft_limit_exceeded.reset();
  EXPECT_EQ(ReleaseAtLeastNPages(
                kMaxLength, /*reason=*/PageReleaseReason::kSoftLimitExceeded),
            kPagesPerHugePage);
  EXPECT_EQ(GetReleaseStats(),
            (PageReleaseStats{
                .total = kPagesPerHugePage * 3,
                .release_memory_to_system = kPagesPerHugePage,
                .process_background_actions = kPagesPerHugePage,
                .soft_limit_exceeded = kPagesPerHugePage,
            }));

  hard_limit_exceeded.reset();
  EXPECT_EQ(ReleaseAtLeastNPages(
                kMaxLength, /*reason=*/PageReleaseReason::kHardLimitExceeded),
            kPagesPerHugePage);
  EXPECT_EQ(GetReleaseStats(),
            (PageReleaseStats{
                .total = kPagesPerHugePage * 4,
                .release_memory_to_system = kPagesPerHugePage,
                .process_background_actions = kPagesPerHugePage,
                .soft_limit_exceeded = kPagesPerHugePage,
                .hard_limit_exceeded = kPagesPerHugePage,
            }));
}

TEST_F(GetReleaseStatsTest,
       ReleaseSinglePageAfterBreakingHugepagesRequiresBreakingAgain) {
  SpanHandle page = New(Length(1));
  ASSERT_TRUE(page != nullptr);
  EXPECT_EQ(GetReleaseStats(), PageReleaseStats{});

  // We should have to break a hugepage apart to release the other pages.
  EXPECT_EQ(ReleaseAtLeastNPages(
                kMaxLength,
                /*reason=*/PageReleaseReason::kReleaseMemoryToSystem),
            Length(0));
  EXPECT_EQ(GetReleaseStats(), (PageReleaseStats{}));

  EXPECT_EQ(ReleaseAtLeastNPagesBreakingHugepages(
                kMaxLength,
                /*reason=*/PageReleaseReason::kSoftLimitExceeded),
            kPagesPerHugePage - Length(1));
  EXPECT_EQ(GetReleaseStats(),
            (PageReleaseStats{
                .total = kPagesPerHugePage - Length(1),
                .soft_limit_exceeded = kPagesPerHugePage - Length(1),
            }));

  page.reset();
  EXPECT_EQ(ReleaseAtLeastNPages(
                kMaxLength,
                /*reason=*/PageReleaseReason::kReleaseMemoryToSystem),
            Length(0));
  EXPECT_EQ(GetReleaseStats(),
            (PageReleaseStats{
                .total = kPagesPerHugePage - Length(1),
                .soft_limit_exceeded = kPagesPerHugePage - Length(1),
            }));

  EXPECT_EQ(ReleaseAtLeastNPagesBreakingHugepages(
                kMaxLength,
                /*reason=*/PageReleaseReason::kHardLimitExceeded),
            Length(1));
  EXPECT_EQ(GetReleaseStats(),
            (PageReleaseStats{
                .total = kPagesPerHugePage,
                .soft_limit_exceeded = kPagesPerHugePage - Length(1),
                .hard_limit_exceeded = Length(1),
            }));
}

TEST_F(GetReleaseStatsTest,
       ReleaseAfterNewDeleteSinglePageDoesNotRequireBreakingHugepages) {
  SpanHandle page = New(Length(1));
  ASSERT_TRUE(page != nullptr);
  page.reset();

  EXPECT_EQ(ReleaseAtLeastNPages(
                kMaxLength,
                /*reason=*/PageReleaseReason::kProcessBackgroundActions),
            kPagesPerHugePage);
  EXPECT_EQ(GetReleaseStats(),
            (PageReleaseStats{
                .total = kPagesPerHugePage,
                .process_background_actions = kPagesPerHugePage,
            }));
}

TEST_F(GetReleaseStatsTest, ReleaseAfterPartialReleaseContinuesTrackingStats) {
  SpanHandle two_hugepages = New(kPagesPerHugePage * 2);
  ASSERT_TRUE(two_hugepages != nullptr);
  two_hugepages.reset();

  EXPECT_EQ(ReleaseAtLeastNPages(
                kPagesPerHugePage,
                /*reason=*/PageReleaseReason::kReleaseMemoryToSystem),
            kPagesPerHugePage);
  EXPECT_EQ(GetReleaseStats(),
            (PageReleaseStats{
                .total = kPagesPerHugePage,
                .release_memory_to_system = kPagesPerHugePage,
            }));

  EXPECT_EQ(ReleaseAtLeastNPages(
                kMaxLength,
                /*reason=*/PageReleaseReason::kProcessBackgroundActions),
            kPagesPerHugePage);
  EXPECT_EQ(GetReleaseStats(),
            (PageReleaseStats{
                .total = kPagesPerHugePage * 2,
                .release_memory_to_system = kPagesPerHugePage,
                .process_background_actions = kPagesPerHugePage,
            }));
}

TEST_F(GetReleaseStatsTest, b339535705) {
  std::vector<SpanHandle> v;
  size_t system_bytes;
  do {
    // Allocate until we trigger the huge regions.
    v.push_back(New(kPagesPerHugePage * 2 + Length(1),
                    AccessDensityPrediction::kSparse));

    PageHeapSpinLockHolder l;
    system_bytes = allocator_->RegionsStats().system_bytes;
  } while (system_bytes < kHugePageSize);

  EXPECT_FALSE(v.empty());

  v.push_back(
      New(kPagesPerHugePage * 2 + Length(1), AccessDensityPrediction::kSparse));
  v.push_back(
      New(kPagesPerHugePage * 2 + Length(1), AccessDensityPrediction::kSparse));

  v.pop_back();
  v.pop_back();

  BackingStats stats;
  {
    PageHeapSpinLockHolder l;
    stats = allocator_->RegionsStats();
  }

  EXPECT_GE(stats.system_bytes, kHugePageSize);
  EXPECT_GE(stats.free_bytes, kHugePageSize);

  Length released = ReleaseAtLeastNPagesBreakingHugepages(
      kPagesPerHugePage, /*reason=*/PageReleaseReason::kSoftLimitExceeded);
  EXPECT_GE(released, kPagesPerHugePage);
  EXPECT_EQ(GetReleaseStats(), (PageReleaseStats{
                                   .total = released,
                                   .soft_limit_exceeded = released,
                                   .hard_limit_exceeded = Length(0),
                               }));
}

TEST(HugePageAwareAllocatorTest, ReleaseMaxColdPages) {
  constexpr SpanAllocInfo kAllocInfo = {
      .objects_per_span = 1,
      .density = AccessDensityPrediction::kSparse,
  };
  constexpr Length kAllocPages = kPagesPerHugePage / 2;

  for (MemoryTag tag : {MemoryTag::kSampledOrCold, MemoryTag::kNormal}) {
    FakeHugePageAwareAllocator allocator({.tag = tag});
    allocator.forwarder().filler_skip_subrelease_short_interval.set(
        absl::ZeroDuration());
    allocator.forwarder().filler_skip_subrelease_long_interval.set(
        absl::ZeroDuration());
    allocator.forwarder().filler_skip_subrelease_cold_short_interval.set(
        absl::ZeroDuration());
    allocator.forwarder().filler_skip_subrelease_cold_long_interval.set(
        absl::ZeroDuration());
    allocator.forwarder().release_max_filler_pages.set(false);

    AllocationState s1 = allocator.New(kAllocPages, kAllocInfo);
    AllocationState s2 = allocator.New(kAllocPages, kAllocInfo);
    AllocationState s3 = allocator.New(kAllocPages, kAllocInfo);
    AllocationState s4 = allocator.New(kAllocPages, kAllocInfo);

    SpanDeleter deleter(&allocator);
    deleter(s1);
    deleter(s3);

    Length released;
    {
      PageHeapSpinLockHolder l;
      released = allocator.ReleaseAtLeastNPages(
          kAllocPages, PageReleaseReason::kReleaseMemoryToSystem);
    }

    if (tag == MemoryTag::kSampledOrCold) {
      EXPECT_EQ(released, 2 * kAllocPages);
    } else {
      EXPECT_EQ(released, kAllocPages);
    }

    deleter(s2);
    deleter(s4);
  }
}

TEST(HugePageAwareAllocatorTest, ReleaseMaxSampledPages) {
  constexpr SpanAllocInfo kAllocInfo = {
      .objects_per_span = 1,
      .density = AccessDensityPrediction::kSparse,
  };
  constexpr Length kAllocPages = kPagesPerHugePage / 2;

  for (MemoryTag tag : {MemoryTag::kSampledOrCold, MemoryTag::kSampledOrColdP1,
                        MemoryTag::kNormal}) {
    // Under sanitizers the tag is narrower and kSampledOrColdP1 cannot be
    // encoded in an address.
    if (((static_cast<uintptr_t>(tag) << kTagShift) & kTagMask) >> kTagShift !=
        static_cast<uintptr_t>(tag)) {
      continue;
    }
    const bool is_sampled =
        tag == MemoryTag::kSampledOrCold || tag == MemoryTag::kSampledOrColdP1;
    // PageAllocator releases from the sampled heap last, so it is commonly
    // asked for zero pages.
    for (Length requested : {Length(0), kAllocPages}) {
      SCOPED_TRACE(absl::StrCat("tag=", static_cast<int>(tag),
                                " requested=", requested.raw_num()));
      FakeHugePageAwareAllocator allocator({.tag = tag});
      allocator.forwarder().filler_skip_subrelease_short_interval.set(
          absl::ZeroDuration());
      allocator.forwarder().filler_skip_subrelease_long_interval.set(
          absl::ZeroDuration());
      allocator.forwarder().filler_skip_subrelease_cold_short_interval.set(
          absl::ZeroDuration());
      allocator.forwarder().filler_skip_subrelease_cold_long_interval.set(
          absl::ZeroDuration());
      allocator.forwarder().release_max_filler_pages.set(false);

      AllocationState s1 = allocator.New(kAllocPages, kAllocInfo);
      AllocationState s2 = allocator.New(kAllocPages, kAllocInfo);
      AllocationState s3 = allocator.New(kAllocPages, kAllocInfo);
      AllocationState s4 = allocator.New(kAllocPages, kAllocInfo);

      SpanDeleter deleter(&allocator);
      deleter(s1);
      deleter(s3);

      Length released;
      {
        PageHeapSpinLockHolder l;
        released = allocator.ReleaseAtLeastNPages(
            requested, PageReleaseReason::kReleaseMemoryToSystem);
      }

      if (is_sampled) {
        EXPECT_EQ(released, 2 * kAllocPages);
      } else {
        EXPECT_EQ(released, requested);
      }

      deleter(s2);
      deleter(s4);
    }
  }
}

TEST(HugePageAwareAllocatorTest, ReleaseMaxFillerPages) {
  constexpr SpanAllocInfo kAllocInfo = {
      .objects_per_span = 1,
      .density = AccessDensityPrediction::kSparse,
  };
  constexpr Length kAllocPages = kPagesPerHugePage / 2;

  struct TestCase {
    bool release_max_filler_pages;
    bool enable_smoothing;
    MallocExtension::BytesPerSecond background_release_rate =
        MallocExtension::BytesPerSecond{5 * 1024 * 1024};
    Length expected_released;
  };

  const TestCase kTestCases[] = {
      // With demand smoothing and release_max_filler_pages = true, we release
      // all pages down to the demand smoothing bound (kAllocPages), stopping
      // before releasing all free pages (2 * kAllocPages).
      {.release_max_filler_pages = true,
       .enable_smoothing = true,
       .expected_released = kAllocPages},
      // With demand smoothing and release_max_filler_pages = false, calling
      // with Length(0) does not release any filler pages (0), confirming that
      // we would not have released down to the smoothing bound without
      // release_max_filler_pages.
      {.release_max_filler_pages = false,
       .enable_smoothing = true,
       .expected_released = Length(0)},
      // Without demand smoothing, release_max_filler_pages = true releases all
      // free pages (2 * kAllocPages), confirming that demand smoothing was what
      // bounded the release above.
      {.release_max_filler_pages = true,
       .enable_smoothing = false,
       .expected_released = 2 * kAllocPages},
      // Without demand smoothing and release_max_filler_pages = false, calling
      // with Length(0) does not release any filler pages (0).
      {.release_max_filler_pages = false,
       .enable_smoothing = false,
       .expected_released = Length(0)},
      // With release_max_filler_pages = true but background_release_rate = 0,
      // calling with Length(0) does not release any filler pages (0).
      {.release_max_filler_pages = true,
       .enable_smoothing = true,
       .background_release_rate = MallocExtension::BytesPerSecond{0},
       .expected_released = Length(0)},
      {.release_max_filler_pages = true,
       .enable_smoothing = false,
       .background_release_rate = MallocExtension::BytesPerSecond{0},
       .expected_released = Length(0)},
  };

  for (const auto& test_case : kTestCases) {
    FakeHugePageAwareAllocator allocator({.tag = MemoryTag::kNormal});
    allocator.forwarder().filler_skip_subrelease_short_interval.set(
        test_case.enable_smoothing ? absl::Minutes(1) : absl::ZeroDuration());
    allocator.forwarder().filler_skip_subrelease_long_interval.set(
        test_case.enable_smoothing ? absl::Minutes(5) : absl::ZeroDuration());
    allocator.forwarder().background_release_rate.set(
        test_case.background_release_rate);
    allocator.forwarder().release_max_filler_pages.set(
        test_case.release_max_filler_pages);

    AllocationState s1 = allocator.New(kAllocPages, kAllocInfo);
    AllocationState s2 = allocator.New(kAllocPages, kAllocInfo);
    AllocationState s3 = allocator.New(kAllocPages, kAllocInfo);

    SpanDeleter deleter(&allocator);
    deleter(s1);

    Length released;
    {
      PageHeapSpinLockHolder l;
      released = allocator.ReleaseAtLeastNPages(
          Length(0), PageReleaseReason::kReleaseMemoryToSystem);
    }

    EXPECT_EQ(released, test_case.expected_released);

    deleter(s2);
    deleter(s3);
  }
}

TEST(HugePageAwareAllocatorTest, ColdHeapSkipSubreleaseIntervals) {
  constexpr SpanAllocInfo kAllocInfo = {
      .objects_per_span = 1,
      .density = AccessDensityPrediction::kSparse,
  };
  constexpr Length kAllocPages = kPagesPerHugePage / 2;

  for (MemoryTag tag :
       {MemoryTag::kSampledOrCold, MemoryTag::kSampledOrColdP1}) {
    if (((static_cast<uintptr_t>(tag) << kTagShift) & kTagMask) >> kTagShift !=
        static_cast<uintptr_t>(tag)) {
      continue;
    }
    for (bool enable_cold_smoothing : {false, true}) {
      for (absl::Duration elapsed : {absl::ZeroDuration(), absl::Seconds(45)}) {
        SCOPED_TRACE(absl::StrCat(
            "tag=", static_cast<int>(tag), " enable_cold_smoothing=",
            enable_cold_smoothing, " elapsed=", absl::FormatDuration(elapsed)));
        FakeHugePageAwareAllocator allocator({.tag = tag});
        allocator.forwarder().ResetClock();
        allocator.forwarder().hpaa_subrelease.set(true);
        // Set hot intervals to (60s, 180s) so that both elapsed=0s and
        // elapsed=45s fall inside the hot window, whereas cold smoothing uses
        // (10s, 30s) when enabled (so elapsed=0s is inside and elapsed=45s is
        // past the cold window).
        allocator.forwarder().filler_skip_subrelease_short_interval.set(
            absl::Seconds(60));
        allocator.forwarder().filler_skip_subrelease_long_interval.set(
            absl::Seconds(180));
        allocator.forwarder().filler_skip_subrelease_cold_short_interval.set(
            enable_cold_smoothing ? absl::Seconds(10) : absl::ZeroDuration());
        allocator.forwarder().filler_skip_subrelease_cold_long_interval.set(
            enable_cold_smoothing ? absl::Seconds(30) : absl::ZeroDuration());

        AllocationState s1 = allocator.New(kAllocPages, kAllocInfo);
        AllocationState s2 = allocator.New(kAllocPages, kAllocInfo);
        AllocationState s3 = allocator.New(kAllocPages, kAllocInfo);

        SpanDeleter deleter(&allocator);
        deleter(s1);

        allocator.forwarder().AdvanceClock(elapsed);

        Length released;
        {
          PageHeapSpinLockHolder l;
          released = allocator.ReleaseAtLeastNPages(
              Length(0), PageReleaseReason::kReleaseMemoryToSystem);
        }

        const bool expect_skipped =
            enable_cold_smoothing && elapsed == absl::ZeroDuration();
        EXPECT_EQ(released, expect_skipped ? kAllocPages : 2 * kAllocPages);

        const std::string stats = PrintToString(1 << 20, [&](Printer& p) {
          PageFlags pageflags;
          allocator.Print(p, pageflags);
        });
        EXPECT_THAT(
            stats,
            HasSubstr(enable_cold_smoothing
                          ? "short-term (10s) fluctuations and long-term (30s) "
                            "trends"
                          : "short-term (0s) fluctuations and long-term (0s) "
                            "trends"));

        deleter(s2);
        deleter(s3);
      }
    }
  }
}

TEST_P(HugePageAwareAllocatorTest, GetPageAllocationStatus) {
  const SpanAllocInfo kSpanInfo = {1, AccessDensityPrediction::kSparse};
  const SpanAllocInfo kDenseInfo = {64, AccessDensityPrediction::kDense};
  auto get_status = [&](HugePage hp) {
    PageHeapSpinLockHolder l;
    return allocator_->GetPageAllocationStatus(hp);
  };

  // 1. Small sparse allocation in PageTracker (filler).
  AllocationState small1 = New(Length(1), kSpanInfo);
  ASSERT_TRUE(small1);
  HugePage small_hp = HugePageContaining(small1.r.p);
  const size_t page_idx1 = (small1.r.p - small_hp.first_page()).raw_num();

  HugePageAllocationStatus status = get_status(small_hp);
  EXPECT_EQ(status.suballocator, PageSuballocator::kFillerSparse);
  EXPECT_EQ(status.allocated.CountBits(0, kPagesPerHugePage.raw_num()), 1);
  EXPECT_TRUE(status.allocated.GetBit(page_idx1));

  // Allocate another small span and verify combined exact bitmask.
  AllocationState small2 = New(Length(2), kSpanInfo);
  ASSERT_TRUE(small2);
  ASSERT_EQ(HugePageContaining(small2.r.p), small_hp);
  const size_t page_idx2 = (small2.r.p - small_hp.first_page()).raw_num();

  status = get_status(small_hp);
  EXPECT_EQ(status.suballocator, PageSuballocator::kFillerSparse);
  EXPECT_EQ(status.allocated.CountBits(0, kPagesPerHugePage.raw_num()), 3);
  EXPECT_TRUE(status.allocated.GetBit(page_idx1));
  EXPECT_TRUE(status.allocated.GetBit(page_idx2));
  EXPECT_TRUE(status.allocated.GetBit(page_idx2 + 1));

  Delete(small1, 1);
  status = get_status(small_hp);
  EXPECT_EQ(status.suballocator, PageSuballocator::kFillerSparse);
  EXPECT_EQ(status.allocated.CountBits(0, kPagesPerHugePage.raw_num()), 2);
  EXPECT_TRUE(status.allocated.GetBit(page_idx2));
  EXPECT_TRUE(status.allocated.GetBit(page_idx2 + 1));

  Delete(small2, 1);
  // After deleting all small spans, the huge page returns to HugeCache.
  status = get_status(small_hp);
  EXPECT_EQ(status.suballocator, PageSuballocator::kHugeCacheOrAlloc);
  EXPECT_EQ(status.allocated.CountBits(0, kPagesPerHugePage.raw_num()), 0);

  // 2. Small dense allocation in PageTracker (filler).
  AllocationState dense = New(Length(1), kDenseInfo);
  ASSERT_TRUE(dense);
  HugePage dense_hp = HugePageContaining(dense.r.p);
  status = get_status(dense_hp);
  EXPECT_EQ(status.suballocator, PageSuballocator::kFillerDense);
  EXPECT_EQ(status.allocated.CountBits(0, kPagesPerHugePage.raw_num()), 1);
  Delete(dense, kDenseInfo.objects_per_span);

  // 3. Raw huge page allocation straight from HugeCache.
  AllocationState large = New(kPagesPerHugePage * 2, kSpanInfo);
  ASSERT_TRUE(large);
  HugePage hp0 = HugePageContaining(large.r.p);
  HugePage hp1 = hp0 + NHugePages(1);

  status = get_status(hp0);
  EXPECT_EQ(status.suballocator, PageSuballocator::kRawHugepages);
  EXPECT_EQ(status.allocated.CountBits(0, kPagesPerHugePage.raw_num()),
            kPagesPerHugePage.raw_num());

  status = get_status(hp1);
  EXPECT_EQ(status.suballocator, PageSuballocator::kRawHugepages);
  EXPECT_EQ(status.allocated.CountBits(0, kPagesPerHugePage.raw_num()),
            kPagesPerHugePage.raw_num());

  Delete(large, 1);
  status = get_status(hp0);
  EXPECT_EQ(status.suballocator, PageSuballocator::kHugeCacheOrAlloc);
  EXPECT_EQ(status.allocated.CountBits(0, kPagesPerHugePage.raw_num()), 0);

  status = get_status(hp1);
  EXPECT_EQ(status.suballocator, PageSuballocator::kHugeCacheOrAlloc);
  EXPECT_EQ(status.allocated.CountBits(0, kPagesPerHugePage.raw_num()), 0);

  // 4. Donated tail hugepage and HugeRegion allocation once slack >= 64 MiB.
  std::vector<AllocationState> donated_spans;
  const Length kSloppyLen = kPagesPerHugePage + Length(1);
  AllocationState first_donated = New(kSloppyLen, kSpanInfo);
  ASSERT_TRUE(first_donated);
  ASSERT_TRUE(first_donated.donated);
  donated_spans.push_back(first_donated);

  HugePage donated_head = HugePageContaining(first_donated.r.p);
  HugePage donated_tail = donated_head + NHugePages(1);
  status = get_status(donated_head);
  EXPECT_EQ(status.suballocator, PageSuballocator::kRawHugepages);
  EXPECT_EQ(status.allocated.CountBits(0, kPagesPerHugePage.raw_num()),
            kPagesPerHugePage.raw_num());

  status = get_status(donated_tail);
  EXPECT_EQ(status.suballocator, PageSuballocator::kFillerDonated);
  EXPECT_EQ(status.allocated.CountBits(0, kPagesPerHugePage.raw_num()), 1);

  while (true) {
    Length slack;
    {
      PageHeapSpinLockHolder l;
      slack = allocator_->info().slack();
    }
    if (slack >= HLFromBytes(64 * 1024 * 1024).in_pages()) {
      break;
    }
    donated_spans.push_back(New(kSloppyLen, kSpanInfo));
  }

  AllocationState region_alloc = New(kSloppyLen, kSpanInfo);
  ASSERT_TRUE(region_alloc);
  ASSERT_FALSE(region_alloc.donated);
  HugePage region_hp0 = HugePageContaining(region_alloc.r.p);
  HugePage region_hp1 = region_hp0 + NHugePages(1);
  {
    PageHeapSpinLockHolder l;
    EXPECT_EQ(allocator_->region().ActiveRegions(), 1);
  }
  status = get_status(region_hp0);
  EXPECT_EQ(status.suballocator, PageSuballocator::kHugeRegion);
  EXPECT_EQ(status.allocated.CountBits(0, kPagesPerHugePage.raw_num()),
            kPagesPerHugePage.raw_num());

  status = get_status(region_hp1);
  EXPECT_EQ(status.suballocator, PageSuballocator::kHugeRegion);
  EXPECT_EQ(status.allocated.CountBits(0, kPagesPerHugePage.raw_num()), 1);

  Delete(region_alloc, 1);
  for (const AllocationState& s : donated_spans) {
    Delete(s, 1);
  }
}

TEST_P(HugePageAwareAllocatorTest, BrokenHugepageStatePersistsAcrossReuse) {
  allocator_->forwarder().hpaa_subrelease.set(true);
  allocator_->forwarder().release_partial_alloc_pages.set(
      ReleasePartialAllocPages::kEnabled);
  allocator_->forwarder().filler_skip_subrelease_short_interval.set(
      absl::ZeroDuration());
  allocator_->forwarder().filler_skip_subrelease_long_interval.set(
      absl::ZeroDuration());
  allocator_->forwarder().min_free_pages_to_break_dense_hugepage.set(Length(1));
  allocator_->forwarder().min_free_pages_to_break_sparse_hugepage.set(
      Length(1));

  const SpanAllocInfo kSpanInfo = {1, AccessDensityPrediction::kSparse};
  std::vector<AllocationState> keep_alive;

  HugeLength base_reused = NHugePages(0);
  for (const TrackBrokenHugepages track_broken_hugepages :
       {TrackBrokenHugepages::kDisabled, TrackBrokenHugepages::kEnabled}) {
    allocator_->forwarder().track_broken_hugepages.set(track_broken_hugepages);

    // 1. Subrelease free pages on `hp`, refill it so `released_pages() == 0`
    //    while `!pt->unbroken()`, and drain it into `HugeCache`.
    AllocationState a0 = New(Length(1), kSpanInfo);
    ASSERT_TRUE(a0);
    const HugePage hp = HugePageContaining(a0.r.p);
    ReleasePages(kPagesPerHugePage - Length(1),
                 PageReleaseReason::kProcessBackgroundActions);
    HugepageEntryState state = GetHugepageState(hp);
    ASSERT_NE(state.tracker, nullptr);
    EXPECT_FALSE(state.unbroken);
    EXPECT_EQ(state.released_pages, kPagesPerHugePage - Length(1));
    ExpectReusedBrokenHugePages(base_reused);

    AllocationState fill_rest = New(kPagesPerHugePage - Length(1), kSpanInfo);
    ASSERT_TRUE(fill_rest);
    ASSERT_EQ(HugePageContaining(fill_rest.r.p), hp);
    state = GetHugepageState(hp);
    ASSERT_NE(state.tracker, nullptr);
    EXPECT_FALSE(state.unbroken);
    EXPECT_EQ(state.released_pages, Length(0));
    ExpectReusedBrokenHugePages(base_reused);

    // Draining both spans returns `hp` to `HugeCache`; PageMap preserves the
    // low bit, and reuse increments `ReusedBrokenHugePages()` unconditionally
    // while restoring `!pt->unbroken()` iff `track_broken_hugepages` is
    // enabled.
    Delete(a0, 1);
    Delete(fill_rest, 1);
    state = GetHugepageState(hp);
    EXPECT_EQ(state.tracker, nullptr);
    EXPECT_EQ(state.bits, 1u);
    ExpectReusedBrokenHugePages(base_reused);

    // Reusing `hp` from `HugeCache` for a raw hugepage allocation (both exact
    // hugepage multiples and large allocations with tail slack donated to the
    // filler) must preserve the broken state across `AllocRawHugepages`.
    AllocationState raw_exact = New(kPagesPerHugePage, kSpanInfo);
    ASSERT_TRUE(raw_exact);
    ASSERT_EQ(HugePageContaining(raw_exact.r.p), hp);
    state = GetHugepageState(hp);
    EXPECT_EQ(state.tracker, nullptr);
    EXPECT_EQ(state.bits, 1u);
    ExpectReusedBrokenHugePages(base_reused);
    Delete(raw_exact, 1);
    state = GetHugepageState(hp);
    EXPECT_EQ(state.tracker, nullptr);
    EXPECT_EQ(state.bits, 1u);
    ExpectReusedBrokenHugePages(base_reused);

    AllocationState raw_with_slack =
        New(kPagesPerHugePage - Length(1), kSpanInfo);
    ASSERT_TRUE(raw_with_slack);
    ASSERT_EQ(HugePageContaining(raw_with_slack.r.p), hp);
    state = GetHugepageState(hp);
    ASSERT_NE(state.tracker, nullptr);
    EXPECT_EQ(state.unbroken,
              track_broken_hugepages == TrackBrokenHugepages::kDisabled);
    ExpectReusedBrokenHugePages(base_reused + NHugePages(1));
    ReleasePages(Length(1), PageReleaseReason::kProcessBackgroundActions);
    AllocationState fill_slack = New(Length(1), kSpanInfo);
    ASSERT_TRUE(fill_slack);
    ASSERT_EQ(HugePageContaining(fill_slack.r.p), hp);
    Delete(fill_slack, 1);
    Delete(raw_with_slack, 1);
    state = GetHugepageState(hp);
    EXPECT_EQ(state.tracker, nullptr);
    EXPECT_EQ(state.bits, 1u);
    ExpectReusedBrokenHugePages(base_reused);

    AllocationState reused_from_cache = New(Length(1), kSpanInfo);
    ASSERT_TRUE(reused_from_cache);
    ASSERT_EQ(HugePageContaining(reused_from_cache.r.p), hp);
    state = GetHugepageState(hp);
    ASSERT_NE(state.tracker, nullptr);
    EXPECT_EQ(state.unbroken,
              track_broken_hugepages == TrackBrokenHugepages::kDisabled);
    ExpectReusedBrokenHugePages(base_reused + NHugePages(1));

    // 2. Subreleasing and freeing all allocations (`HandleFullyFreedTracker`)
    //    returns `hp` to `HugeAllocator` unbacked; reusing `hp` increments
    //    `ReusedBrokenHugePages()` unconditionally and restores
    //    `!pt->unbroken()` iff `track_broken_hugepages` is enabled.
    ReleasePages(kPagesPerHugePage - Length(1),
                 PageReleaseReason::kProcessBackgroundActions);
    state = GetHugepageState(hp);
    ASSERT_NE(state.tracker, nullptr);
    EXPECT_FALSE(state.unbroken);
    EXPECT_EQ(state.released_pages, kPagesPerHugePage - Length(1));
    Delete(reused_from_cache, 1);
    ExpectReusedBrokenHugePages(base_reused);
    AllocationState reused_from_allocator = New(Length(1), kSpanInfo);
    ASSERT_TRUE(reused_from_allocator);
    ASSERT_EQ(HugePageContaining(reused_from_allocator.r.p), hp);
    state = GetHugepageState(hp);
    ASSERT_NE(state.tracker, nullptr);
    EXPECT_EQ(state.unbroken,
              track_broken_hugepages == TrackBrokenHugepages::kDisabled);
    ExpectReusedBrokenHugePages(base_reused + NHugePages(1));

    // 3. Flip `track_broken_hugepages` at runtime while `hp` is broken and
    //    verify the next reuse of `hp` reflects the flipped state.
    ReleasePages(kPagesPerHugePage - Length(1),
                 PageReleaseReason::kProcessBackgroundActions);
    state = GetHugepageState(hp);
    ASSERT_NE(state.tracker, nullptr);
    EXPECT_FALSE(state.unbroken);
    EXPECT_EQ(state.released_pages, kPagesPerHugePage - Length(1));
    Delete(reused_from_allocator, 1);
    state = GetHugepageState(hp);
    EXPECT_EQ(state.tracker, nullptr);
    EXPECT_EQ(state.bits, 1u);
    ExpectReusedBrokenHugePages(base_reused);

    const TrackBrokenHugepages flipped =
        track_broken_hugepages == TrackBrokenHugepages::kDisabled
            ? TrackBrokenHugepages::kEnabled
            : TrackBrokenHugepages::kDisabled;
    allocator_->forwarder().track_broken_hugepages.set(flipped);

    AllocationState reused_after_flip = New(Length(1), kSpanInfo);
    ASSERT_TRUE(reused_after_flip);
    ASSERT_EQ(HugePageContaining(reused_after_flip.r.p), hp);
    state = GetHugepageState(hp);
    ASSERT_NE(state.tracker, nullptr);
    EXPECT_EQ(state.unbroken, flipped == TrackBrokenHugepages::kDisabled);
    ExpectReusedBrokenHugePages(base_reused + NHugePages(1));

    keep_alive.push_back(reused_after_flip);
    keep_alive.push_back(New(kPagesPerHugePage - Length(1), kSpanInfo));
    base_reused += NHugePages(1);
  }

  for (AllocationState& s : keep_alive) {
    Delete(s, 1);
  }
  ExpectReusedBrokenHugePages(NHugePages(0));
}

class StubPageFlags final : public PageFlagsBase {
 public:
  std::optional<PageStats> Get(const void* addr, size_t size) override {
    return PageStats{};
  }
  PageFlagsBitmaps GetSinglePageBitmaps(const void* addr) override {
    return {.status = absl::StatusCode::kOk};
  }
  std::optional<bool> IsHugepageBacked(const void* addr) override {
    return false;
  }
};

class StubResidency final : public NoopResidency {
 public:
  SinglePageBitmaps GetUnbackedAndSwappedBitmaps(const void* addr) override {
    return {unbacked_, {}, absl::StatusCode::kOk};
  }
  Bitmap<kMaxResidencyBits> unbacked_;
};

TEST_P(HugePageAwareAllocatorTest, PreserveDonatedOnCollapse) {
  if (allocator_->forwarder().subrelease_unbacked_hugepages() ==
      SubreleaseUnbackedMode::kDisabled) {
    GTEST_SKIP() << "Requires subrelease_unbacked_hugepages enabled";
  }

  const SpanAllocInfo kSpanInfo = {1, AccessDensityPrediction::kSparse};
  StubPageFlags pageflags;
  NoopResidency residency;
  allocator_->forwarder().hpaa_subrelease.set(true);
  allocator_->forwarder().release_partial_alloc_pages.set(
      ReleasePartialAllocPages::kEnabled);
  allocator_->forwarder().filler_skip_subrelease_short_interval.set(
      absl::ZeroDuration());
  allocator_->forwarder().filler_skip_subrelease_long_interval.set(
      absl::ZeroDuration());
  allocator_->forwarder().track_broken_hugepages.set(
      TrackBrokenHugepages::kEnabled);
  allocator_->forwarder().set_collapse_succeeds(true);

  for (const PreserveDonatedOnCollapse preserve_donated :
       {PreserveDonatedOnCollapse::kDisabled,
        PreserveDonatedOnCollapse::kEnabled,
        PreserveDonatedOnCollapse::kDisabled}) {
    allocator_->forwarder().preserve_donated_on_collapse.set(preserve_donated);
    allocator_->forwarder().AdvanceClock(absl::Minutes(10));

    // Allocate a 2-hugepage span with 10 pages of slack on its tail hugepage
    // `hp`, break `hp` via subrelease, and drain both hugepages back to
    // `HugeAllocator` so `hp` retains `bits == 1` in `PageMap`.
    AllocationState initial =
        New(2 * kPagesPerHugePage - Length(10), kSpanInfo);
    ASSERT_TRUE(initial);
    ASSERT_TRUE(initial.donated);
    const HugePage hp = HugePageContaining(initial.r.p) + NHugePages(1);
    AllocationState tail = New(Length(10), kSpanInfo);
    ASSERT_TRUE(tail);
    ASSERT_EQ(HugePageContaining(tail.r.p), hp);
    Delete(initial, 1);
    allocator_->forwarder().AdvanceClock(absl::Minutes(10));
    ReleasePages(2 * kPagesPerHugePage,
                 PageReleaseReason::kProcessBackgroundActions);
    HugepageEntryState state = GetHugepageState(hp);
    ASSERT_NE(state.tracker, nullptr);
    EXPECT_FALSE(state.unbroken);
    Delete(tail, 1);
    state = GetHugepageState(hp);
    EXPECT_EQ(state.tracker, nullptr);
    EXPECT_EQ(state.bits, 1u);

    // Reuse the 2-hugepage range: `AllocAndContribute` on the donated tail
    // hugepage `hp` restores `!pt->unbroken()` on `donated_alloc_`.
    AllocationState donated =
        New(2 * kPagesPerHugePage - Length(10), kSpanInfo);
    ASSERT_TRUE(donated);
    ASSERT_TRUE(donated.donated);
    ASSERT_EQ(HugePageContaining(donated.r.p) + NHugePages(1), hp);
    state = GetHugepageState(hp);
    ASSERT_NE(state.tracker, nullptr);
    EXPECT_FALSE(state.unbroken);
    EXPECT_TRUE(state.donated);

    // Userspace collapse transitions `hp` to `unbroken()` and preserves it on
    // `donated_alloc_` iff `preserve_donated_on_collapse` is enabled.
    allocator_->TreatHugepageTrackers(EnableCollapse::kEnabled, &pageflags,
                                      &residency);
    state = GetHugepageState(hp);
    ASSERT_NE(state.tracker, nullptr);
    EXPECT_TRUE(state.unbroken);
    EXPECT_EQ(state.donated,
              preserve_donated == PreserveDonatedOnCollapse::kEnabled);

    Delete(donated, 1);
  }
}

// When treatment observes a hugepage that is no longer hugepage-backed, but
// whose pages are still backed:
// 1. We touch/allocate a piece of memory and get a hugepage, so everything is
//    backed.
// 2. We treat the tracker and observe that it is no longer a hugepage (e.g.,
//    the kernel swapped/unswapped or split it) and collapse fails. Because it
//    is no longer a hugepage, MarkSubreleased puts the broken tracker on the
//    released list (regular_alloc_partial_released_).
// 3. Because the free pages are still backed (empty unbacked bitmap),
//    allocating from that tracker on the released list does not call Back()
//    and must not mark the tracker as was_released.
TEST_P(HugePageAwareAllocatorTest,
       TreatBrokenBackedHugepageDoesNotBackOrMarkPreviouslyReleased) {
  if (allocator_->forwarder().subrelease_unbacked_hugepages() ==
      SubreleaseUnbackedMode::kDisabled) {
    GTEST_SKIP() << "Requires subrelease_unbacked_hugepages enabled";
  }

  const SpanAllocInfo kSpanInfo = {1, AccessDensityPrediction::kSparse};
  StubPageFlags pageflags;
  NoopResidency residency;
  allocator_->forwarder().back_size_threshold_bytes.set(kHugePageSize);
  allocator_->forwarder().set_collapse_succeeds(false);
  allocator_->forwarder().set_error_number(EINVAL);

  AllocationState a1 = New(kPagesPerHugePage - Length(1), kSpanInfo);
  ASSERT_TRUE(a1);
  const HugePage hp = HugePageContaining(a1.r.p);

  allocator_->TreatHugepageTrackers(EnableCollapse::kEnabled, &pageflags,
                                    &residency);
  HugepageEntryState state = GetHugepageState(hp);
  ASSERT_NE(state.tracker, nullptr);
  EXPECT_FALSE(state.unbroken);
  EXPECT_FALSE(state.released);
  EXPECT_EQ(state.released_pages, Length(0));

  allocator_->forwarder().clear_back_calls();
  AllocationState a2 = New(Length(1), kSpanInfo);
  ASSERT_TRUE(a2);
  ASSERT_EQ(HugePageContaining(a2.r.p), hp);
  EXPECT_EQ(allocator_->forwarder().back_calls(), 0);
  state = GetHugepageState(hp);
  EXPECT_FALSE(state.released);
  EXPECT_FALSE(state.was_released);
  EXPECT_THAT(PrintInPbtxt(),
              HasSubstr("filler_previously_released_huge_pages: 0"));

  Delete(a2, 1);
  Delete(a1, 1);
}

// When treatment observes a hugepage that is no longer hugepage-backed and has
// unbacked free pages:
// 1. We touch/allocate a piece of memory and get a hugepage.
// 2. We treat the tracker and observe that it is no longer a hugepage, its
//    free page is unbacked, and collapse fails. MarkSubreleased records the
//    released page and puts the broken tracker on the released list
//    (regular_alloc_released_).
// 3. Because the free page is unbacked, allocating from that tracker fires
//    Back() (when back_small_allocations is enabled) and marks the tracker as
//    was_released.
TEST_P(HugePageAwareAllocatorTest,
       TreatBrokenUnbackedHugepageBacksAndMarksPreviouslyReleased) {
  if (allocator_->forwarder().subrelease_unbacked_hugepages() ==
      SubreleaseUnbackedMode::kDisabled) {
    GTEST_SKIP() << "Requires subrelease_unbacked_hugepages enabled";
  }

  const SpanAllocInfo kSpanInfo = {1, AccessDensityPrediction::kSparse};
  StubPageFlags pageflags;
  StubResidency residency;
  residency.unbacked_.SetRange(0, kMaxResidencyBits);
  allocator_->forwarder().back_size_threshold_bytes.set(kHugePageSize);
  allocator_->forwarder().set_collapse_succeeds(false);
  allocator_->forwarder().set_error_number(EINVAL);

  AllocationState a1 = New(kPagesPerHugePage - Length(1), kSpanInfo);
  ASSERT_TRUE(a1);
  const HugePage hp = HugePageContaining(a1.r.p);

  allocator_->TreatHugepageTrackers(EnableCollapse::kEnabled, &pageflags,
                                    &residency);
  HugepageEntryState state = GetHugepageState(hp);
  ASSERT_NE(state.tracker, nullptr);
  EXPECT_FALSE(state.unbroken);
  EXPECT_TRUE(state.released);
  EXPECT_EQ(state.released_pages, Length(1));

  allocator_->forwarder().clear_back_calls();
  AllocationState a2 = New(Length(1), kSpanInfo);
  ASSERT_TRUE(a2);
  ASSERT_EQ(HugePageContaining(a2.r.p), hp);
  EXPECT_EQ(allocator_->forwarder().back_calls(),
            allocator_->forwarder().back_small_allocations() ? 1 : 0);
  state = GetHugepageState(hp);
  EXPECT_FALSE(state.released);
  EXPECT_TRUE(state.was_released);
  EXPECT_THAT(PrintInPbtxt(),
              HasSubstr("filler_previously_released_huge_pages: 1"));

  Delete(a2, 1);
  Delete(a1, 1);
}

TEST_P(HugePageAwareAllocatorTest, PreferBackedFillerPages) {
  allocator_->forwarder().hpaa_subrelease.set(true);
  allocator_->forwarder().release_partial_alloc_pages.set(
      ReleasePartialAllocPages::kEnabled);
  allocator_->forwarder().filler_skip_subrelease_short_interval.set(
      absl::ZeroDuration());
  allocator_->forwarder().filler_skip_subrelease_long_interval.set(
      absl::ZeroDuration());
  allocator_->forwarder().min_free_pages_to_break_dense_hugepage.set(Length(1));
  allocator_->forwarder().min_free_pages_to_break_sparse_hugepage.set(
      Length(1));

  const SpanAllocInfo kSpanInfo = {1, AccessDensityPrediction::kSparse};

  // 1. Small allocations (`AllocSmall`): partition `hp` into a tighter
  //    unbacked hole of length `kTightHole` and a wider backed hole of length
  //    `kWiderBackedHole`, then flip `prefer_backed_filler_pages` between
  //    `kDisabled`, `kEnabled`, and `kDisabled` on the live tracker.
  {
    constexpr Length kTightHole = Length(2);
    constexpr Length kWiderBackedHole = Length(3);
    AllocationState pin0 = New(Length(1), kSpanInfo);
    AllocationState unbacked_hole = New(kTightHole, kSpanInfo);
    AllocationState pin1 = New(Length(1), kSpanInfo);
    AllocationState backed_hole = New(kWiderBackedHole, kSpanInfo);
    AllocationState pin2 =
        New(kPagesPerHugePage - Length(2) - kTightHole - kWiderBackedHole,
            kSpanInfo);
    const HugePage hp = HugePageContaining(pin0.r.p);
    ASSERT_EQ(HugePageContaining(unbacked_hole.r.p), hp);
    ASSERT_EQ(HugePageContaining(pin1.r.p), hp);
    ASSERT_EQ(HugePageContaining(backed_hole.r.p), hp);
    ASSERT_EQ(HugePageContaining(pin2.r.p), hp);

    const PageId unbacked_start = unbacked_hole.r.p;
    const PageId backed_start = backed_hole.r.p;

    Delete(unbacked_hole, 1);
    ReleasePages(kTightHole, PageReleaseReason::kProcessBackgroundActions);
    ASSERT_EQ(GetHugepageState(hp).released_pages, kTightHole);
    Delete(backed_hole, 1);

    // Initially disabled: standard best-fit chooses the tighter unbacked hole.
    allocator_->forwarder().prefer_backed_filler_pages.set(
        PreferBackedPages::kDisabled);
    AllocationState s_disabled = New(kTightHole, kSpanInfo);
    EXPECT_EQ(s_disabled.r.p, unbacked_start);
    EXPECT_EQ(GetHugepageState(hp).released_pages, Length(0));

    // Re-subrelease `unbacked_hole` while holding `backed_hole` allocated.
    AllocationState hold_backed = New(kWiderBackedHole, kSpanInfo);
    ASSERT_EQ(hold_backed.r.p, backed_start);
    Delete(s_disabled, 1);
    ReleasePages(kTightHole, PageReleaseReason::kProcessBackgroundActions);
    ASSERT_EQ(GetHugepageState(hp).released_pages, kTightHole);
    Delete(hold_backed, 1);

    // Flip to enabled at runtime: chooses the backed hole and preserves the
    // unbacked hole until no backed hole is large enough.
    allocator_->forwarder().prefer_backed_filler_pages.set(
        PreferBackedPages::kEnabled);
    AllocationState s_enabled = New(kTightHole, kSpanInfo);
    EXPECT_EQ(s_enabled.r.p, backed_start);
    EXPECT_EQ(GetHugepageState(hp).released_pages, kTightHole);

    AllocationState s_fallback = New(kTightHole, kSpanInfo);
    EXPECT_EQ(s_fallback.r.p, unbacked_start);
    EXPECT_EQ(GetHugepageState(hp).released_pages, Length(0));

    AllocationState hold_rem = New(kWiderBackedHole - kTightHole, kSpanInfo);
    Delete(s_fallback, 1);
    ReleasePages(kTightHole, PageReleaseReason::kProcessBackgroundActions);
    ASSERT_EQ(GetHugepageState(hp).released_pages, kTightHole);
    Delete(s_enabled, 1);
    Delete(hold_rem, 1);

    // Flip back to disabled at runtime: reverts to choosing the tighter
    // unbacked hole.
    allocator_->forwarder().prefer_backed_filler_pages.set(
        PreferBackedPages::kDisabled);
    AllocationState s_reverted = New(kTightHole, kSpanInfo);
    EXPECT_EQ(s_reverted.r.p, unbacked_start);
    EXPECT_EQ(GetHugepageState(hp).released_pages, Length(0));

    Delete(s_reverted, 1);
    Delete(pin0, 1);
    Delete(pin1, 1);
    Delete(pin2, 1);
  }

  // 2. Large sub-hugepage allocations (`AllocLarge`, `n > kPagesPerHugePage /
  // 2`):
  //    create a free range of length `n + 1` whose first page is unbacked and
  //    trailing `n` pages are backed, and flip `prefer_backed_filler_pages`.
  {
    constexpr Length kLargeAlloc = kPagesPerHugePage / 2 + Length(1);
    AllocationState unbacked_prefix = New(Length(1), kSpanInfo);
    AllocationState backed_suffix = New(kLargeAlloc, kSpanInfo);
    AllocationState pin =
        New(kPagesPerHugePage - Length(1) - kLargeAlloc, kSpanInfo);
    const HugePage hp = HugePageContaining(unbacked_prefix.r.p);
    ASSERT_EQ(HugePageContaining(backed_suffix.r.p), hp);
    ASSERT_EQ(HugePageContaining(pin.r.p), hp);

    const PageId prefix_start = unbacked_prefix.r.p;
    const PageId suffix_start = backed_suffix.r.p;

    Delete(unbacked_prefix, 1);
    ReleasePages(Length(1), PageReleaseReason::kProcessBackgroundActions);
    ASSERT_EQ(GetHugepageState(hp).released_pages, Length(1));
    Delete(backed_suffix, 1);

    allocator_->forwarder().prefer_backed_filler_pages.set(
        PreferBackedPages::kEnabled);
    AllocationState s_enabled = New(kLargeAlloc, kSpanInfo);
    EXPECT_EQ(s_enabled.r.p, suffix_start);
    EXPECT_EQ(GetHugepageState(hp).released_pages, Length(1));
    Delete(s_enabled, 1);
    ASSERT_EQ(GetHugepageState(hp).released_pages, Length(1));

    allocator_->forwarder().prefer_backed_filler_pages.set(
        PreferBackedPages::kDisabled);
    AllocationState s_disabled = New(kLargeAlloc, kSpanInfo);
    EXPECT_EQ(s_disabled.r.p, prefix_start);
    EXPECT_EQ(GetHugepageState(hp).released_pages, Length(0));

    Delete(s_disabled, 1);
    Delete(pin, 1);
  }
}

TEST_P(HugePageAwareAllocatorTest, MinFreePagesToBreakHugepage) {
  if (kPagesPerHugePage < Length(32)) {
    GTEST_SKIP() << "Requires at least 32 pages per hugepage.";
  }

  constexpr SpanAllocInfo kDenseInfo = {
      .objects_per_span = 1,
      .density = AccessDensityPrediction::kDense,
  };
  constexpr SpanAllocInfo kSparseInfo = {
      .objects_per_span = 1,
      .density = AccessDensityPrediction::kSparse,
  };

  allocator_->forwarder().hpaa_subrelease.set(true);
  allocator_->forwarder().filler_skip_subrelease_short_interval.set(
      absl::ZeroDuration());
  allocator_->forwarder().filler_skip_subrelease_long_interval.set(
      absl::ZeroDuration());
  allocator_->forwarder().release_max_filler_pages.set(false);

  // Fill one dense hugepage (kPagesPerHugePage 1-page spans) and one sparse
  // hugepage (all spans <= kPagesPerHugePage / 2 so they stay in the filler
  // regardless of HugeRegionUsageOption).
  std::vector<AllocationState> dense_spans;
  dense_spans.reserve(kPagesPerHugePage.raw_num());
  for (size_t i = 0; i < kPagesPerHugePage.raw_num(); ++i) {
    dense_spans.push_back(New(Length(1), kDenseInfo));
  }
  const HugePage hp_dense = HugePageContaining(dense_spans.front().r.p);
  for (const AllocationState& span : dense_spans) {
    ASSERT_EQ(HugePageContaining(span.r.p), hp_dense);
  }

  AllocationState sparse_keep1 = New(kPagesPerHugePage / 2, kSparseInfo);
  AllocationState sparse_keep2 =
      New(kPagesPerHugePage / 2 - Length(10), kSparseInfo);
  AllocationState sparse_free = New(Length(10), kSparseInfo);
  const HugePage hp_sparse = HugePageContaining(sparse_keep1.r.p);
  ASSERT_EQ(HugePageContaining(sparse_keep2.r.p), hp_sparse);
  ASSERT_EQ(HugePageContaining(sparse_free.r.p), hp_sparse);

  // Free 12 pages on hp_dense and 10 pages on hp_sparse.
  for (size_t i = 0; i < 12; ++i) {
    DeleteWithInfo(dense_spans.back(), kDenseInfo);
    dense_spans.pop_back();
  }
  DeleteWithInfo(sparse_free, kSparseInfo);

  // Set asymmetric page floors (16 dense pages and 8 sparse pages): hp_sparse
  // (10 >= 8) breaks while hp_dense (12 < 16) stays unbroken.
  allocator_->forwarder().min_free_pages_to_break_dense_hugepage.set(
      Length(16));
  allocator_->forwarder().min_free_pages_to_break_sparse_hugepage.set(
      Length(8));
  EXPECT_EQ(
      ReleasePages(Length(32), PageReleaseReason::kProcessBackgroundActions),
      Length(10));
  EXPECT_TRUE(GetHugepageState(hp_dense).unbroken);
  EXPECT_EQ(GetHugepageState(hp_dense).released_pages, Length(0));
  EXPECT_FALSE(GetHugepageState(hp_sparse).unbroken);
  EXPECT_EQ(GetHugepageState(hp_sparse).released_pages, Length(10));

  // Lowering the dense floor at runtime to 8 pages breaks live hp_dense.
  allocator_->forwarder().min_free_pages_to_break_dense_hugepage.set(Length(8));
  allocator_->forwarder().min_free_pages_to_break_sparse_hugepage.set(
      Length(16));
  EXPECT_EQ(
      ReleasePages(Length(32), PageReleaseReason::kProcessBackgroundActions),
      Length(12));
  EXPECT_FALSE(GetHugepageState(hp_dense).unbroken);
  EXPECT_EQ(GetHugepageState(hp_dense).released_pages, Length(12));

  for (const AllocationState& span : dense_spans) {
    DeleteWithInfo(span, kDenseInfo);
  }
  DeleteWithInfo(sparse_keep1, kSparseInfo);
  DeleteWithInfo(sparse_keep2, kSparseInfo);

  // Sampled/cold partitions ignore both break floors and keep a 1-page floor
  // because their backing VMAs are marked MADV_NOHUGEPAGE.
  FakeHugePageAwareAllocator cold_allocator({.tag = MemoryTag::kSampledOrCold});
  cold_allocator.forwarder().filler_skip_subrelease_cold_short_interval.set(
      absl::ZeroDuration());
  cold_allocator.forwarder().filler_skip_subrelease_cold_long_interval.set(
      absl::ZeroDuration());
  cold_allocator.forwarder().min_free_pages_to_break_dense_hugepage.set(
      kPagesPerHugePage);
  cold_allocator.forwarder().min_free_pages_to_break_sparse_hugepage.set(
      kPagesPerHugePage);

  std::vector<AllocationState> cold_dense_spans;
  cold_dense_spans.reserve(kPagesPerHugePage.raw_num());
  for (size_t i = 0; i < kPagesPerHugePage.raw_num(); ++i) {
    cold_dense_spans.push_back(cold_allocator.New(Length(1), kDenseInfo));
  }
  const HugePage hp_cold_dense =
      HugePageContaining(cold_dense_spans.front().r.p);

  AllocationState cold_sparse_keep1 =
      cold_allocator.New(kPagesPerHugePage / 2, kSparseInfo);
  AllocationState cold_sparse_keep2 =
      cold_allocator.New(kPagesPerHugePage / 2 - Length(2), kSparseInfo);
  AllocationState cold_sparse_free = cold_allocator.New(Length(2), kSparseInfo);
  const HugePage hp_cold_sparse = HugePageContaining(cold_sparse_keep1.r.p);

  {
    PageHeapSpinLockHolder l;
    for (int i = 0; i < 2; ++i) {
      cold_allocator.Delete(cold_dense_spans.back(), kDenseInfo);
      cold_dense_spans.pop_back();
    }
    cold_allocator.Delete(cold_sparse_free, kSparseInfo);
  }

  Length cold_released;
  bool cold_dense_unbroken = true;
  bool cold_sparse_unbroken = true;
  {
    PageHeapSpinLockHolder l;
    cold_released = cold_allocator.ReleaseAtLeastNPages(
        Length(4), PageReleaseReason::kProcessBackgroundActions);
    cold_dense_unbroken =
        cold_allocator.forwarder().GetHugepage(hp_cold_dense).Get()->unbroken();
    cold_sparse_unbroken = cold_allocator.forwarder()
                               .GetHugepage(hp_cold_sparse)
                               .Get()
                               ->unbroken();
  }
  EXPECT_EQ(cold_released, Length(4));
  EXPECT_FALSE(cold_dense_unbroken);
  EXPECT_FALSE(cold_sparse_unbroken);

  {
    PageHeapSpinLockHolder l;
    for (const AllocationState& span : cold_dense_spans) {
      cold_allocator.Delete(span, kDenseInfo);
    }
    cold_allocator.Delete(cold_sparse_keep1, kSparseInfo);
    cold_allocator.Delete(cold_sparse_keep2, kSparseInfo);
  }
}

TEST_P(HugePageAwareAllocatorTest, MaxFreePagesToCollapseHugepage) {
  if (kPagesPerHugePage < Length(32)) {
    GTEST_SKIP() << "Requires at least 32 pages per hugepage.";
  }

  constexpr SpanAllocInfo kDenseInfo = {
      .objects_per_span = 1,
      .density = AccessDensityPrediction::kDense,
  };
  constexpr SpanAllocInfo kSparseInfo = {
      .objects_per_span = 1,
      .density = AccessDensityPrediction::kSparse,
  };

  StubPageFlags pageflags;
  NoopResidency residency;
  allocator_->forwarder().enable_unfiltered_collapse.set(
      EnableUnfilteredCollapse::kDisabled);
  allocator_->forwarder().set_collapse_succeeds(true);

  // Fill one dense hugepage (12 free pages after frees) and one sparse
  // hugepage (10 free pages after free).
  std::vector<AllocationState> dense_spans;
  dense_spans.reserve(kPagesPerHugePage.raw_num());
  for (size_t i = 0; i < kPagesPerHugePage.raw_num(); ++i) {
    dense_spans.push_back(New(Length(1), kDenseInfo));
  }
  const HugePage hp_dense = HugePageContaining(dense_spans.front().r.p);
  for (const AllocationState& span : dense_spans) {
    ASSERT_EQ(HugePageContaining(span.r.p), hp_dense);
  }

  AllocationState sparse_keep1 = New(kPagesPerHugePage / 2, kSparseInfo);
  AllocationState sparse_keep2 =
      New(kPagesPerHugePage / 2 - Length(10), kSparseInfo);
  AllocationState sparse_free = New(Length(10), kSparseInfo);
  const HugePage hp_sparse = HugePageContaining(sparse_keep1.r.p);
  ASSERT_EQ(HugePageContaining(sparse_keep2.r.p), hp_sparse);
  ASSERT_EQ(HugePageContaining(sparse_free.r.p), hp_sparse);

  for (size_t i = 0; i < 12; ++i) {
    DeleteWithInfo(dense_spans.back(), kDenseInfo);
    dense_spans.pop_back();
  }
  DeleteWithInfo(sparse_free, kSparseInfo);

  auto get_residency_state = [&](HugePage hp) {
    PageHeapSpinLockHolder l;
    return allocator_->forwarder()
        .GetHugepage(hp)
        .Get()
        ->GetHugePageResidencyState();
  };

  // Asymmetric ceilings (12 dense, 8 sparse): hp_dense (12 <= 12) collapses
  // while hp_sparse (10 > 8) is skipped.
  allocator_->forwarder().max_free_pages_to_collapse_dense_hugepage.set(
      Length(12));
  allocator_->forwarder().max_free_pages_to_collapse_sparse_hugepage.set(
      Length(8));
  allocator_->TreatHugepageTrackers(EnableCollapse::kEnabled, &pageflags,
                                    &residency);
  EXPECT_TRUE(get_residency_state(hp_dense).maybe_hugepage_backed);
  EXPECT_FALSE(get_residency_state(hp_dense).collapse_skipped);
  EXPECT_FALSE(get_residency_state(hp_sparse).maybe_hugepage_backed);
  EXPECT_TRUE(get_residency_state(hp_sparse).collapse_skipped);

  // Raising sparse ceiling to 10 at runtime allows hp_sparse to collapse on
  // the next sweep after kRecordInterval.
  allocator_->forwarder().AdvanceClock(kRecordInterval + absl::Minutes(1));
  allocator_->forwarder().max_free_pages_to_collapse_sparse_hugepage.set(
      Length(10));
  allocator_->TreatHugepageTrackers(EnableCollapse::kEnabled, &pageflags,
                                    &residency);
  EXPECT_TRUE(get_residency_state(hp_sparse).maybe_hugepage_backed);
  EXPECT_FALSE(get_residency_state(hp_sparse).collapse_skipped);

  for (const AllocationState& span : dense_spans) {
    DeleteWithInfo(span, kDenseInfo);
  }
  DeleteWithInfo(sparse_keep1, kSparseInfo);
  DeleteWithInfo(sparse_keep2, kSparseInfo);
}

TEST_P(HugePageAwareAllocatorTest, FillerPreferReleasedOverDonated) {
  if (kPagesPerHugePage < Length(8)) {
    GTEST_SKIP() << "Requires at least 8 pages per hugepage.";
  }

  allocator_->forwarder().hpaa_subrelease.set(true);
  allocator_->forwarder().filler_skip_subrelease_short_interval.set(
      absl::ZeroDuration());
  allocator_->forwarder().filler_skip_subrelease_long_interval.set(
      absl::ZeroDuration());
  allocator_->forwarder().release_max_filler_pages.set(true);
  allocator_->forwarder().min_free_pages_to_break_dense_hugepage.set(Length(1));
  allocator_->forwarder().min_free_pages_to_break_sparse_hugepage.set(
      Length(1));

  constexpr SpanAllocInfo kSpanInfo = {
      .objects_per_span = 1,
      .density = AccessDensityPrediction::kSparse,
  };
  const Length kLargeWithTail = 2 * kPagesPerHugePage + Length(1);

  auto donated_and_abandoned = [&]() {
    PageHeapSpinLockHolder l;
    return std::pair<HugeLength, Length>(allocator_->DonatedHugePages(),
                                         allocator_->AbandonedPages());
  };

  // Pin a regular filler hugepage and drain all its free backed pages onto
  // regular_alloc_released_ via release_max_filler_pages.
  AllocationState pin = New(Length(1), kSpanInfo);
  const HugePage regular_hp = HugePageContaining(pin.r.p);
  ReleasePages(Length(1), PageReleaseReason::kProcessBackgroundActions);
  ASSERT_EQ(GetHugepageState(regular_hp).released_pages,
            kPagesPerHugePage - Length(1));

  // 1. Enabled: small allocations prefer the subreleased regular hugepage
  //    ahead of a freshly donated tail, so freeing the large allocation
  //    reassembles the tail without abandoning pages.
  allocator_->forwarder().filler_prefer_released_over_donated.set(
      PreferReleasedOverDonated::kEnabled);
  AllocationState large1 = New(kLargeWithTail, kSpanInfo);
  ASSERT_TRUE(large1.donated);
  const HugePage donated_hp1 = HugePageContaining(large1.r.p) + NHugePages(2);

  AllocationState small1 = New(Length(1), kSpanInfo);
  EXPECT_EQ(HugePageContaining(small1.r.p), regular_hp);
  EXPECT_NE(HugePageContaining(small1.r.p), donated_hp1);

  Delete(large1, 1);
  EXPECT_EQ(donated_and_abandoned(), std::make_pair(NHugePages(0), Length(0)));

  // 2. Flip to disabled mid-run while live spans remain: a small allocation
  //    now carves into the donated tail ahead of regular_alloc_released_,
  //    pinning the tail hugepage when the large allocation is freed.
  allocator_->forwarder().filler_prefer_released_over_donated.set(
      PreferReleasedOverDonated::kDisabled);
  AllocationState large2 = New(kLargeWithTail, kSpanInfo);
  ASSERT_TRUE(large2.donated);
  const HugePage donated_hp2 = HugePageContaining(large2.r.p) + NHugePages(2);

  AllocationState small2 = New(Length(1), kSpanInfo);
  EXPECT_EQ(HugePageContaining(small2.r.p), donated_hp2);

  Delete(large2, 1);
  EXPECT_EQ(donated_and_abandoned(), std::make_pair(NHugePages(1), Length(1)));

  // 3. Flip back to enabled mid-run: drain regular_alloc_ (which now holds
  //    donated_hp2) and confirm a new donated tail is once again protected.
  allocator_->forwarder().filler_prefer_released_over_donated.set(
      PreferReleasedOverDonated::kEnabled);
  ReleasePages(Length(1), PageReleaseReason::kProcessBackgroundActions);

  AllocationState large3 = New(kLargeWithTail, kSpanInfo);
  ASSERT_TRUE(large3.donated);
  const HugePage donated_hp3 = HugePageContaining(large3.r.p) + NHugePages(2);

  AllocationState small3 = New(Length(1), kSpanInfo);
  EXPECT_NE(HugePageContaining(small3.r.p), donated_hp3);

  Delete(large3, 1);
  EXPECT_EQ(donated_and_abandoned(), std::make_pair(NHugePages(1), Length(1)));

  // Release small2 and small3 so donated_hp2 returns to HugeCache and only
  // regular_hp remains in the filler with `pin` and `small1` (2 pages used).
  Delete(small3, 1);
  Delete(small2, 1);
  EXPECT_EQ(donated_and_abandoned(), std::make_pair(NHugePages(0), Length(0)));

  // 4. Enabled fallback: once regular and subreleased hugepages have no space,
  //    small allocations still fall back to donated tail hugepages.
  AllocationState large4 = New(kLargeWithTail, kSpanInfo);
  ASSERT_TRUE(large4.donated);
  const HugePage donated_hp4 = HugePageContaining(large4.r.p) + NHugePages(2);

  AllocationState fill_regular = New(kPagesPerHugePage - Length(2), kSpanInfo);
  EXPECT_EQ(HugePageContaining(fill_regular.r.p), regular_hp);

  AllocationState small4 = New(Length(1), kSpanInfo);
  EXPECT_EQ(HugePageContaining(small4.r.p), donated_hp4);

  Delete(large4, 1);
  EXPECT_EQ(donated_and_abandoned(), std::make_pair(NHugePages(1), Length(1)));

  Delete(small4, 1);
  EXPECT_EQ(donated_and_abandoned(), std::make_pair(NHugePages(0), Length(0)));
  Delete(fill_regular, 1);
  Delete(small1, 1);
  Delete(pin, 1);
}

TEST_P(HugePageAwareAllocatorTest, SubreleaseOrderByAllocationTime) {
  constexpr SpanAllocInfo kSparseInfo = {
      .objects_per_span = 1,
      .density = AccessDensityPrediction::kSparse,
  };
  constexpr Length kBand = BytesToLengthCeil(kHugePageSize / 16);

  allocator_->forwarder().hpaa_subrelease.set(true);
  allocator_->forwarder().filler_skip_subrelease_short_interval.set(
      absl::ZeroDuration());
  allocator_->forwarder().filler_skip_subrelease_long_interval.set(
      absl::ZeroDuration());
  allocator_->forwarder().release_max_filler_pages.set(false);
  allocator_->forwarder().min_free_pages_to_break_sparse_hugepage.set(
      Length(1));

  struct TrackedPage {
    AllocationState keep;
    AllocationState fill1;
    AllocationState fill2;
    HugePage hp;
    Length free_pages;
  };
  // Populate four sparse hugepages in band 1 from oldest (most used pages) to
  // newest (fewest used pages, placed at the front of the filler freelist).
  std::array<TrackedPage, 4> pages;
  for (int i = 0; i < 4; ++i) {
    if (i > 0) {
      huge_page_allocator_internal::FakeHugePageStaticForwarder::AdvanceClock(
          absl::Seconds(120));
    }
    Length used = Length(1);
    if constexpr (kBand >= Length(4)) {
      used = kBand + Length(3 - i);
    }
    const Length rem = kPagesPerHugePage - used;
    pages[i].keep = New(used, kSparseInfo);
    pages[i].fill1 = New(rem / 2, kSparseInfo);
    pages[i].fill2 = New(rem - rem / 2, kSparseInfo);
    pages[i].hp = HugePageContaining(pages[i].keep.r.p);
    pages[i].free_pages = rem;
    ASSERT_EQ(HugePageContaining(pages[i].fill1.r.p), pages[i].hp);
    ASSERT_EQ(HugePageContaining(pages[i].fill2.r.p), pages[i].hp);
  }
  for (TrackedPage& page : pages) {
    DeleteWithInfo(page.fill1, kSparseInfo);
    DeleteWithInfo(page.fill2, kSparseInfo);
  }

  // Flip back and forth between modes with live trackers in flight:
  //   kEnabled  -> oldest pages[0] (background release)
  //   kDisabled -> emptiest/MRU pages[3] (background release)
  //   kEnabled  -> oldest remaining pages[1] (hard-limit release)
  //   kDisabled -> remaining pages[2] (background release)
  allocator_->forwarder().subrelease_order_by_allocation_time.set(
      SubreleaseOrderByAllocationTime::kEnabled);
  EXPECT_EQ(
      ReleasePages(Length(1), PageReleaseReason::kProcessBackgroundActions),
      pages[0].free_pages);
  EXPECT_FALSE(GetHugepageState(pages[0].hp).unbroken);
  EXPECT_TRUE(GetHugepageState(pages[3].hp).unbroken);

  allocator_->forwarder().subrelease_order_by_allocation_time.set(
      SubreleaseOrderByAllocationTime::kDisabled);
  EXPECT_EQ(
      ReleasePages(Length(1), PageReleaseReason::kProcessBackgroundActions),
      pages[3].free_pages);
  EXPECT_FALSE(GetHugepageState(pages[3].hp).unbroken);
  EXPECT_TRUE(GetHugepageState(pages[1].hp).unbroken);

  allocator_->forwarder().subrelease_order_by_allocation_time.set(
      SubreleaseOrderByAllocationTime::kEnabled);
  {
    PageHeapSpinLockHolder l;
    EXPECT_EQ(allocator_->ReleaseAtLeastNPagesBreakingHugepages(
                  Length(1), PageReleaseReason::kSoftLimitExceeded),
              pages[1].free_pages);
  }
  EXPECT_FALSE(GetHugepageState(pages[1].hp).unbroken);
  EXPECT_TRUE(GetHugepageState(pages[2].hp).unbroken);

  allocator_->forwarder().subrelease_order_by_allocation_time.set(
      SubreleaseOrderByAllocationTime::kDisabled);
  EXPECT_EQ(
      ReleasePages(Length(1), PageReleaseReason::kProcessBackgroundActions),
      pages[2].free_pages);
  EXPECT_FALSE(GetHugepageState(pages[2].hp).unbroken);

  for (TrackedPage& page : pages) {
    DeleteWithInfo(page.keep, kSparseInfo);
  }
}

TEST_P(HugePageAwareAllocatorTest, RoundEnormousAllocsToHugepage) {
  constexpr Length kRegionPages = HugeRegion::size().in_pages();
  constexpr Length kOneOverRegion = kRegionPages + Length(1);
  constexpr Length kRoundedOverRegion =
      (HugeRegion::size() + NHugePages(1)).in_pages();
  constexpr Length kMaxRounded = HugeLength::max().in_pages();
  constexpr SpanAllocInfo kSpanInfo = {
      .objects_per_span = 1,
      .density = AccessDensityPrediction::kSparse,
  };

  auto donated_huge_pages = [&]() {
    PageHeapSpinLockHolder l;
    return allocator_->DonatedHugePages();
  };

  // Disabled: enormous allocations keep their exact page count and donate the
  // trailing partial hugepage.
  allocator_->forwarder().round_enormous_allocs_to_hugepage.set(
      RoundEnormousAllocsToHugepage::kDisabled);
  EXPECT_EQ(allocator_->AllocatedPages(kRegionPages), kRegionPages);
  EXPECT_EQ(allocator_->AllocatedPages(kOneOverRegion), kOneOverRegion);
  EXPECT_EQ(allocator_->AllocatedPages(kMaxRounded - Length(1)),
            kMaxRounded - Length(1));
  EXPECT_EQ(allocator_->AllocatedPages(Length::max()), Length::max());

  AllocationState unrounded = New(kOneOverRegion, kSpanInfo);
  EXPECT_EQ(unrounded.r.n, kOneOverRegion);
  EXPECT_TRUE(unrounded.donated);
  EXPECT_EQ(donated_huge_pages(), NHugePages(1));
  Delete(unrounded, /*objects_per_span=*/1);
  EXPECT_EQ(donated_huge_pages(), NHugePages(0));

  // Enabled: requests > HugeRegion::size() round up to whole hugepages (unless
  // rounding would overflow HugeLength::max()), avoiding donated tails.
  allocator_->forwarder().round_enormous_allocs_to_hugepage.set(
      RoundEnormousAllocsToHugepage::kEnabled);
  EXPECT_EQ(allocator_->AllocatedPages(kRegionPages), kRegionPages);
  EXPECT_EQ(allocator_->AllocatedPages(kOneOverRegion), kRoundedOverRegion);
  EXPECT_EQ(allocator_->AllocatedPages(kRoundedOverRegion), kRoundedOverRegion);
  EXPECT_EQ(allocator_->AllocatedPages(kMaxRounded - Length(1)), kMaxRounded);
  EXPECT_EQ(allocator_->AllocatedPages(kMaxRounded), kMaxRounded);
  EXPECT_EQ(allocator_->AllocatedPages(kMaxRounded + Length(1)),
            kMaxRounded + Length(1));
  EXPECT_EQ(allocator_->AllocatedPages(Length::max()), Length::max());

  AllocationState rounded = New(kOneOverRegion, kSpanInfo);
  EXPECT_EQ(rounded.r.n, kRoundedOverRegion);
  EXPECT_FALSE(rounded.donated);
  EXPECT_EQ(donated_huge_pages(), NHugePages(0));
  Delete(rounded, /*objects_per_span=*/1);

  // NewAligned also rounds enormous requests so overaligned allocations do not
  // donate a partial tail hugepage.
  AllocationState aligned =
      allocator_->NewAligned(kOneOverRegion, Length(2), kSpanInfo);
  ASSERT_TRUE(aligned);
  EXPECT_EQ(aligned.r.n, kRoundedOverRegion);
  EXPECT_FALSE(aligned.donated);
  EXPECT_EQ(donated_huge_pages(), NHugePages(0));
  {
    PageHeapSpinLockHolder l;
    allocator_->Delete(aligned, kSpanInfo);
  }
  EXPECT_EQ(donated_huge_pages(), NHugePages(0));
}

TEST(HugePageAwareAllocatorDeathTest, DoubleFreeReportsError) {
  FakeHugePageAwareAllocator allocator({.tag = MemoryTag::kNormal});
  constexpr SpanAllocInfo kSpanInfo = {
      .objects_per_span = 1,
      .density = AccessDensityPrediction::kSparse,
  };
  auto delete_allocation = [&](AllocationState s) {
    PageHeapSpinLockHolder l;
    allocator.Delete(s, kSpanInfo);
  };

  // 1. Double-free of `n < kPagesPerHugePage` after its PageTracker was
  //    drained to HugeCache (`GetTracker(hp) == nullptr`).
  //    Keep another small allocation live on a separate hugepage so
  //    `info_.RecordFree` does not underflow `total_small_` first.
  AllocationState keep_hp0_a = allocator.New(kPagesPerHugePage / 2, kSpanInfo);
  AllocationState keep_hp0_b = allocator.New(kPagesPerHugePage / 2, kSpanInfo);
  AllocationState small = allocator.New(Length(1), kSpanInfo);
  ASSERT_TRUE(small);
  ASSERT_NE(HugePageContaining(small.r.p), HugePageContaining(keep_hp0_a.r.p));
  delete_allocation(small);
  EXPECT_DEATH(delete_allocation(small), "Double free of");
  delete_allocation(keep_hp0_a);
  delete_allocation(keep_hp0_b);

  // 2. Double-free of a multi-hugepage allocation with slack after the tail
  //    hugepage was reused for a non-donated PageTracker
  //    (`!pt->was_donated()`). Keep another donated allocation live so
  //    `info_.RecordFree` does not underflow `total_slack_` first.
  AllocationState large =
      allocator.New(kPagesPerHugePage + Length(1), kSpanInfo);
  ASSERT_TRUE(large);
  delete_allocation(large);
  AllocationState fill1 = allocator.New(kPagesPerHugePage / 2, kSpanInfo);
  AllocationState fill2 = allocator.New(kPagesPerHugePage / 2, kSpanInfo);
  AllocationState tail_small = allocator.New(Length(1), kSpanInfo);
  ASSERT_EQ(HugePageContaining(tail_small.r.p),
            HugePageContaining(large.r.p) + NHugePages(1));
  delete_allocation(fill1);
  delete_allocation(fill2);
  AllocationState keep_large =
      allocator.New(2 * kPagesPerHugePage + Length(1), kSpanInfo);
  ASSERT_TRUE(keep_large);
  EXPECT_DEATH(delete_allocation(large), "Double free of");
  delete_allocation(keep_large);
  delete_allocation(tail_small);
}

// Models a backing allocator that must take a released hugepage back from the
// host before use, and can refuse it (quarantine).
class SynchronizingForwarder
    : public huge_page_allocator_internal::FakeHugePageStaticForwarder {
 public:
  [[nodiscard]] bool NeedsSynchronizeBeforeReuse() const { return true; }
  bool Back(Range r) { return NotifyBack(r); }
  bool NotifyBack(Range r) {
    ++calls;
    last = r;
    if (reject > 0) {
      --reject;
      // No heap allocation here: this runs inside the allocator.
      TC_CHECK_LT(num_rejected, rejected.size());
      rejected[num_rejected++] = r;
      return false;
    }
    return huge_page_allocator_internal::FakeHugePageStaticForwarder::
        NotifyBack(r);
  }

  [[nodiscard]] bool OverlapsRejected(Range r) const {
    for (size_t i = 0; i < num_rejected; ++i) {
      const Range& q = rejected[i];
      if (r.p < q.p + q.n && q.p < r.p + r.n) return true;
    }
    return false;
  }

  int calls = 0;
  int reject = 0;
  Range last;
  size_t num_rejected = 0;
  std::array<Range, 128> rejected;
};

class SynchronizingAllocatorTest : public testing::Test {
 protected:
  static constexpr SpanAllocInfo kSpanInfo = {
      .objects_per_span = 1, .density = AccessDensityPrediction::kSparse};

  Length UsedPages() {
    PageHeapSpinLockHolder l;
    const BackingStats s = allocator_.stats();
    return BytesToLengthFloor(s.system_bytes - s.free_bytes - s.unmapped_bytes);
  }

  huge_page_allocator_internal::HugePageAwareAllocator<SynchronizingForwarder>
      allocator_{HugePageAwareAllocatorOptions{.tag = MemoryTag::kNormal}};
};

// A region marks a hugepage backed when its first allocation is carved out,
// before that allocation is synchronized.  Later allocations on the hugepage
// must be synchronized too, or the first one could zero their data.
TEST_F(SynchronizingAllocatorTest, EveryRegionAllocationIsSynchronized) {
  constexpr Length kSize = kPagesPerHugePage + kPagesPerHugePage / 2;
  auto active_regions = [&] {
    PageHeapSpinLockHolder l;
    return allocator_.region().ActiveRegions();
  };
  // Accumulate enough slack for the allocator to start using regions.
  for (int i = 0; i < 1000 && active_regions() == 0; ++i) {
    ASSERT_TRUE(allocator_.New(kSize, kSpanInfo));
  }
  ASSERT_GT(active_regions(), 0);

  // Fill up to a hugepage boundary, then leave 3/4 of a hugepage free: more
  // than any hugepage in the filler has, so that the next allocation lands
  // there.
  ASSERT_TRUE(allocator_.New(kSize, kSpanInfo));
  const AllocationState first =
      allocator_.New(kPagesPerHugePage + kPagesPerHugePage / 4, kSpanInfo);
  ASSERT_TRUE(first);
  const int before = allocator_.forwarder().calls;
  const AllocationState sibling =
      allocator_.New(kPagesPerHugePage * 5 / 8, kSpanInfo);
  ASSERT_TRUE(sibling);
  const HugePage shared = HugePageContaining(first.r.p + first.r.n - Length(1));
  ASSERT_EQ(HugePageContaining(sibling.r.p), shared);
  ASSERT_EQ(HugePageContaining(sibling.r.p + sibling.r.n - Length(1)), shared);
  EXPECT_EQ(allocator_.forwarder().calls, before + 1);
  EXPECT_EQ(allocator_.forwarder().last.p, sibling.r.p);
  EXPECT_EQ(allocator_.forwarder().last.n, sibling.r.n);
}

TEST_F(SynchronizingAllocatorTest, SmallAllocationSkipsQuarantinedHugepage) {
  allocator_.forwarder().reject = 3;
  const AllocationState s = allocator_.New(Length(1), kSpanInfo);
  ASSERT_TRUE(s);
  EXPECT_EQ(allocator_.forwarder().num_rejected, 3);
  EXPECT_FALSE(allocator_.forwarder().OverlapsRejected(s.r));
  // Only the quarantined hugepages are lost.
  EXPECT_EQ(UsedPages(), Length(1) + 3 * kPagesPerHugePage);
  // They are not handed out later either.
  for (int i = 0; i < 100; ++i) {
    const AllocationState t = allocator_.New(kPagesPerHugePage, kSpanInfo);
    ASSERT_TRUE(t);
    EXPECT_FALSE(allocator_.forwarder().OverlapsRejected(t.r));
  }
}

TEST_F(SynchronizingAllocatorTest, QuarantinedTailReturnsHealthyHugepages) {
  constexpr Length kSize = 2 * kPagesPerHugePage + Length(1);
  allocator_.forwarder().reject = 1;
  const AllocationState s = allocator_.New(kSize, kSpanInfo);
  ASSERT_TRUE(s);
  EXPECT_FALSE(allocator_.forwarder().OverlapsRejected(s.r));
  EXPECT_EQ(UsedPages(), kSize + kPagesPerHugePage);
  {
    PageHeapSpinLockHolder l;
    EXPECT_EQ(allocator_.DonatedHugePages(), NHugePages(1));
    allocator_.Delete(s, kSpanInfo);
    EXPECT_EQ(allocator_.DonatedHugePages(), NHugePages(0));
  }
  EXPECT_EQ(UsedPages(), kPagesPerHugePage);
}

TEST_F(SynchronizingAllocatorTest, WholeHugepageAllocationsRetry) {
  constexpr Length kSize = 2 * kPagesPerHugePage;
  allocator_.forwarder().reject = 1;
  AllocationState s = allocator_.New(kSize, kSpanInfo);
  ASSERT_TRUE(s);
  EXPECT_FALSE(allocator_.forwarder().OverlapsRejected(s.r));

  allocator_.forwarder().reject = 1;
  s = allocator_.NewAligned(kSize, Length(2), kSpanInfo);
  ASSERT_TRUE(s);
  EXPECT_FALSE(allocator_.forwarder().OverlapsRejected(s.r));
}

// If the host never answers, allocations fail after a bounded number of tries.
TEST_F(SynchronizingAllocatorTest, GivesUpWhenEverythingIsQuarantined) {
  for (const Length n : {Length(1), kPagesPerHugePage, kPagesPerHugePage * 3,
                         kPagesPerHugePage + Length(1)}) {
    allocator_.forwarder().calls = 0;
    allocator_.forwarder().reject = 1 << 20;
    EXPECT_FALSE(allocator_.New(n, kSpanInfo));
    EXPECT_LE(allocator_.forwarder().calls, 16);
  }
  allocator_.forwarder().reject = 0;
  EXPECT_TRUE(allocator_.New(Length(1), kSpanInfo));
}

}  // namespace
}  // namespace tcmalloc_internal
}  // namespace tcmalloc

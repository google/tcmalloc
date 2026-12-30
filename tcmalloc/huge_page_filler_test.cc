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

#include "tcmalloc/huge_page_filler.h"

#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <functional>
#include <iterator>
#include <optional>
#include <random>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/algorithm/container.h"
#include "absl/base/attributes.h"
#include "absl/base/internal/cycleclock.h"
#include "absl/base/internal/spinlock.h"
#include "absl/base/macros.h"
#include "absl/base/thread_annotations.h"
#include "absl/container/flat_hash_map.h"
#include "absl/container/flat_hash_set.h"
#include "absl/flags/flag.h"
#include "absl/random/random.h"
#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/strings/str_join.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/barrier.h"
#include "absl/time/time.h"
#include "tcmalloc/common.h"
#include "tcmalloc/huge_cache.h"
#include "tcmalloc/huge_page_options.h"
#include "tcmalloc/huge_page_subrelease.h"
#include "tcmalloc/huge_page_treatment.h"
#include "tcmalloc/huge_pages.h"
#include "tcmalloc/internal/clock.h"
#include "tcmalloc/internal/config.h"
#include "tcmalloc/internal/fake_clock.h"
#include "tcmalloc/internal/fake_residency.h"
#include "tcmalloc/internal/logging.h"
#include "tcmalloc/internal/memory_tag.h"
#include "tcmalloc/internal/pageflags.h"
#include "tcmalloc/internal/range_tracker.h"
#include "tcmalloc/internal/residency.h"
#include "tcmalloc/internal/system_allocator.h"
#include "tcmalloc/pages.h"
#include "tcmalloc/span.h"
#include "tcmalloc/stats.h"
#include "tcmalloc/testing/testutil.h"

using tcmalloc::tcmalloc_internal::Length;

ABSL_FLAG(double, release_until, 0.01,
          "fraction of used we target in pageheap");
ABSL_FLAG(uint64_t, bytes, 1024 * 1024 * 1024, "baseline usage");
ABSL_FLAG(double, growth_factor, 2.0, "growth over baseline");

namespace tcmalloc {
namespace tcmalloc_internal {

class PageTrackerTestPeer {
 public:
  [[nodiscard]] static bool PinnedByTreatment(const PageTracker& pt,
                                              HugePageTreatmentType type) {
    return pt.PinnedByTreatment(type);
  }
};

namespace {

// This is an arbitrary distribution taken from page requests from
// an empirical driver test.  It seems realistic enough. We trim it to
// [1, last].
//
std::discrete_distribution<size_t> EmpiricalDistribution(Length last) {
  std::vector<size_t> page_counts = []() {
    std::vector<size_t> ret(12289);
    ret[1] = 375745576;
    ret[2] = 59737961;
    ret[3] = 35549390;
    ret[4] = 43896034;
    ret[5] = 17484968;
    ret[6] = 15830888;
    ret[7] = 9021717;
    ret[8] = 208779231;
    ret[9] = 3775073;
    ret[10] = 25591620;
    ret[11] = 2483221;
    ret[12] = 3595343;
    ret[13] = 2232402;
    ret[16] = 17639345;
    ret[21] = 4215603;
    ret[25] = 4212756;
    ret[28] = 760576;
    ret[30] = 2166232;
    ret[32] = 3021000;
    ret[40] = 1186302;
    ret[44] = 479142;
    ret[48] = 570030;
    ret[49] = 101262;
    ret[55] = 592333;
    ret[57] = 236637;
    ret[64] = 785066;
    ret[65] = 44700;
    ret[73] = 539659;
    ret[80] = 342091;
    ret[96] = 488829;
    ret[97] = 504;
    ret[113] = 242921;
    ret[128] = 157206;
    ret[129] = 145;
    ret[145] = 117191;
    ret[160] = 91818;
    ret[192] = 67824;
    ret[193] = 144;
    ret[225] = 40711;
    ret[256] = 38569;
    ret[257] = 1;
    ret[297] = 21738;
    ret[320] = 13510;
    ret[384] = 19499;
    ret[432] = 13856;
    ret[490] = 9849;
    ret[512] = 3024;
    ret[640] = 3655;
    ret[666] = 3963;
    ret[715] = 2376;
    ret[768] = 288;
    ret[1009] = 6389;
    ret[1023] = 2788;
    ret[1024] = 144;
    ret[1280] = 1656;
    ret[1335] = 2592;
    ret[1360] = 3024;
    ret[1536] = 432;
    ret[2048] = 288;
    ret[2560] = 72;
    ret[3072] = 360;
    ret[12288] = 216;
    return ret;
  }();

  Length lim = last;
  auto i = page_counts.begin();
  // remember lim might be too big (in which case we use the whole
  // vector...)

  auto j = page_counts.size() > lim.raw_num() ? i + (lim.raw_num() + 1)
                                              : page_counts.end();

  return std::discrete_distribution<size_t>(i, j);
}

class FakePageFlags : public PageFlagsBase {
 public:
  FakePageFlags() = default;
  std::optional<PageStats> Get(const void* addr, size_t size) override {
    return PageStats{};
  }

  PageFlagsBitmaps GetSinglePageBitmaps(const void* addr) override {
    PageId p = PageIdContaining(addr);
    HugePage hp = HugePageContaining(p);
    auto it = page_flags_bitmaps_.find(hp.start_addr());
    EXPECT_NE(it, page_flags_bitmaps_.end());
    return it->second;
  }

  void SetStaleBitmap(const void* addr, const ResidencyBitmap& stale) {
    PageId p = PageIdContaining(addr);
    HugePage hp = HugePageContaining(p);
    page_flags_bitmaps_[hp.start_addr()] = {.stale = stale,
                                            .status = absl::StatusCode::kOk};
  }

  void MarkHugePageBacked(void* addr, bool is_hugepage_backed) {
    PageId p = PageIdContaining(addr);
    HugePage hp = HugePageContaining(p);
    is_hugepage_backed_[hp.start_addr()] = is_hugepage_backed;
  }

  void MarkHugePageBackedUnknown(void* addr) {
    PageId p = PageIdContaining(addr);
    HugePage hp = HugePageContaining(p);
    is_hugepage_backed_[hp.start_addr()] = std::nullopt;
  }

  std::optional<bool> IsHugepageBacked(const void* addr) override {
    PageId p = PageIdContaining(addr);
    HugePage hp = HugePageContaining(p);
    auto it = is_hugepage_backed_.find(hp.start_addr());
    std::optional<bool> ret =
        it == is_hugepage_backed_.end() ? false : it->second;
    if (unlocked_hook_ != nullptr) {
      unlocked_hook_(addr);
    }
    return ret;
  }

  // Runs during IsHugepageBacked, while pageheap_lock is dropped.
  std::function<void(const void*)> unlocked_hook_;

 private:
  absl::flat_hash_map<const void*, std::optional<bool>> is_hugepage_backed_;
  absl::flat_hash_map<const void*, PageFlagsBitmaps> page_flags_bitmaps_;
};

class FakeResidency : public NoopResidency {
 public:
  FakeResidency() = default;

  SinglePageBitmaps GetUnbackedAndSwappedBitmaps(const void* addr) override {
    PageId p = PageIdContaining(addr);
    HugePage hp = HugePageContaining(p);
    auto it = residency_bitmaps_.find(hp.start_addr());
    EXPECT_NE(it, residency_bitmaps_.end());
    SinglePageBitmaps ret = it->second;
    if (unlocked_hook_ != nullptr) {
      unlocked_hook_(addr);
    }
    return ret;
  }

  // Runs during GetUnbackedAndSwappedBitmaps, while pageheap_lock is dropped.
  std::function<void(const void*)> unlocked_hook_;

  void SetUnbackedAndSwappedBitmaps(const void* addr,
                                    const Bitmap<kMaxResidencyBits>& unbacked,
                                    const Bitmap<kMaxResidencyBits>& swapped) {
    PageId p = PageIdContaining(addr);
    HugePage hp = HugePageContaining(p);
    residency_bitmaps_[hp.start_addr()] = {unbacked, swapped,
                                           absl::StatusCode::kOk};
  }

 private:
  absl::flat_hash_map<const void*, SinglePageBitmaps> residency_bitmaps_;
};

class MockCollapse final : public MemoryModifyFunction {
 public:
  MockCollapse() = default;
  [[nodiscard]] MemoryModifyStatus operator()(Range r) override {
    EXPECT_EQ(r.n, kPagesPerHugePage);
    {
      absl::base_internal::SpinLockHolder l(lock_);
      ++collapsed_[r.start_addr()];
    }
    FakeClock::Advance(latency_);
    if (unlocked_hook_ != nullptr) {
      unlocked_hook_(r);
    }
    return {.success = success_, .error_number = error_number_};
  }

  // Runs during the collapse, i.e. while pageheap_lock is dropped.
  std::function<void(Range)> unlocked_hook_;

  bool TriedCollapse(void* addr) const {
    PageId p = PageIdContaining(addr);
    HugePage hp = HugePageContaining(p);
    absl::base_internal::SpinLockHolder l(lock_);
    return collapsed_.contains(hp.start_addr());
  }

  int TimesCollapsed(void* addr) {
    PageId p = PageIdContaining(addr);
    HugePage hp = HugePageContaining(p);
    absl::base_internal::SpinLockHolder l(lock_);
    return collapsed_.contains(hp.start_addr()) ? collapsed_[hp.start_addr()]
                                                : 0;
  }

  void SetSuccess(bool success) { success_ = success; }
  void SetErrorNumber(int error_number) { error_number_ = error_number; }
  void SetLatency(absl::Duration latency) { latency_ = latency; }

 private:
  mutable absl::base_internal::SpinLock lock_;
  absl::flat_hash_map<void*, int> collapsed_ ABSL_GUARDED_BY(lock_);
  bool success_ = true;
  int error_number_ = 0;
  absl::Duration latency_;
};

class MockSetAnonVmaName final : public MemoryTagFunction {
 public:
  MockSetAnonVmaName() = default;
  void operator()(Range r, std::optional<absl::string_view> name) override {
    // The hook models work that interleaves with this naming before it takes
    // effect: the treatment names with pageheap_lock dropped, so anything
    // that runs here is ordered before the name lands.
    if (unlocked_hook_ != nullptr) {
      unlocked_hook_(r, name);
    }
    if (!ignore_name_) {
      EXPECT_EQ(r.n, kPagesPerHugePage);
      if (name.has_value()) {
        EXPECT_EQ(name, expected_name_);
      } else {
        EXPECT_EQ(expected_name_, "tcmalloc_region_NORMAL");
      }
    }
    last_call_named_.store(name.has_value(), std::memory_order_relaxed);
    times_called_.fetch_add(1, std::memory_order_relaxed);
  }
  void SetExpectedName(absl::string_view name) { expected_name_ = name; }
  int TimesCalled() { return times_called_.load(std::memory_order_relaxed); }
  // Whether the most recent call set a name rather than resetting it.
  bool LastCallNamed() {
    return last_call_named_.load(std::memory_order_relaxed);
  }
  void SetIgnoreName(bool ignore) { ignore_name_ = ignore; }

  // Runs with pageheap_lock dropped, before the call is recorded.
  std::function<void(Range, std::optional<absl::string_view>)> unlocked_hook_;

 private:
  absl::string_view expected_name_ = "tcmalloc_region_NORMAL";
  std::atomic<int> times_called_{0};
  std::atomic<bool> last_call_named_{false};
  bool ignore_name_ = false;
};

class BlockingUnback final : public MemoryModifyFunction {
 public:
  constexpr BlockingUnback() = default;

  [[nodiscard]] MemoryModifyStatus operator()(Range r) override {
    if (!success_.load(std::memory_order_relaxed)) {
      return {.success = false, .error_number = 0};
    }
    if (backing_ != nullptr) {
      // Model MADV_DONTNEED: the pages' contents are gone.  Live allocations
      // carry a nonzero mark that FillerTest::Check verifies, so unbacking a
      // page an allocation still holds fails the test.
      for (PageId p = r.p; p < r.p + r.n; ++p) {
        TC_CHECK_LT(p.index(), backing_->size());
        (*backing_)[p.index()] = 0;
      }
    }
    return {.success = true, .error_number = 0};
  }

  // Read outside pageheap_lock once BlockingUnbackWithoutLock has dropped it.
  std::atomic<bool> success_{true};
  std::vector<size_t>* backing_ = nullptr;
};

// Mirrors HugePageAwareAllocator::UnbackWithoutLock: drops pageheap_lock
// around the unback.  Tests may install a hook that runs while the lock is
// dropped to interleave other filler operations with the retirement in
// progress.
class BlockingUnbackWithoutLock final : public MemoryModifyFunction {
 public:
  explicit BlockingUnbackWithoutLock(
      BlockingUnback& unback ABSL_ATTRIBUTE_LIFETIME_BOUND)
      : unback_(unback) {}

  [[nodiscard]] MemoryModifyStatus operator()(Range r) override
      ABSL_NO_THREAD_SAFETY_ANALYSIS {
    pageheap_lock.AssertHeld();
    pageheap_lock.unlock();
    if (unlocked_hook_ != nullptr) {
      unlocked_hook_(r);
    }
    MemoryModifyStatus ret = unback_(r);
    pageheap_lock.lock();
    return ret;
  }

  // Runs with pageheap_lock dropped.  The caller may still hold an
  // AllocationGuard, so the hook must not allocate.
  std::function<void(Range)> unlocked_hook_;

 private:
  BlockingUnback& unback_;
};

class FillerTest : public testing::Test {
 protected:
  // We have backing of one word per (normal-sized) page for our "hugepages".
  std::vector<size_t> backing_;
  // This is space efficient enough that we won't bother recycling pages.
  HugePage GetBacking() {
    intptr_t i = backing_.size();
    backing_.resize(i + kPagesPerHugePage.raw_num());
    intptr_t addr = i << kPageShift;
    TC_CHECK_EQ(addr % kHugePageSize, 0);
    return HugePageContaining(reinterpret_cast<void*>(addr));
  }

  size_t* GetFakePage(PageId p) { return &backing_[p.index()]; }

  void MarkRange(PageId p, Length n, size_t mark) {
    for (auto i = Length(0); i < n; ++i) {
      *GetFakePage(p + i) = mark;
    }
  }

  void CheckRange(PageId p, Length n, size_t mark) {
    for (auto i = Length(0); i < n; ++i) {
      EXPECT_EQ(mark, *GetFakePage(p + i));
    }
  }

  HugePageTreatmentStats GetHugePageTreatmentStats()
      ABSL_LOCKS_EXCLUDED(pageheap_lock) {
    PageHeapSpinLockHolder l;
    return filler_.GetHugePageTreatmentStats();
  }

  // Helper struct whose sole purpose is to call ResetClock() upon construction.
  struct ClockResetter {
    ClockResetter() { FakeClock::ResetClock(); }
  };

  // This ensures ResetClock() is called before the constructor runs (where
  // filler inits), so its time series has the same initial state (e.g., first
  // epoch)
  ClockResetter clock_resetter_;
  SubreleaseUnbackedMode mode_ = SubreleaseUnbackedMode::kDisabled;
  HugePageFiller<PageTracker> filler_;
  BlockingUnback blocking_unback_;
  BlockingUnbackWithoutLock blocking_unback_without_lock_{blocking_unback_};
  MockCollapse collapse_;
  MockSetAnonVmaName set_anon_vma_name_;

  explicit FillerTest(
      SubreleaseUnbackedMode mode = SubreleaseUnbackedMode::kDisabled)
      : mode_(mode),
        filler_(FakeClock::GetClock(), MemoryTag::kNormal,
                blocking_unback_without_lock_, collapse_, set_anon_vma_name_,
                mode) {
    // Reset success state
    blocking_unback_.success_ = true;
    blocking_unback_.backing_ = &backing_;
  }

  ~FillerTest() override { EXPECT_EQ(filler_.size(), NHugePages(0)); }

  // Deletes every tracker the filler parked because it was emptied while a
  // treatment held it pinned.  Returns the number of trackers deleted.
  int DrainFreedTrackers() {
    int n = 0;
    while (true) {
      PageTracker* pt;
      {
        PageHeapSpinLockHolder l;
        pt = filler_.FetchFullyFreedTracker();
      }
      if (pt == nullptr) {
        return n;
      }
      EXPECT_EQ(pt->longest_free_range(), kPagesPerHugePage);
      EXPECT_TRUE(pt->empty());
      --hp_contained_;
      delete pt;
      ++n;
    }
  }

  struct PAlloc {
    PageTracker* pt;
    PageId p;
    Length n;
    size_t mark;
    SpanAllocInfo span_alloc_info;
    bool from_released;
  };

  void Mark(const PAlloc& alloc) { MarkRange(alloc.p, alloc.n, alloc.mark); }

  void Check(const PAlloc& alloc) { CheckRange(alloc.p, alloc.n, alloc.mark); }

  size_t next_mark_{0};

  HugeLength hp_contained_{NHugePages(0)};
  Length total_allocated_{0};

  absl::InsecureBitGen gen_;
  // We usually choose the number of objects per span at random, but in tests
  // where the output is hardcoded, we disable randomization through the
  // variable below.
  bool randomize_density_ = true;

  [[nodiscard]] PageTracker::HugePageResidencyState GetResidencyState(
      const PageTracker& pt) {
    PageHeapSpinLockHolder l;
    return pt.GetHugePageResidencyState();
  }

  void CheckStats() {
    EXPECT_EQ(filler_.size(), hp_contained_);
    auto stats = filler_.stats();
    const uint64_t freelist_bytes = stats.free_bytes + stats.unmapped_bytes;
    const uint64_t used_bytes = stats.system_bytes - freelist_bytes;
    EXPECT_EQ(used_bytes, total_allocated_.in_bytes());
    EXPECT_EQ(freelist_bytes,
              (hp_contained_.in_pages() - total_allocated_).in_bytes());
  }

  PAlloc AllocateWithSpanAllocInfo(Length n, SpanAllocInfo span_alloc_info,
                                   bool donated = false) {
    TC_CHECK_LE(n, kPagesPerHugePage);
    PAlloc ret = AllocateRaw(n, span_alloc_info, donated);
    ret.n = n;
    Mark(ret);
    CheckStats();
    return ret;
  }

  std::vector<PAlloc> AllocateVectorWithSpanAllocInfo(
      Length n, SpanAllocInfo span_alloc_info, bool donated = false) {
    TC_CHECK_LE(n, kPagesPerHugePage);
    Length t(0);
    std::vector<PAlloc> ret;
    Length alloc_len =
        (span_alloc_info.density == AccessDensityPrediction::kDense) ? Length(1)
                                                                     : n;
    while (t < n) {
      ret.push_back(AllocateRaw(alloc_len, span_alloc_info, donated));
      ret.back().n = alloc_len;
      Mark(ret.back());
      CheckStats();
      t += alloc_len;
    }
    return ret;
  }

  std::vector<PAlloc> AllocateVector(Length n, bool donated = false) {
    std::vector<PAlloc> ret;
    size_t objects =
        randomize_density_ ? (1 << absl::Uniform<size_t>(gen_, 0, 8)) : 1;
    AccessDensityPrediction density =
        randomize_density_
            ? (absl::Bernoulli(gen_, 0.5) ? AccessDensityPrediction::kSparse
                                          : AccessDensityPrediction::kDense)
            : AccessDensityPrediction::kSparse;

    SpanAllocInfo info = {.objects_per_span = objects, .density = density};
    Length alloc_len =
        (density == AccessDensityPrediction::kDense) ? Length(1) : n;
    Length total_len(0);
    while (total_len < n) {
      ret.push_back(AllocateRaw(alloc_len, info, donated));
      ret.back().n = alloc_len;
      Mark(ret.back());
      CheckStats();
      total_len += alloc_len;
    }
    return ret;
  }

  PAlloc Allocate(Length n, bool donated = false) {
    TC_CHECK_LE(n, kPagesPerHugePage);
    PAlloc ret;
    size_t objects =
        randomize_density_ ? (1 << absl::Uniform<size_t>(gen_, 0, 8)) : 1;

    AccessDensityPrediction density =
        randomize_density_
            ? (absl::Bernoulli(gen_, 0.5) ? AccessDensityPrediction::kSparse
                                          : AccessDensityPrediction::kDense)
            : AccessDensityPrediction::kSparse;
    SpanAllocInfo info = {.objects_per_span = objects, .density = density};
    ret = AllocateRaw(n, info, donated);
    ret.n = n;
    Mark(ret);
    CheckStats();
    return ret;
  }

  bool AllReleased(const std::vector<PAlloc>& pv) const {
    for (const auto& p : pv) {
      if (!p.pt->released()) return false;
    }
    return true;
  }

  // Returns true iff the filler returned an empty hugepage
  bool Delete(const PAlloc& p) {
    Check(p);
    bool r = DeleteRaw(p);
    CheckStats();
    return r;
  }

  // Return true iff the final Delete() call returns true.
  bool DeleteVector(const std::vector<PAlloc>& pv) {
    bool ret = false;
    for (const auto& p : pv) {
      ret = Delete(p);
    }
    return ret;
  }
  bool DeleteRange(std::vector<PAlloc>::iterator begin,
                   std::vector<PAlloc>::iterator end) {
    bool ret = false;
    for (auto it = begin; it != end; ++it) {
      ret = Delete(*it);
    }
    return ret;
  }

  Length ReleasePages(Length desired, SkipSubreleaseIntervals intervals = {},
                      MinFreePagesToBreak min_free_pages_to_break = {
                          .dense = Length(1), .sparse = Length(1)}) {
    PageHeapSpinLockHolder l;
    return filler_.ReleasePages(desired, intervals,
                                ReleasePartialAllocPages::kDisabled,
                                /*hit_limit=*/false, min_free_pages_to_break,
                                order_by_allocation_time_);
  }

  Length ReleasePartialPages(Length desired,
                             SkipSubreleaseIntervals intervals = {},
                             MinFreePagesToBreak min_free_pages_to_break = {
                                 .dense = Length(1), .sparse = Length(1)}) {
    PageHeapSpinLockHolder l;
    return filler_.ReleasePages(desired, intervals,
                                ReleasePartialAllocPages::kEnabled,
                                /*hit_limit=*/false, min_free_pages_to_break,
                                order_by_allocation_time_);
  }

  Length HardReleasePages(Length desired,
                          MinFreePagesToBreak min_free_pages_to_break = {
                              .dense = Length(1), .sparse = Length(1)}) {
    PageHeapSpinLockHolder l;
    return filler_.ReleasePages(
        desired, SkipSubreleaseIntervals{}, ReleasePartialAllocPages::kDisabled,
        /*hit_limit=*/true, min_free_pages_to_break, order_by_allocation_time_);
  }

  PreserveDonatedOnCollapse preserve_donated_on_collapse_ =
      PreserveDonatedOnCollapse::kDisabled;
  CollapseReleasedHugePages collapse_released_ =
      CollapseReleasedHugePages::kDisabled;
  ReobserveHugepageBacked reobserve_hugepage_backed_ =
      ReobserveHugepageBacked::kEnabled;
  MaxFreePagesToCollapse max_free_pages_to_collapse_;
  SubreleaseOrderByAllocationTime order_by_allocation_time_ =
      SubreleaseOrderByAllocationTime::kDisabled;

  void TreatHugepageTrackers(
      EnableCollapse enable_collapse,
      EnableUnfilteredCollapse enable_unfiltered_collapse,
      PageFlagsBase* pageflags, Residency* residency) {
    // Note that scoped pageheap lock isn't used here. This is because the
    // pageheap lock is manually unlocked before the collapse operation, and the
    // scoped lock doesn't recognize the manual unlock. In tests, collapse
    // allocates, so we use manual lock and unlock here.
    pageheap_lock.lock();
    filler_.TreatHugepageTrackers(
        enable_collapse, enable_unfiltered_collapse,
        preserve_donated_on_collapse_, collapse_released_,
        reobserve_hugepage_backed_, max_free_pages_to_collapse_, pageflags,
        residency);
    pageheap_lock.unlock();
  }

  // Generates an "interesting" pattern of allocations that highlights all the
  // various features of our stats.
  std::vector<PAlloc> GenerateInterestingAllocs();

  // Generates demand patterns then requests for subrelease.
  void GenerateDemandPatternForSubrelease(SpanAllocInfo allocation_info,
                                          absl::Duration a, absl::Duration b,
                                          absl::Duration c,
                                          SkipSubreleaseIntervals intervals,
                                          bool expected_subrelease,
                                          bool release_partial);
  // Tests the correctness of skip subrelease (including statistic reporting).
  void SkipSubreleaseTest(AccessDensityPrediction density,
                          bool release_partial);
  // Tests fragmentation
  void FragmentationTest();

  // Calls filler_.TryGet and returns the result as a PAlloc (with pt == nullptr
  // on miss) so callers can pass successful allocations directly to DeleteRaw.
  [[nodiscard]] PAlloc TryGetRaw(
      Length n, SpanAllocInfo span_alloc_info, PreferBackedPages prefer_backed,
      PreferReleasedOverDonated prefer_released_over_donated) {
    PageHeapSpinLockHolder l;
    auto res = filler_.TryGet(n, span_alloc_info, prefer_backed,
                              prefer_released_over_donated);
    PAlloc ret{
        .pt = res.pt,
        .p = res.page,
        .n = n,
        .mark = 0,
        .span_alloc_info = span_alloc_info,
        .from_released = res.from_released,
    };
    if (ret.pt != nullptr) {
      ret.mark = ++next_mark_;
      total_allocated_ += n;
    }
    return ret;
  }

  // Returns true iff the filler returned an empty hugepage.
  bool DeleteRaw(const PAlloc& p) {
    PageTracker* pt;
    {
      PageHeapSpinLockHolder l;
      pt = filler_.Put(p.pt, Range(p.p, p.n), p.span_alloc_info);
    }
    total_allocated_ -= p.n;
    if (pt != nullptr) {
      EXPECT_EQ(pt->longest_free_range(), kPagesPerHugePage);
      EXPECT_TRUE(pt->empty());
      --hp_contained_;
      delete pt;
      return true;
    }

    return false;
  }

 private:
  PAlloc AllocateRaw(Length n, SpanAllocInfo span_alloc_info, bool donated) {
    EXPECT_LT(n, kPagesPerHugePage);
    // Densely-accessed spans are not allocated from donated hugepages.  So
    // assert that we do not test such a situation.
    EXPECT_TRUE(!donated ||
                span_alloc_info.density == AccessDensityPrediction::kSparse);
    PAlloc ret;
    ret.n = n;
    ret.pt = nullptr;
    ret.mark = ++next_mark_;
    ret.span_alloc_info = span_alloc_info;
    if (!donated) {  // Donated means always create a new hugepage
      PageHeapSpinLockHolder l;
      auto [pt, page, from_released] =
          filler_.TryGet(n, span_alloc_info, PreferBackedPages::kDisabled,
                         PreferReleasedOverDonated::kDisabled);
      ret.pt = pt;
      ret.p = page;
      ret.from_released = from_released;
    }
    if (ret.pt == nullptr) {
      ret.pt = new PageTracker(GetBacking(), donated, clock_);
      {
        PageHeapSpinLockHolder l;
        ret.p =
            ret.pt->Get(n, span_alloc_info, PreferBackedPages::kDisabled).page;
      }
      filler_.Contribute(ret.pt, donated, span_alloc_info);
      ++hp_contained_;
    }

    total_allocated_ += n;
    return ret;
  }

 protected:
  struct ExpectedTrackerReleaseState {
    Length released_pages;
    bool unbroken = false;
    Length unmapped_pages;
    Length used_pages_in_partial_released;
    HugeLength n_partial_released;
  };

  void MarkUnbackedInResidency(const PAlloc& alloc, FakePageFlags& pageflags,
                               FakeResidency& residency,
                               bool mark_swapped = false) {
    const HugePage hp = HugePageContaining(alloc.p);
    pageflags.MarkHugePageBacked(hp.start_addr(),
                                 /*is_hugepage_backed=*/false);
    const size_t scale = std::max<size_t>(
        1, (kHugePageSize / GetPageSize()) / kPagesPerHugePage.raw_num());
    Bitmap<kMaxResidencyBits> unbacked, swapped;
    unbacked.SetRange((alloc.p - hp.first_page()).raw_num() * scale,
                      alloc.n.raw_num() * scale);
    if (mark_swapped) {
      swapped.SetBit(0);
    }
    residency.SetUnbackedAndSwappedBitmaps(hp.start_addr(), unbacked, swapped);
    pageflags.SetStaleBitmap(hp.start_addr(), {});
  }

  void MarkHugePageBackedInResidency(const PageTracker& pt,
                                     FakePageFlags& pageflags,
                                     FakeResidency& residency) {
    void* addr = pt.location().start_addr();
    Bitmap<kMaxResidencyBits> unbacked, swapped;
    residency.SetUnbackedAndSwappedBitmaps(addr, unbacked, swapped);
    pageflags.SetStaleBitmap(addr, {});
    pageflags.MarkHugePageBacked(addr, /*is_hugepage_backed=*/true);
  }

  void MarkNonHugePageBackedInResidency(const PageTracker& pt,
                                        FakePageFlags& pageflags,
                                        FakeResidency& residency,
                                        size_t unbacked_bits) {
    void* addr = pt.location().start_addr();
    Bitmap<kMaxResidencyBits> unbacked;
    if (unbacked_bits > 0) unbacked.SetRange(/*index=*/0, unbacked_bits);
    residency.SetUnbackedAndSwappedBitmaps(addr, unbacked, {});
    pageflags.SetStaleBitmap(addr, {});
    pageflags.MarkHugePageBacked(addr, /*is_hugepage_backed=*/false);
  }

  PageTracker::HugePageResidencyState GetResidencyState(const PageTracker* pt) {
    PageHeapSpinLockHolder l;
    return pt->GetHugePageResidencyState();
  }

  void ExpectTrackerReleaseState(
      const PageTracker* pt,
      const ExpectedTrackerReleaseState& expected) const {
    EXPECT_EQ(pt->released(), expected.released_pages > Length(0));
    EXPECT_EQ(pt->released_pages(), expected.released_pages);
    EXPECT_EQ(pt->unbroken(), expected.unbroken);
    EXPECT_EQ(filler_.unmapped_pages(), expected.unmapped_pages);
    EXPECT_EQ(filler_.used_pages_in_partial_released(),
              expected.used_pages_in_partial_released);
    EXPECT_EQ(
        filler_.GetStats()
            .n_partial_released[AccessDensityPrediction::kPredictionCounts],
        expected.n_partial_released);
  }

 private:
  static int64_t clock_;
};

int64_t FillerTest::clock_{1234};

class FillerTestWithSubreleaseUnbacked : public FillerTest {
 public:
  FillerTestWithSubreleaseUnbacked()
      : FillerTest(SubreleaseUnbackedMode::kEnabled) {}
};

// TODO(b/73749855): Reduce the count of clock_.now() and clock_.freq() calls.
TEST_F(FillerTest, ClockCalls) {
  SpanAllocInfo info = {.objects_per_span = 1,
                        .density = AccessDensityPrediction::kSparse};

  // 1. TryGet on empty filler (miss).
  FakeClock::ResetCalls();
  {
    PageHeapSpinLockHolder l;
    auto res = filler_.TryGet(Length(1), info, PreferBackedPages::kDisabled,
                              PreferReleasedOverDonated::kDisabled);
    EXPECT_EQ(res.pt, nullptr);
  }
  EXPECT_EQ(FakeClock::now_calls(), 0);
  EXPECT_EQ(FakeClock::freq_calls(), 0);

  // TreatHugepageTrackers on empty filler (0 eligible trackers) returns early
  // without dropping pageheap_lock, opening procfs files, or querying
  // clock_.freq() for collapse latency thresholds.
  FakeClock::ResetCalls();
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled,
                        /*pageflags=*/nullptr,
                        /*residency=*/nullptr);
  EXPECT_EQ(FakeClock::now_calls(), 2);
#ifdef TCMALLOC_INTERNAL_LEGACY_LOCKING2
  EXPECT_EQ(FakeClock::freq_calls(), 3);
#else
  EXPECT_EQ(FakeClock::freq_calls(), 2);
#endif

  auto* pt = new PageTracker(GetBacking(), /*was_donated=*/false, 0);
  PageId page1;
  {
    PageHeapSpinLockHolder l;
    page1 = pt->Get(Length(1), info, PreferBackedPages::kDisabled).page;
    filler_.Contribute(pt, /*donated=*/false, info);
  }

  // 2. TryGet on available hugepage (hit).
  // TODO(b/73749855): Reduce the number of clock calls.
  FakeClock::ResetCalls();
  PageTracker* alloc_pt;
  PageId page2;
  {
    PageHeapSpinLockHolder l;
    auto res = filler_.TryGet(Length(1), info, PreferBackedPages::kDisabled,
                              PreferReleasedOverDonated::kDisabled);
    alloc_pt = res.pt;
    page2 = res.page;
  }
  EXPECT_EQ(alloc_pt, pt);
  EXPECT_EQ(FakeClock::now_calls(), 1);
  EXPECT_EQ(FakeClock::freq_calls(), 0);

  // 3. Put (partially freed hugepage).
  // TODO(b/73749855): Reduce the number of clock calls.
  FakeClock::ResetCalls();
  PageTracker* put_res1;
  {
    PageHeapSpinLockHolder l;
    put_res1 = filler_.Put(alloc_pt, Range(page2, Length(1)), info);
  }
  EXPECT_EQ(put_res1, nullptr);
  EXPECT_EQ(FakeClock::now_calls(), 1);
  EXPECT_EQ(FakeClock::freq_calls(), 0);

  // 4. Put (fully freed hugepage).
  // TODO(b/73749855): Reduce the number of clock calls.
  FakeClock::ResetCalls();
  PageTracker* put_res2;
  {
    PageHeapSpinLockHolder l;
    put_res2 = filler_.Put(pt, Range(page1, Length(1)), info);
  }
  EXPECT_EQ(put_res2, pt);
  EXPECT_EQ(FakeClock::now_calls(), 1);
  EXPECT_EQ(FakeClock::freq_calls(), 0);

  // 5. Contribute and wait for pt to be sampled.
  while (true) {
    PageHeapSpinLockHolder l;
    page1 = pt->Get(Length(1), info, PreferBackedPages::kDisabled).page;
    filler_.Contribute(pt, /*donated=*/false, info);
    if (pt->GetTagState().sampled_for_tagging) {
      break;
    }
    EXPECT_EQ(filler_.Put(pt, Range(page1, Length(1)), info), pt);
  }

  FakeClock::ResetCalls();

  {
    PageHeapSpinLockHolder l;
    auto res = filler_.TryGet(Length(1), info, PreferBackedPages::kDisabled,
                              PreferReleasedOverDonated::kDisabled);
    alloc_pt = res.pt;
    page2 = res.page;
  }

  EXPECT_EQ(alloc_pt, pt);
  EXPECT_EQ(FakeClock::now_calls(), 1);
  EXPECT_EQ(FakeClock::freq_calls(), 0);

  FakeClock::ResetCalls();

  {
    PageHeapSpinLockHolder l;
    put_res1 = filler_.Put(alloc_pt, Range(page2, Length(1)), info);
    put_res2 = filler_.Put(pt, Range(page1, Length(1)), info);
  }

  EXPECT_EQ(put_res1, nullptr);
  EXPECT_EQ(put_res2, pt);
  EXPECT_EQ(FakeClock::now_calls(), 2);
  EXPECT_EQ(FakeClock::freq_calls(), 0);

  delete pt;
}

TEST_F(FillerTest, RecordLifetimeEdgeCases) {
  SpanAllocInfo info = {1, AccessDensityPrediction::kSparse};
  FakeClock::Advance(absl::Seconds(10));

  auto run_release_with_advance = [&](absl::Duration delta) {
    PageTracker pt(GetBacking(), /*was_donated=*/false, FakeClock::now());
    PageId page;
    {
      PageHeapSpinLockHolder l;
      page = pt.Get(Length(1), info, PreferBackedPages::kDisabled).page;
      filler_.Contribute(&pt, /*donated=*/false, info);
    }
    FakeClock::Advance(delta);
    PageTracker* res;
    {
      PageHeapSpinLockHolder l;
      res = filler_.Put(&pt, Range(page, Length(1)), info);
    }
    EXPECT_EQ(res, &pt);
  };

  // 1. Clock regression (negative elapsed cycles -> bucket 0: < 0 ms <= 1).
  run_release_with_advance(-absl::Milliseconds(500));

  // 2. Exact bucket boundary (10 ms -> bucket 2: < 10 ms <= 1).
  run_release_with_advance(absl::Milliseconds(10));

  // 3. Large elapsed duration (2000 s = 2,000,000 ms -> top bucket: < 1000000
  // ms <= 1).
  run_release_with_advance(absl::Seconds(2000));

  FakePageFlags pageflags;
  std::string buffer = PrintToString(1024 * 1024, [&](Printer& printer) {
    PageHeapSpinLockHolder l;
    filler_.Print(printer, /*everything=*/true, pageflags);
  });
  EXPECT_THAT(buffer, testing::HasSubstr(R"(
HugePageFiller: # of sparsely-accessed hps with completed lifetime a <= # hps < b
HugePageFiller: <   0 ms <=      1 <   1 ms <=      0 <  10 ms <=      1 < 100 ms <=      0 < 1000 ms <=      0 < 10000 ms <=      0
HugePageFiller: < 100000 ms <=      0 < 1000000 ms <=      1
)"));

  // 4. Extreme elapsed * ms_per_cycle_ exceeding INT64_MAX -> clamps to
  // top bucket bound without UBSan float-cast overflow.
  HugePageFiller<PageTracker> low_freq_filler(
      Clock{.now = []() -> int64_t {
              return std::numeric_limits<int64_t>::max();
            },
            .freq = []() -> double { return 100.0; }},
      MemoryTag::kNormal, blocking_unback_without_lock_, collapse_,
      set_anon_vma_name_, mode_);
  PageTracker pt_overflow(GetBacking(), /*was_donated=*/false, 0);
  PageId page_overflow;
  {
    PageHeapSpinLockHolder l;
    page_overflow =
        pt_overflow.Get(Length(1), info, PreferBackedPages::kDisabled).page;
    low_freq_filler.Contribute(&pt_overflow, /*donated=*/false, info);
  }
  PageTracker* res_overflow;
  {
    PageHeapSpinLockHolder l;
    res_overflow = low_freq_filler.Put(&pt_overflow,
                                       Range(page_overflow, Length(1)), info);
  }
  EXPECT_EQ(res_overflow, &pt_overflow);
}

TEST_F(FillerTest, Density) {
  absl::BitGen rng;
  // Start with a really annoying setup: some hugepages half empty (randomly)
  std::vector<PAlloc> allocs;
  std::vector<PAlloc> doomed_allocs;
  static const HugeLength kNumHugePages = NHugePages(64);
  for (auto i = Length(0); i < kNumHugePages.in_pages(); ++i) {
    ASSERT_EQ(filler_.pages_allocated(), i);
    PAlloc p = Allocate(Length(1));
    if (absl::Bernoulli(rng, 1.0 / 2)) {
      allocs.push_back(p);
    } else {
      doomed_allocs.push_back(p);
    }
  }
  for (auto d : doomed_allocs) {
    Delete(d);
  }
  EXPECT_LE(filler_.size(), kNumHugePages + NHugePages(1));
  EXPECT_GE(filler_.size(), kNumHugePages);
  // We want a good chance of touching ~every allocation.
  size_t n = allocs.size();
  // Now, randomly add and delete to the allocations.
  // We should converge to full and empty pages.
  for (int j = 0; j < 6; j++) {
    absl::c_shuffle(allocs, rng);

    for (int i = 0; i < n; ++i) {
      Delete(allocs[i]);
      allocs[i] = Allocate(Length(1));
      ASSERT_EQ(filler_.pages_allocated(), Length(n));
    }
  }

  EXPECT_GE(NHugePages(allocs.size() / kPagesPerHugePage.raw_num() + 3),
            filler_.size());

  // clean up, check for failures
  for (auto a : allocs) {
    Delete(a);
    ASSERT_EQ(filler_.pages_allocated(), Length(--n));
  }
}

TEST_F(FillerTest, ReleaseStaleFree) {
  // Disable randomization for predictable layout
  randomize_density_ = false;

  static const Length kAllocSize = kPagesPerHugePage / 4;
  SpanAllocInfo info = {1, AccessDensityPrediction::kSparse};

  PAlloc a1 = AllocateWithSpanAllocInfo(kAllocSize, info);
  PAlloc a2 = AllocateWithSpanAllocInfo(kAllocSize, info);
  PAlloc a3 = AllocateWithSpanAllocInfo(kAllocSize, info);
  PAlloc a4 = AllocateWithSpanAllocInfo(kAllocSize, info);

  ASSERT_EQ(a1.pt, a2.pt);
  ASSERT_EQ(a1.pt, a3.pt);
  ASSERT_EQ(a1.pt, a4.pt);

  // Assert locations to ensure layout assumptions hold
  ASSERT_EQ(a1.p - a1.pt->location().first_page(), Length(0));

  Delete(a1);  // Free a1

  Bitmap<kMaxResidencyBits> empty_bitmap;

  FakePageFlags pageflags;
  pageflags.SetStaleBitmap(a1.pt->location().start_addr(), empty_bitmap);
  pageflags.MarkHugePageBacked(a1.pt->location().start_addr(), false);

  FakeResidency residency;
  residency.SetUnbackedAndSwappedBitmaps(a1.pt->location().start_addr(),
                                         empty_bitmap, empty_bitmap);

  // 1. Initially stale is empty, so nothing should be released.
  TreatHugepageTrackers(EnableCollapse::kDisabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);

  HugePageTreatmentStats stats_after = GetHugePageTreatmentStats();
  EXPECT_EQ(stats_after.treated_pages_stale_subreleased, Length(0));

  // Advance clock to bypass the record interval.
  FakeClock::Advance(kRecordInterval + absl::Minutes(1));

  // 2. Manually set some of the stale bits that are not part of a1 to true.
  // These don't overlap with the pages freed from a1, but we'll still release
  // all free pages because any page is stale..  ResidencyBitmap stale;
  ResidencyBitmap stale;
  stale.SetRange(128, 4);
  pageflags.SetStaleBitmap(a1.pt->location().start_addr(), stale);

  TreatHugepageTrackers(EnableCollapse::kDisabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);

  stats_after = GetHugePageTreatmentStats();
  // Expect that 64 pages are subreleased, corresponding to all of the pages in
  // a1.
  EXPECT_EQ(stats_after.treated_pages_stale_subreleased, Length(64));

  std::string buffer = PrintToString(1024 * 1024, [&](Printer& printer) {
    PageHeapSpinLockHolder l;
    filler_.Print(printer, true, pageflags);
  });
  EXPECT_THAT(buffer,
              testing::HasSubstr("HugePageFiller: In the previous treatment "
                                 "interval, subreleased 64 stale pages."));

  FakeClock::Advance(kRecordInterval + absl::Minutes(1));

  // 3. Delete a2 and a3. We should subrelease all pages from these two
  // trackers. Stats are non-cumulative, so we're expecting only to count
  // a2+a3=128 pages.
  Delete(a2);
  Delete(a3);
  TreatHugepageTrackers(EnableCollapse::kDisabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);

  stats_after = GetHugePageTreatmentStats();
  // Expect that 128 pages are subreleased, corresponding to all of the pages in
  // a2 AND a3.
  EXPECT_EQ(stats_after.treated_pages_stale_subreleased, Length(128));

  buffer = PrintToString(1024 * 1024, [&](Printer& printer) {
    PageHeapSpinLockHolder l;
    filler_.Print(printer, true, pageflags);
  });
  EXPECT_THAT(buffer,
              testing::HasSubstr("HugePageFiller: In the previous treatment "
                                 "interval, subreleased 128 stale pages."));

  // 4. Without advancing the clock, no trackers are eligible; per-pass stale
  // subrelease stats should reset to 0 on an empty pass.
  TreatHugepageTrackers(EnableCollapse::kDisabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  stats_after = GetHugePageTreatmentStats();
  EXPECT_EQ(stats_after.treated_pages_stale_subreleased, Length(0));

  // Clean up
  Delete(a4);
}

TEST_F(FillerTest, ReleaseFreePagesWhenAnyPageIsSwappedRespectsClock) {
  const Length kAlloc = kPagesPerHugePage;
  std::vector<PAlloc> p1 = AllocateVector(kAlloc - Length(1));
  ASSERT_TRUE(!p1.empty());

  FakePageFlags pageflags;
  FakeResidency residency;
  for (const auto& pa : p1) {
    pageflags.MarkHugePageBacked(pa.p.start_addr(),
                                 /*is_hugepage_backed=*/false);
    EXPECT_FALSE(pageflags.IsHugepageBacked(pa.p.start_addr()).value());

    Bitmap<kMaxResidencyBits> unbacked, swapped;
    residency.SetUnbackedAndSwappedBitmaps(pa.p.start_addr(), unbacked,
                                           swapped);
    pageflags.SetStaleBitmap(pa.p.start_addr(), {});
  }
  // No pages should be released because there aren't any swapped pages.
  ASSERT_EQ(filler_.size(), NHugePages(1));
  TreatHugepageTrackers(EnableCollapse::kDisabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  EXPECT_EQ(filler_.subrelease_stats().total_pages_subreleased, Length(0));
  EXPECT_EQ(GetHugePageTreatmentStats().treated_pages_subreleased, Length(0));

  for (const auto& pa : p1) {
    pageflags.MarkHugePageBacked(pa.p.start_addr(),
                                 /*is_hugepage_backed=*/false);
    EXPECT_FALSE(pageflags.IsHugepageBacked(pa.p.start_addr()).value());

    Bitmap<kMaxResidencyBits> unbacked, swapped;
    swapped.SetRange(/*index=*/0, /*n=*/512);
    residency.SetUnbackedAndSwappedBitmaps(pa.p.start_addr(), unbacked,
                                           swapped);
    pageflags.SetStaleBitmap(pa.p.start_addr(), {});
  }
  // Though there is now any swapped page and some free/unreleased pages, we
  // haven't advanced the clock, so no pages should be released.
  TreatHugepageTrackers(EnableCollapse::kDisabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  EXPECT_EQ(filler_.subrelease_stats().total_pages_subreleased, Length(0));
  EXPECT_EQ(GetHugePageTreatmentStats().treated_pages_subreleased, Length(0));

  // Advance the clock and try again, the last page is free, so it
  // should be released.
  FakeClock::Advance(absl::Minutes(100));
  TreatHugepageTrackers(EnableCollapse::kDisabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  EXPECT_EQ(filler_.subrelease_stats().total_pages_subreleased, Length(1));
  EXPECT_EQ(GetHugePageTreatmentStats().treated_pages_subreleased, Length(1));
  DeleteVector(p1);
}

// Checks that the filler prefers to collapse dense hugepages before sparse
// hugepages.
TEST_F(FillerTest, CollapseDenseBeforeSparse) {
  const Length kAlloc = kPagesPerHugePage - Length(1);
  constexpr int kNumAllocs = 64;
  using AllocChunk = std::vector<PAlloc>;
  std::vector<AllocChunk> dense_allocs(kNumAllocs);
  std::vector<AllocChunk> sparse_allocs(kNumAllocs);
  FakePageFlags pageflags;
  FakeResidency residency;
  for (auto density :
       {AccessDensityPrediction::kDense, AccessDensityPrediction::kSparse}) {
    for (int i = 0; i < kNumAllocs; ++i) {
      SpanAllocInfo info;
      info.objects_per_span = 1;
      info.density = density;
      AllocChunk alloc = AllocateVectorWithSpanAllocInfo(kAlloc, info);
      if (density == AccessDensityPrediction::kDense) {
        dense_allocs[i] = alloc;
      } else {
        sparse_allocs[i] = alloc;
      }

      // Mark all the pages eligible for collapse.
      for (const auto& pa : alloc) {
        pageflags.MarkHugePageBacked(pa.p.start_addr(),
                                     /*is_hugepage_backed=*/false);
        EXPECT_FALSE(pageflags.IsHugepageBacked(pa.p.start_addr()).value());
        Bitmap<kMaxResidencyBits> unbacked, swapped;
        unbacked.SetRange(/*index=*/0, /*n=*/1);
        swapped.SetRange(/*index=*/0, /*n=*/1);
        residency.SetUnbackedAndSwappedBitmaps(pa.p.start_addr(), unbacked,
                                               swapped);
        pageflags.SetStaleBitmap(pa.p.start_addr(), {});
      }
    }
  }
  ASSERT_EQ(filler_.size(), NHugePages(kNumAllocs * 2));
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);

  for (int i = 0; i < kNumAllocs; ++i) {
    for (const auto& pa : dense_allocs[i]) {
      EXPECT_TRUE(collapse_.TriedCollapse(pa.p.start_addr()));
      EXPECT_EQ(collapse_.TimesCollapsed(pa.p.start_addr()), 1);
    }
    for (const auto& pa : sparse_allocs[i]) {
      EXPECT_FALSE(collapse_.TriedCollapse(pa.p.start_addr()));
    }
  }

  for (int i = 0; i < kNumAllocs; ++i) {
    DeleteVector(dense_allocs[i]);
    DeleteVector(sparse_allocs[i]);
  }
}

// Checks that the filler orders collapse operations per the number of
// objects allocated on those hugepages.
TEST_F(FillerTest, CollapseOrderNObjects) {
  const Length kAlloc = kPagesPerHugePage - Length(1);
  constexpr int kNumAllocs = 64;
  using AllocChunk = std::vector<PAlloc>;
  std::vector<AllocChunk> one_object_allocs(kNumAllocs);
  std::vector<AllocChunk> multi_object_allocs(kNumAllocs);
  FakePageFlags pageflags;
  FakeResidency residency;
  for (int objects : {1, 16}) {
    for (int i = 0; i < kNumAllocs; ++i) {
      SpanAllocInfo info;
      info.objects_per_span = objects;
      info.density = AccessDensityPrediction::kSparse;
      AllocChunk alloc = AllocateVectorWithSpanAllocInfo(kAlloc, info);
      if (objects == 1) {
        one_object_allocs[i] = alloc;
      } else {
        multi_object_allocs[i] = alloc;
      }

      // Mark all the pages eligible for collapse.
      for (const auto& pa : alloc) {
        pageflags.MarkHugePageBacked(pa.p.start_addr(),
                                     /*is_hugepage_backed=*/false);
        EXPECT_FALSE(pageflags.IsHugepageBacked(pa.p.start_addr()).value());
        Bitmap<kMaxResidencyBits> unbacked, swapped;
        unbacked.SetRange(/*index=*/0, /*n=*/1);
        swapped.SetRange(/*index=*/0, /*n=*/1);
        residency.SetUnbackedAndSwappedBitmaps(pa.p.start_addr(), unbacked,
                                               swapped);
        pageflags.SetStaleBitmap(pa.p.start_addr(), {});
      }
    }
  }
  ASSERT_EQ(filler_.size(), NHugePages(kNumAllocs * 2));
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);

  for (int i = 0; i < kNumAllocs; ++i) {
    for (const auto& pa : multi_object_allocs[i]) {
      EXPECT_TRUE(collapse_.TriedCollapse(pa.p.start_addr()));
      EXPECT_EQ(collapse_.TimesCollapsed(pa.p.start_addr()), 1);
    }
    for (const auto& pa : one_object_allocs[i]) {
      EXPECT_FALSE(collapse_.TriedCollapse(pa.p.start_addr()));
    }
  }

  for (int i = 0; i < kNumAllocs; ++i) {
    DeleteVector(multi_object_allocs[i]);
    DeleteVector(one_object_allocs[i]);
  }
}
// Checks that we release pages that are free when any page is swapped.
// Also checks that we don't release pages that were previously released.
// The second native page is swapped. The last two pages are free.
TEST_F(FillerTest, ReleaseFreePagesWhenAnyPageIsSwapped) {
  const Length kAlloc = kPagesPerHugePage;
  std::vector<PAlloc> p1 = AllocateVector(kAlloc - Length(2));
  ASSERT_TRUE(!p1.empty());

  FakePageFlags pageflags;
  FakeResidency residency;
  for (const auto& pa : p1) {
    pageflags.MarkHugePageBacked(pa.p.start_addr(),
                                 /*is_hugepage_backed=*/false);
    EXPECT_FALSE(pageflags.IsHugepageBacked(pa.p.start_addr()).value());

    Bitmap<kMaxResidencyBits> unbacked, swapped;
    swapped.SetRange(/*index=*/1, /*n=*/1);
    residency.SetUnbackedAndSwappedBitmaps(pa.p.start_addr(), unbacked,
                                           swapped);
    pageflags.SetStaleBitmap(pa.p.start_addr(), {});
  }

  ASSERT_EQ(filler_.size(), NHugePages(1));
  TreatHugepageTrackers(EnableCollapse::kDisabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  // We expect to release the two free pages, since the second native page is
  // swapped. We expect to log this correctly.
  EXPECT_EQ(filler_.subrelease_stats().total_pages_subreleased, Length(2));
  EXPECT_EQ(GetHugePageTreatmentStats().treated_pages_subreleased, Length(2));
  std::string buffer = PrintToString(1024 * 1024, [&](Printer& printer) {
    PageHeapSpinLockHolder l;
    filler_.Print(printer, true, pageflags);
  });
  EXPECT_THAT(buffer,
              testing::HasSubstr("HugePageFiller: In the previous treatment "
                                 "interval, subreleased 2 pages."));

  // Check that pages are not released again. We have to advance the clock.
  FakeClock::Advance(absl::Minutes(100));
  TreatHugepageTrackers(EnableCollapse::kDisabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  EXPECT_EQ(filler_.subrelease_stats().total_pages_subreleased, Length(2));
  EXPECT_EQ(GetHugePageTreatmentStats().treated_pages_subreleased, Length(0));

  // Draining unmapping_unaccounted_ via ReleasePages and resetting stats via
  // TryGet/Put must not double-count the 2 pages subreleased by
  // HandleReleaseFree.
  EXPECT_EQ(ReleasePages(Length(2)), Length(2));
  PAlloc tmp = Allocate(Length(1));
  EXPECT_EQ(filler_.subrelease_stats().total_pages_subreleased, Length(2));
  Delete(tmp);

  DeleteVector(p1);
}

// Checks that we don't release pages when there aren't any pages that are
// swapped.
TEST_F(FillerTest, ReleaseNoFreePages) {
  const Length kAlloc = kPagesPerHugePage / 2;
  // 2 TCMalloc pages are free.
  std::vector<PAlloc> p1 = AllocateVector(kAlloc - Length(2));
  ASSERT_TRUE(!p1.empty());

  FakePageFlags pageflags;
  FakeResidency residency;
  for (const auto& pa : p1) {
    pageflags.MarkHugePageBacked(pa.p.start_addr(),
                                 /*is_hugepage_backed=*/false);
    EXPECT_FALSE(pageflags.IsHugepageBacked(pa.p.start_addr()).value());

    // No pages are swapped.
    Bitmap<kMaxResidencyBits> unbacked, swapped;
    residency.SetUnbackedAndSwappedBitmaps(pa.p.start_addr(), unbacked,
                                           swapped);
    pageflags.SetStaleBitmap(pa.p.start_addr(), {});
  }

  ASSERT_EQ(filler_.size(), NHugePages(1));
  TreatHugepageTrackers(EnableCollapse::kDisabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);

  SubreleaseStats subrelease_stats = filler_.subrelease_stats();
  EXPECT_EQ(subrelease_stats.total_pages_subreleased, Length(0));
  EXPECT_EQ(GetHugePageTreatmentStats().treated_pages_subreleased, Length(0));
  DeleteVector(p1);
}

// Given two hugepages with free pages, checks that an alloc comes from the
// intact hugepage instead of the one from which we subreleased EVEN IF it has a
// more suitable LFR.
TEST_F(FillerTest, CheckAllocationsComeFromIntactHugepage) {
  // Fill up the first hugepage with elements from p1 and p2. Fill up almost the
  // entire second hugepage with elements from p3. Delete p2 so that both
  // hugepages have 2 free pages.
  std::vector<PAlloc> p1 = AllocateVector(kPagesPerHugePage - Length(2));
  std::vector<PAlloc> p2 =
      AllocateVectorWithSpanAllocInfo(Length(2), p1.back().span_alloc_info);
  std::vector<PAlloc> p3 = AllocateVectorWithSpanAllocInfo(
      kPagesPerHugePage - Length(3), p1.back().span_alloc_info);
  DeleteVector(p2);

  FakePageFlags pageflags;
  FakeResidency residency;
  for (const auto& pa : p1) {
    pageflags.MarkHugePageBacked(pa.p.start_addr(),
                                 /*is_hugepage_backed=*/false);
    EXPECT_FALSE(pageflags.IsHugepageBacked(pa.p.start_addr()).value());
    Bitmap<kMaxResidencyBits> unbacked, swapped;
    swapped.SetRange(/*index=*/0, /*n=*/5);
    residency.SetUnbackedAndSwappedBitmaps(pa.p.start_addr(), unbacked,
                                           swapped);
    pageflags.SetStaleBitmap(pa.p.start_addr(), {});
  }

  for (const auto& pa : p3) {
    pageflags.MarkHugePageBacked(pa.p.start_addr(),
                                 /*is_hugepage_backed=*/false);
    EXPECT_FALSE(pageflags.IsHugepageBacked(pa.p.start_addr()).value());
    // No pages are swapped.
    Bitmap<kMaxResidencyBits> unbacked, swapped;
    residency.SetUnbackedAndSwappedBitmaps(pa.p.start_addr(), unbacked,
                                           swapped);
    pageflags.SetStaleBitmap(pa.p.start_addr(), {});
  }

  // We have two hugepages with free pages. Since the first hugepage has
  // at least one swapped page, we subrelease from that.
  ASSERT_EQ(filler_.size(), NHugePages(2));
  TreatHugepageTrackers(EnableCollapse::kDisabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);

  // There should be two pages released, from p1's hugepage.
  EXPECT_EQ(filler_.subrelease_stats().total_pages_subreleased, Length(2));
  EXPECT_EQ(GetHugePageTreatmentStats().treated_pages_subreleased, Length(2));
  // We make an allocation. We expect it to come from the same hugepage as
  // the elements of p3, since this hugepage has not been subreleased from,
  // while the hugepage containing elements form p1 has been subreleased from.
  // This is the case even though the first hugepage has a more suitable LFR (2
  // vs 3) for an allocation of 1 page.
  PAlloc p = AllocateWithSpanAllocInfo(Length(1), p3.back().span_alloc_info);
  EXPECT_EQ(p.pt->location().start_addr(),
            p3.back().pt->location().start_addr());

  Delete(p);
  DeleteVector(p1);
  DeleteVector(p3);
}

// A tracker emptied while an operation that dropped pageheap_lock still holds
// a pointer to it is parked, and FetchFullyFreedTracker returns it only once
// every pin is cleared, regardless of its position among the parked trackers.
TEST_F(FillerTest, FetchFullyFreedTrackerSkipsPinned) {
  randomize_density_ = false;
  PAlloc p1 = Allocate(Length(2));
  PAlloc p2 = Allocate(kPagesPerHugePage - Length(1));
  ASSERT_NE(p1.pt, p2.pt);
  PageTracker* pt1 = p1.pt;
  PageTracker* pt2 = p2.pt;
  pt1->SetDontFreeTracker(HugePageTreatmentType::kSampled);
  pt1->SetDontFreeTracker(HugePageTreatmentType::kCollapse);
  pt2->SetDontFreeTracker(HugePageTreatmentType::kCollapse);
  // Parked rather than returned: pt2, freed last, heads the parked list.
  EXPECT_FALSE(DeleteRaw(p1));
  EXPECT_FALSE(DeleteRaw(p2));

  auto fetch = [&]() {
    PageHeapSpinLockHolder l;
    return filler_.FetchFullyFreedTracker();
  };
  EXPECT_EQ(fetch(), nullptr);
  pt1->ClearDontFreeTracker(HugePageTreatmentType::kSampled);
  EXPECT_EQ(fetch(), nullptr);
  pt1->ClearDontFreeTracker(HugePageTreatmentType::kCollapse);
  EXPECT_EQ(fetch(), pt1);
  EXPECT_EQ(fetch(), nullptr);
  pt2->ClearDontFreeTracker(HugePageTreatmentType::kCollapse);
  EXPECT_EQ(fetch(), pt2);
  EXPECT_EQ(fetch(), nullptr);
  delete pt1;
  delete pt2;
  hp_contained_ -= NHugePages(2);
  EXPECT_EQ(filler_.size(), hp_contained_);
}

// A tracker emptied while pinned is parked rather than returned.  Its
// completed lifetime is recorded when it is parked, and a sampled tracker's
// VMA name is reset when it is fetched, once no pin remains that could name it
// again.
TEST_F(FillerTest, ParkedTrackerRecordsLifetimeAndResetsVmaName) {
  randomize_density_ = false;
  SpanAllocInfo info = {1, AccessDensityPrediction::kSparse};
  PAlloc a = AllocateWithSpanAllocInfo(Length(1), info);
  a.pt->SetTagState({.sampled_for_tagging = true});
  a.pt->SetDontFreeTracker(HugePageTreatmentType::kCollapse);
  FakeClock::Advance(absl::Seconds(101));
  EXPECT_FALSE(DeleteRaw(a));
  EXPECT_EQ(set_anon_vma_name_.TimesCalled(), 0);

  FakePageFlags pageflags;
  std::string buffer = PrintToString(1024 * 1024, [&](Printer& printer) {
    PageHeapSpinLockHolder l;
    filler_.Print(printer, true, pageflags);
  });
  EXPECT_THAT(buffer, testing::HasSubstr(R"(
HugePageFiller: # of sparsely-accessed hps with completed lifetime a <= # hps < b
HugePageFiller: <   0 ms <=      0 <   1 ms <=      0 <  10 ms <=      0 < 100 ms <=      0 < 1000 ms <=      0 < 10000 ms <=      0
HugePageFiller: < 100000 ms <=      1 < 1000000 ms <=      0
)"));

  EXPECT_EQ(DrainFreedTrackers(), 0);
  EXPECT_EQ(set_anon_vma_name_.TimesCalled(), 0);
  a.pt->ClearDontFreeTracker(HugePageTreatmentType::kCollapse);
  EXPECT_EQ(DrainFreedTrackers(), 1);
  EXPECT_EQ(set_anon_vma_name_.TimesCalled(), 1);
}

// A treatment names a sampled tracker with pageheap_lock dropped.  If the
// tracker is emptied and parked meanwhile and another treatment pass runs
// before the name lands, the parked tracker is left alone: the first pass
// still pins it and its name is still in flight.  The name is reset exactly
// once, when the tracker is fetched after the first pass has dropped its pin,
// so the hugepage never leaves the filler carrying a sampled-region name.
TEST_F(FillerTest, ParkedTrackerNameResetOnceAfterConcurrentTreatment) {
  randomize_density_ = false;
  SpanAllocInfo info = {1, AccessDensityPrediction::kSparse};
  PAlloc a = AllocateWithSpanAllocInfo(Length(1), info);
  a.pt->SetTagState({.sampled_for_tagging = true});
  // Older than kRecordInterval: the treatment selects a for naming.
  FakeClock::Advance(absl::Minutes(6));

  FakePageFlags pageflags;
  FakeResidency residency;
  pageflags.MarkHugePageBacked(a.p.start_addr(), /*is_hugepage_backed=*/false);
  pageflags.SetStaleBitmap(a.p.start_addr(), {});
  residency.SetUnbackedAndSwappedBitmaps(a.p.start_addr(), {}, {});

  set_anon_vma_name_.SetIgnoreName(true);
  int namings = 0;
  set_anon_vma_name_.unlocked_hook_ =
      [&](Range r, std::optional<absl::string_view> name) {
        if (!name.has_value()) {
          return;
        }
        ASSERT_EQ(++namings, 1);
        EXPECT_EQ(HugePageContaining(r.p), a.pt->location());
        EXPECT_TRUE(a.pt->DontFreeTracker());
        // Free a's last page: it is parked, still pinned by the first pass.
        // A second pass then runs to completion before the name lands.
        EXPECT_FALSE(DeleteRaw(a));
        TreatHugepageTrackers(EnableCollapse::kDisabled,
                              EnableUnfilteredCollapse::kDisabled, &pageflags,
                              &residency);
      };
  TreatHugepageTrackers(EnableCollapse::kDisabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  set_anon_vma_name_.unlocked_hook_ = nullptr;
  EXPECT_EQ(namings, 1);
  // The second pass left the parked tracker alone: only the first pass's
  // naming reached the callback, and it was not followed by a reset.
  EXPECT_EQ(set_anon_vma_name_.TimesCalled(), 1);
  EXPECT_TRUE(set_anon_vma_name_.LastCallNamed());

  // The first pass has released its pin: fetching a resets the name last.
  EXPECT_EQ(DrainFreedTrackers(), 1);
  EXPECT_EQ(set_anon_vma_name_.TimesCalled(), 2);
  EXPECT_FALSE(set_anon_vma_name_.LastCallNamed());
}

// A hugepage that left the released state (was_released) and is released
// again by a treatment leaves the previously-released count, as it does when
// ReleasePages releases from it.
TEST_F(FillerTest, TreatmentReleaseClearsWasReleased) {
  randomize_density_ = false;
  PAlloc a = Allocate(Length(1));
  EXPECT_EQ(ReleasePages(kPagesPerHugePage), kPagesPerHugePage - Length(1));
  ASSERT_TRUE(a.pt->released());
  EXPECT_FALSE(a.pt->was_released());
  EXPECT_EQ(filler_.previously_released_huge_pages(), NHugePages(0));

  // Reallocating every released page returns the hugepage to the unreleased
  // state and records that it was released before.
  PAlloc b = AllocateWithSpanAllocInfo(kPagesPerHugePage - Length(1),
                                       a.span_alloc_info);
  ASSERT_EQ(b.pt, a.pt);
  ASSERT_FALSE(a.pt->released());
  EXPECT_TRUE(a.pt->was_released());
  EXPECT_EQ(filler_.previously_released_huge_pages(), NHugePages(1));
  Delete(b);

  // The treatment finds a swapped page on the hugepage and releases its free
  // pages.
  FakePageFlags pageflags;
  FakeResidency residency;
  pageflags.MarkHugePageBacked(a.p.start_addr(), /*is_hugepage_backed=*/false);
  Bitmap<kMaxResidencyBits> unbacked, swapped;
  swapped.SetRange(/*index=*/1, /*n=*/1);
  residency.SetUnbackedAndSwappedBitmaps(a.p.start_addr(), unbacked, swapped);
  pageflags.SetStaleBitmap(a.p.start_addr(), {});
  TreatHugepageTrackers(EnableCollapse::kDisabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  EXPECT_EQ(GetHugePageTreatmentStats().treated_pages_subreleased,
            kPagesPerHugePage - Length(1));
  ASSERT_TRUE(a.pt->released());
  EXPECT_FALSE(a.pt->was_released());
  EXPECT_EQ(filler_.previously_released_huge_pages(), NHugePages(0));
  Delete(a);
}

// Parallelizes collapse and background swapped-subrelease operation,
// concurrently with deallocating certain allocations. By deallocating
// concurrently, some trackers end up in fully freed lists. We want to make sure
// that we handle this case correctly.
TEST_F(FillerTest, ParallelCollapseRelease) {
  std::atomic<bool> done(false);

  FakePageFlags pageflags;
  FakeResidency residency;
  SpanAllocInfo info;
  info.objects_per_span = 1;
  info.density = AccessDensityPrediction::kSparse;
  std::vector<PAlloc> allocated;
  const Length kAlloc = kPagesPerHugePage / 2 + Length(1);
  for (int i = 0; i < 1000; ++i) {
    PAlloc p1 = AllocateWithSpanAllocInfo(kAlloc, info);
    allocated.push_back(p1);
    pageflags.MarkHugePageBacked(p1.p.start_addr(),
                                 /*is_hugepage_backed=*/false);
    EXPECT_FALSE(pageflags.IsHugepageBacked(p1.p.start_addr()).value());
    Bitmap<kMaxResidencyBits> unbacked, swapped;
    unbacked.SetRange(/*index=*/0, /*n=*/128);
    swapped.SetRange(/*index=*/128, /*n=*/128);
    residency.SetUnbackedAndSwappedBitmaps(p1.p.start_addr(), unbacked,
                                           swapped);
    pageflags.SetStaleBitmap(p1.p.start_addr(), {});
  }

  auto collapse_function = [&]() {
    absl::BitGen rng;
    while (!done.load(std::memory_order_acquire)) {
      TreatHugepageTrackers(EnableCollapse::kEnabled,
                            EnableUnfilteredCollapse::kDisabled, &pageflags,
                            &residency);
    }
  };
  std::thread collapse_thread = std::thread(collapse_function);

  // Note that we need to use DeleteRaw here, since Delete checks for filler
  // stats as well. As interleaving collapse operations might not delete all the
  // fully freed trackers, and because CheckStats doesn't hold a lock, the
  // intermediate stat check might fail. Instead, we check for stats in the end.
  for (auto& p : allocated) {
    DeleteRaw(p);
  }

  done = true;
  collapse_thread.join();

  DrainFreedTrackers();
  CheckStats();
}

// Retiring the last allocation on a partially released hugepage unbacks the
// remainder with pageheap_lock dropped, after the tracker has left the
// filler's accounting.  Allocations made meanwhile cannot reach the hugepage
// being retired, even though it is now entirely free.
TEST_F(FillerTest, AllocateDuringRetirementUnback) {
  randomize_density_ = false;
  PAlloc a = Allocate(Length(1));
  EXPECT_EQ(ReleasePages(kPagesPerHugePage), kPagesPerHugePage - Length(1));
  ASSERT_TRUE(a.pt->released());
  // b's hugepage keeps exactly one free page, so only the hugepage being
  // retired could satisfy a two-page request.
  PAlloc b = Allocate(kPagesPerHugePage - Length(1), /*donated=*/true);
  ASSERT_NE(a.pt, b.pt);

  int calls = 0;
  blocking_unback_without_lock_.unlocked_hook_ = [&](Range r) {
    ++calls;
    EXPECT_EQ(HugePageContaining(r.p), a.pt->location());
    EXPECT_EQ(r.n, kPagesPerHugePage);

    PageHeapSpinLockHolder l;
    EXPECT_EQ(filler_.size(), NHugePages(1));
    EXPECT_EQ(filler_.unmapped_pages(), Length(0));
    EXPECT_EQ(filler_.used_pages(), kPagesPerHugePage - Length(1));
    EXPECT_EQ(
        filler_
            .TryGet(Length(2), b.span_alloc_info, PreferBackedPages::kDisabled,
                    PreferReleasedOverDonated::kDisabled)
            .pt,
        nullptr);
    auto [pt, page, from_released] = filler_.TryGet(
        Length(1), b.span_alloc_info, PreferBackedPages::kDisabled,
        PreferReleasedOverDonated::kDisabled);
    EXPECT_EQ(pt, b.pt);
    EXPECT_FALSE(from_released);
    EXPECT_EQ(filler_.Put(pt, Range(page, Length(1)), b.span_alloc_info),
              nullptr);
  };
  EXPECT_TRUE(Delete(a));
  blocking_unback_without_lock_.unlocked_hook_ = nullptr;
  EXPECT_EQ(calls, 1);
  EXPECT_EQ(DrainFreedTrackers(), 0);
  EXPECT_TRUE(Delete(b));
}

// The pages of a hugepage being released count as unmapped as soon as the
// release is in flight, so anything inspecting the filler while pageheap_lock
// is dropped (a concurrent ShrinkToUsageLimit in particular) does not see them
// as backed free memory it must release again.
TEST_F(FillerTest, ReleaseDropsLockDuringUnback) {
  randomize_density_ = false;
  PAlloc a = Allocate(Length(1));

  int calls = 0;
  blocking_unback_without_lock_.unlocked_hook_ = [&](Range r) {
    ++calls;
    EXPECT_EQ(r.n, kPagesPerHugePage - Length(1));

    // Taking pageheap_lock here shows the release dropped it: this thread
    // would otherwise deadlock.  (IsHeld() cannot be asserted false, as a
    // background thread of the real allocator may hold the lock.)
    PageHeapSpinLockHolder l;
    EXPECT_TRUE(a.pt->BeingReleased());
    // The tracker being released is off the filler lists, so it is not
    // eligible for allocation.
    EXPECT_EQ(
        filler_
            .TryGet(Length(1), a.span_alloc_info, PreferBackedPages::kDisabled,
                    PreferReleasedOverDonated::kDisabled)
            .pt,
        nullptr);
    // The pages being unbacked are already accounted as unmapped.
    EXPECT_EQ(filler_.unmapped_pages(), kPagesPerHugePage - Length(1));
    EXPECT_EQ(filler_.free_pages(), Length(0));
    EXPECT_EQ(filler_.used_pages(), Length(1));
    // The in-flight tracker counts as a partially released hugepage with no
    // free backed pages left.
    EXPECT_EQ(filler_.FreePagesInPartialAllocs(), Length(0));
    const HugePageFillerStats stats = filler_.GetStats();
    EXPECT_EQ(stats.n_partial_released[AccessDensityPrediction::kSparse],
              NHugePages(1));
    EXPECT_EQ(stats.n_released[AccessDensityPrediction::kSparse],
              NHugePages(1));
    EXPECT_EQ(stats.n_total[AccessDensityPrediction::kSparse], NHugePages(1));
    EXPECT_EQ(stats.n_full[AccessDensityPrediction::kSparse], NHugePages(0));
  };
  EXPECT_EQ(ReleasePages(kPagesPerHugePage), kPagesPerHugePage - Length(1));
  blocking_unback_without_lock_.unlocked_hook_ = nullptr;
  EXPECT_EQ(calls, 1);

  EXPECT_FALSE(a.pt->BeingReleased());
  EXPECT_FALSE(a.pt->DontFreeTracker());
  EXPECT_TRUE(a.pt->released());
  EXPECT_EQ(filler_.unmapped_pages(), kPagesPerHugePage - Length(1));
  EXPECT_EQ(filler_.FreePagesInPartialAllocs(), Length(0));
  CheckStats();
  EXPECT_TRUE(Delete(a));
}

TEST_F(FillerTest, PutDuringReleaseDefersFreeingTracker) {
  randomize_density_ = false;
  PAlloc a = Allocate(Length(1));

  int calls = 0;
  blocking_unback_without_lock_.unlocked_hook_ = [&](Range r) {
    if (calls++ > 0) {
      // The rest of the hugepage is unbacked once the tracker is retired.  By
      // then the tracker has left the filler's accounting entirely.
      EXPECT_EQ(r.n, kPagesPerHugePage);
      PageHeapSpinLockHolder l;
      EXPECT_EQ(filler_.size(), NHugePages(0));
      EXPECT_EQ(filler_.unmapped_pages(), Length(0));
      EXPECT_EQ(filler_.free_pages(), Length(0));
      return;
    }
    PageHeapSpinLockHolder l;
    // The tracker is being released, so Put must not hand it back to us even
    // though it is now empty.
    EXPECT_EQ(filler_.Put(a.pt, Range(a.p, a.n), a.span_alloc_info), nullptr);
    EXPECT_TRUE(a.pt->empty());
    EXPECT_TRUE(a.pt->BeingReleased());
    EXPECT_EQ(filler_.size(), NHugePages(1));
    EXPECT_EQ(filler_.used_pages(), Length(0));
  };
  EXPECT_EQ(ReleasePages(kPagesPerHugePage), kPagesPerHugePage - Length(1));
  blocking_unback_without_lock_.unlocked_hook_ = nullptr;
  EXPECT_EQ(calls, 2);
  // a was returned with Put directly rather than Delete.
  total_allocated_ -= a.n;

  // The release retired the tracker and parked it for us.
  EXPECT_EQ(filler_.size(), NHugePages(0));
  EXPECT_EQ(filler_.unmapped_pages(), Length(0));
  EXPECT_FALSE(a.pt->BeingReleased());
  EXPECT_EQ(DrainFreedTrackers(), 1);
  CheckStats();
}

TEST_F(FillerTest, CandidateFreedDuringRelease) {
  randomize_density_ = false;
  PAlloc a = Allocate(Length(1));
  PAlloc b = Allocate(Length(1), /*donated=*/true);
  ASSERT_NE(a.pt, b.pt);

  // Both trackers are candidates.  While the first is being released, return
  // the allocation on the second.  It is pinned as a candidate, so it must be
  // parked rather than handed back, and skipped when its turn comes.
  PageTracker* parked = nullptr;
  int calls = 0;
  blocking_unback_without_lock_.unlocked_hook_ = [&](Range r) {
    if (calls++ > 0) {
      return;
    }
    PageHeapSpinLockHolder l;
    const PAlloc& other = a.pt->BeingReleased() ? b : a;
    EXPECT_FALSE(other.pt->BeingReleased());
    EXPECT_TRUE(other.pt->PinnedForRelease());
    parked = other.pt;
    EXPECT_EQ(
        filler_.Put(other.pt, Range(other.p, other.n), other.span_alloc_info),
        nullptr);
    EXPECT_TRUE(other.pt->empty());
    // Parked, but not yet available: the release still pins it.
    EXPECT_EQ(filler_.FetchFullyFreedTracker(), nullptr);
  };
  EXPECT_EQ(ReleasePages(kPagesPerHugePage), kPagesPerHugePage - Length(1));
  blocking_unback_without_lock_.unlocked_hook_ = nullptr;
  // The parked tracker had nothing released, so it was not unbacked.
  EXPECT_EQ(calls, 1);
  ASSERT_NE(parked, nullptr);
  // The parked allocation was returned with Put directly rather than Delete.
  total_allocated_ -= Length(1);

  EXPECT_FALSE(parked->DontFreeTracker());
  EXPECT_EQ(DrainFreedTrackers(), 1);
  const PAlloc& released = (parked == a.pt) ? b : a;
  EXPECT_TRUE(released.pt->released());
  EXPECT_FALSE(released.pt->BeingReleased());
  EXPECT_EQ(filler_.unmapped_pages(), kPagesPerHugePage - Length(1));
  CheckStats();
  EXPECT_TRUE(Delete(released));
}

TEST_F(FillerTest, NestedReleaseDuringRelease) {
  randomize_density_ = false;
  PAlloc a = Allocate(Length(1));
  PAlloc b = Allocate(Length(1), /*donated=*/true);
  ASSERT_NE(a.pt, b.pt);

  // Both trackers are candidates of the outer release.  A release that runs
  // while the first is in flight (a hard-limit shrink on another thread, say)
  // may take the pending candidate itself: the candidate pin is shared, and
  // the outer release finds nothing left on it when its turn comes.
  int calls = 0;
  blocking_unback_without_lock_.unlocked_hook_ = [&](Range r) {
    if (calls++ > 0) {
      return;
    }
    EXPECT_EQ(HardReleasePages(kPagesPerHugePage),
              kPagesPerHugePage - Length(1));
  };
  EXPECT_EQ(ReleasePages(2 * kPagesPerHugePage), kPagesPerHugePage - Length(1));
  blocking_unback_without_lock_.unlocked_hook_ = nullptr;
  EXPECT_EQ(calls, 2);

  EXPECT_TRUE(a.pt->released());
  EXPECT_TRUE(b.pt->released());
  EXPECT_FALSE(a.pt->DontFreeTracker());
  EXPECT_FALSE(b.pt->DontFreeTracker());
  EXPECT_EQ(filler_.unmapped_pages(), 2 * (kPagesPerHugePage - Length(1)));
  // Only the nested release hit the limit; the outer release snapshotted the
  // limit state before dropping pageheap_lock and is not attributed to it.
  EXPECT_EQ(filler_.subrelease_stats().total_pages_subreleased_due_to_limit,
            kPagesPerHugePage - Length(1));
  CheckStats();
  EXPECT_TRUE(Delete(a));
  EXPECT_TRUE(Delete(b));
}

TEST_F(FillerTest, PutDuringReleaseKeepsAccounting) {
  randomize_density_ = false;
  PAlloc a = Allocate(Length(1));
  PAlloc b = Allocate(Length(1));
  ASSERT_EQ(a.pt, b.pt);

  // Return b while a's hugepage is being released.  b's page was allocated
  // when the release scanned the hugepage, so it is not part of the in-flight
  // run:  it stays backed and free.
  int calls = 0;
  blocking_unback_without_lock_.unlocked_hook_ = [&](Range r) {
    if (calls++ > 0) {
      return;
    }
    EXPECT_EQ(r.n, kPagesPerHugePage - Length(2));
    PageHeapSpinLockHolder l;
    EXPECT_TRUE(b.pt->BeingReleased());
    EXPECT_EQ(filler_.Put(b.pt, Range(b.p, b.n), b.span_alloc_info), nullptr);
    EXPECT_FALSE(b.pt->fully_freed());
    EXPECT_TRUE(b.pt->BeingReleased());
    EXPECT_EQ(filler_.used_pages(), Length(1));
    EXPECT_EQ(filler_.free_pages(), Length(1));
    EXPECT_EQ(filler_.unmapped_pages(), kPagesPerHugePage - Length(2));
    EXPECT_EQ(filler_.used_pages_in_partial_released(), Length(1));
  };
  EXPECT_EQ(ReleasePages(kPagesPerHugePage), kPagesPerHugePage - Length(2));
  blocking_unback_without_lock_.unlocked_hook_ = nullptr;
  EXPECT_EQ(calls, 1);
  // b was returned with Put directly rather than Delete.
  total_allocated_ -= b.n;

  EXPECT_FALSE(a.pt->BeingReleased());
  EXPECT_EQ(a.pt->released_pages(), kPagesPerHugePage - Length(2));
  EXPECT_EQ(filler_.unmapped_pages(), kPagesPerHugePage - Length(2));
  EXPECT_EQ(filler_.free_pages(), Length(1));
  CheckStats();

  // The page freed mid-release is picked up by the next release.
  EXPECT_EQ(ReleasePages(kPagesPerHugePage), Length(1));
  EXPECT_EQ(a.pt->released_pages(), kPagesPerHugePage - Length(1));
  EXPECT_EQ(filler_.unmapped_pages(), kPagesPerHugePage - Length(1));
  CheckStats();

  EXPECT_TRUE(Delete(a));
  EXPECT_EQ(filler_.unmapped_pages(), Length(0));
}

TEST_F(FillerTest, AllCandidatesFreedDuringRelease) {
  randomize_density_ = false;
  PAlloc a = Allocate(Length(1));
  PAlloc b = Allocate(Length(1), /*donated=*/true);
  ASSERT_NE(a.pt, b.pt);

  // Return both allocations while the first candidate is being released:  the
  // in-flight tracker is retired by the release once its unback completes, the
  // pending one is parked immediately and skipped when its turn comes.  Both
  // are handed to us afterwards.
  int calls = 0;
  blocking_unback_without_lock_.unlocked_hook_ = [&](Range r) {
    if (calls++ > 0) {
      // The remainder of the in-flight hugepage.
      EXPECT_EQ(r.n, kPagesPerHugePage);
      return;
    }
    EXPECT_EQ(r.n, kPagesPerHugePage - Length(1));
    PageHeapSpinLockHolder l;
    EXPECT_EQ(filler_.Put(a.pt, Range(a.p, a.n), a.span_alloc_info), nullptr);
    EXPECT_EQ(filler_.Put(b.pt, Range(b.p, b.n), b.span_alloc_info), nullptr);
    EXPECT_TRUE(a.pt->fully_freed());
    EXPECT_TRUE(b.pt->fully_freed());
    EXPECT_EQ(filler_.FetchFullyFreedTracker(), nullptr);
  };
  EXPECT_EQ(ReleasePages(2 * kPagesPerHugePage), kPagesPerHugePage - Length(1));
  blocking_unback_without_lock_.unlocked_hook_ = nullptr;
  EXPECT_EQ(calls, 2);
  total_allocated_ -= a.n + b.n;

  EXPECT_FALSE(a.pt->BeingReleased());
  EXPECT_FALSE(b.pt->BeingReleased());
  EXPECT_FALSE(a.pt->DontFreeTracker());
  EXPECT_FALSE(b.pt->DontFreeTracker());
  EXPECT_EQ(filler_.size(), NHugePages(0));
  EXPECT_EQ(filler_.unmapped_pages(), Length(0));
  EXPECT_EQ(DrainFreedTrackers(), 2);
  CheckStats();
}

TEST_F(FillerTest, ReleaseTargetMetLeavesCandidatesInPlace) {
  randomize_density_ = false;
  PAlloc a = Allocate(Length(2));
  PAlloc b = Allocate(Length(1), /*donated=*/true);
  ASSERT_NE(a.pt, b.pt);

  // Both hugepages are candidates; b's (less used) is released first and
  // satisfies the target by itself.  While it is in flight, a's hugepage is
  // pinned as a pending candidate but must remain available to allocations.
  int calls = 0;
  HugePageFiller<PageTracker>::TryGetResult got;
  blocking_unback_without_lock_.unlocked_hook_ = [&](Range r) {
    if (calls++ > 0) {
      return;
    }
    PageHeapSpinLockHolder l;
    EXPECT_TRUE(b.pt->BeingReleased());
    EXPECT_FALSE(a.pt->BeingReleased());
    EXPECT_TRUE(a.pt->PinnedForRelease());
    got = filler_.TryGet(Length(1), a.span_alloc_info,
                         PreferBackedPages::kDisabled,
                         PreferReleasedOverDonated::kDisabled);
    EXPECT_EQ(got.pt, a.pt);
  };
  EXPECT_EQ(ReleasePages(kPagesPerHugePage - Length(1)),
            kPagesPerHugePage - Length(1));
  blocking_unback_without_lock_.unlocked_hook_ = nullptr;
  EXPECT_EQ(calls, 1);
  ASSERT_EQ(got.pt, a.pt);
  const PAlloc c = {.pt = got.pt,
                    .p = got.page,
                    .n = Length(1),
                    .mark = 0,
                    .span_alloc_info = a.span_alloc_info,
                    .from_released = got.from_released};
  total_allocated_ += c.n;

  // The pending candidate was unpinned without being released and is still
  // where allocations find it first.
  EXPECT_FALSE(a.pt->DontFreeTracker());
  EXPECT_FALSE(a.pt->released());
  EXPECT_TRUE(b.pt->released());
  EXPECT_EQ(filler_.unmapped_pages(), kPagesPerHugePage - Length(1));
  CheckStats();
  PAlloc d = Allocate(Length(1));
  EXPECT_EQ(d.pt, a.pt);

  EXPECT_FALSE(Delete(d));
  EXPECT_FALSE(DeleteRaw(c));
  EXPECT_TRUE(Delete(a));
  EXPECT_TRUE(Delete(b));
}

TEST_F(FillerTest, TreatmentReleasesPendingCandidateDuringRelease) {
  randomize_density_ = false;
  PAlloc a = Allocate(Length(2));
  PAlloc b = Allocate(Length(1), /*donated=*/true);
  ASSERT_NE(a.pt, b.pt);

  // A treatment pass runs while b's hugepage is in flight and a's is a pending
  // candidate.  a's hugepage has a swapped page, so the pass releases its free
  // pages.  The release must then find nothing left to do on a's hugepage.
  FakePageFlags pageflags;
  FakeResidency residency;
  for (const PAlloc& p : {a, b}) {
    pageflags.MarkHugePageBacked(p.p.start_addr(),
                                 /*is_hugepage_backed=*/false);
    pageflags.SetStaleBitmap(p.p.start_addr(), {});
  }
  Bitmap<kMaxResidencyBits> unbacked, swapped;
  swapped.SetRange(/*index=*/1, /*n=*/1);
  residency.SetUnbackedAndSwappedBitmaps(a.p.start_addr(), unbacked, swapped);
  residency.SetUnbackedAndSwappedBitmaps(b.p.start_addr(), {}, {});

  int calls = 0;
  blocking_unback_without_lock_.unlocked_hook_ = [&](Range r) {
    if (calls++ > 0) {
      return;
    }
    EXPECT_EQ(HugePageContaining(r.p), b.pt->location());
    EXPECT_TRUE(b.pt->BeingReleased());
    EXPECT_TRUE(a.pt->PinnedForRelease());
    TreatHugepageTrackers(EnableCollapse::kDisabled,
                          EnableUnfilteredCollapse::kDisabled, &pageflags,
                          &residency);
    EXPECT_TRUE(a.pt->released());
    EXPECT_EQ(a.pt->released_pages(), kPagesPerHugePage - Length(2));
    // Still pinned by the release in progress.
    EXPECT_TRUE(a.pt->PinnedForRelease());
    EXPECT_FALSE(PageTrackerTestPeer::PinnedByTreatment(
        *a.pt, HugePageTreatmentType::kCollapse));
  };
  EXPECT_EQ(ReleasePages(2 * kPagesPerHugePage), kPagesPerHugePage - Length(1));
  blocking_unback_without_lock_.unlocked_hook_ = nullptr;
  EXPECT_EQ(calls, 2);

  EXPECT_EQ(GetHugePageTreatmentStats().treated_pages_subreleased,
            kPagesPerHugePage - Length(2));
  EXPECT_FALSE(a.pt->DontFreeTracker());
  EXPECT_FALSE(b.pt->DontFreeTracker());
  EXPECT_EQ(filler_.unmapped_pages(), 2 * kPagesPerHugePage - Length(3));
  CheckStats();

  EXPECT_TRUE(Delete(a));
  EXPECT_TRUE(Delete(b));
}

// A treatment pass that selected a hugepage before another thread began
// releasing from it reaches HandleReleaseFree while that release is still in
// flight.  It must leave the hugepage to the release in progress rather than
// release it a second time.
TEST_F(FillerTest, HandleReleaseFreeSkipsTrackerBeingReleased) {
  randomize_density_ = false;
  PAlloc a = Allocate(Length(1));

  int calls = 0;
  Length nested;
  blocking_unback_without_lock_.unlocked_hook_ = [&](Range r) {
    ++calls;
    EXPECT_EQ(HugePageContaining(r.p), a.pt->location());
    EXPECT_TRUE(a.pt->BeingReleased());
    // A treatment pins with kCollapse before it calls HandleReleaseFree.
    a.pt->SetDontFreeTracker(HugePageTreatmentType::kCollapse);
    {
      PageHeapSpinLockHolder l;
      nested = filler_.HandleReleaseFree(a.pt);
    }
    a.pt->ClearDontFreeTracker(HugePageTreatmentType::kCollapse);
  };
  EXPECT_EQ(ReleasePages(kPagesPerHugePage), kPagesPerHugePage - Length(1));
  blocking_unback_without_lock_.unlocked_hook_ = nullptr;
  EXPECT_EQ(calls, 1);
  EXPECT_EQ(nested, Length(0));

  EXPECT_FALSE(a.pt->BeingReleased());
  EXPECT_FALSE(a.pt->DontFreeTracker());
  EXPECT_EQ(a.pt->released_pages(), kPagesPerHugePage - Length(1));
  EXPECT_EQ(filler_.unmapped_pages(), kPagesPerHugePage - Length(1));
  EXPECT_EQ(GetHugePageTreatmentStats().treated_pages_subreleased, Length(0));
  CheckStats();

  EXPECT_TRUE(Delete(a));
}

TEST_F(FillerTest, CollapseDuringRelease) {
  randomize_density_ = false;
  PAlloc a = Allocate(Length(2));
  PAlloc b = Allocate(Length(1), /*donated=*/true);
  ASSERT_NE(a.pt, b.pt);

  // A treatment pass with collapse enabled runs while b's hugepage is in
  // flight and a's is a pending candidate.  The in-flight hugepage is off the
  // filler lists and cannot be selected; the pending one may be collapsed, and
  // is then released like any other candidate once the collapse has finished.
  FakePageFlags pageflags;
  FakeResidency residency;
  for (const PAlloc& p : {a, b}) {
    pageflags.MarkHugePageBacked(p.p.start_addr(),
                                 /*is_hugepage_backed=*/false);
    pageflags.SetStaleBitmap(p.p.start_addr(), {});
    residency.SetUnbackedAndSwappedBitmaps(p.p.start_addr(), {}, {});
  }

  int calls = 0;
  blocking_unback_without_lock_.unlocked_hook_ = [&](Range r) {
    if (calls++ > 0) {
      return;
    }
    EXPECT_EQ(HugePageContaining(r.p), b.pt->location());
    EXPECT_TRUE(b.pt->BeingReleased());
    TreatHugepageTrackers(EnableCollapse::kEnabled,
                          EnableUnfilteredCollapse::kDisabled, &pageflags,
                          &residency);
    EXPECT_FALSE(collapse_.TriedCollapse(b.p.start_addr()));
    EXPECT_TRUE(collapse_.TriedCollapse(a.p.start_addr()));
    EXPECT_FALSE(a.pt->BeingCollapsed());
  };
  // MockCollapse allocates, so pageheap_lock is taken manually rather than
  // through PageHeapSpinLockHolder here.
  pageheap_lock.lock();
  const Length released = filler_.ReleasePages(
      2 * kPagesPerHugePage, SkipSubreleaseIntervals{},
      ReleasePartialAllocPages::kDisabled, /*hit_limit=*/false,
      MinFreePagesToBreak{.dense = Length(1), .sparse = Length(1)},
      order_by_allocation_time_);
  pageheap_lock.unlock();
  EXPECT_EQ(released, 2 * kPagesPerHugePage - Length(3));
  blocking_unback_without_lock_.unlocked_hook_ = nullptr;
  EXPECT_EQ(calls, 2);

  EXPECT_EQ(GetHugePageTreatmentStats().collapse_eligible, NHugePages(1));
  EXPECT_TRUE(a.pt->released());
  EXPECT_TRUE(b.pt->released());
  CheckStats();

  EXPECT_TRUE(Delete(a));
  EXPECT_TRUE(Delete(b));
}

TEST_F(FillerTest, ReentrantPutDuringTreatmentRelease) {
  randomize_density_ = false;
  PAlloc a = Allocate(Length(1));
  FakePageFlags pageflags;
  FakeResidency residency;
  pageflags.MarkHugePageBacked(a.p.start_addr(), /*is_hugepage_backed=*/false);
  pageflags.SetStaleBitmap(a.p.start_addr(), {});
  Bitmap<kMaxResidencyBits> unbacked, swapped;
  swapped.SetRange(/*index=*/0, kMaxResidencyBits);
  residency.SetUnbackedAndSwappedBitmaps(a.p.start_addr(), unbacked, swapped);

  // The treatment's HandleReleaseFree drops pageheap_lock too.  Returning the
  // last allocation meanwhile parks the tracker, pinned by the treatment.
  int calls = 0;
  blocking_unback_without_lock_.unlocked_hook_ = [&](Range r) {
    if (calls++ > 0) {
      EXPECT_EQ(r.n, kPagesPerHugePage);
      return;
    }
    EXPECT_EQ(r.n, kPagesPerHugePage - Length(1));
    EXPECT_TRUE(a.pt->BeingReleased());
    EXPECT_FALSE(DeleteRaw(a));
    EXPECT_TRUE(a.pt->fully_freed());
  };
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  blocking_unback_without_lock_.unlocked_hook_ = nullptr;
  EXPECT_EQ(calls, 2);
  EXPECT_EQ(GetHugePageTreatmentStats().treated_pages_subreleased,
            kPagesPerHugePage - Length(1));
  EXPECT_FALSE(a.pt->BeingReleased());
  EXPECT_FALSE(a.pt->DontFreeTracker());
  EXPECT_EQ(filler_.size(), NHugePages(0));
  EXPECT_EQ(filler_.unmapped_pages(), Length(0));
  EXPECT_EQ(DrainFreedTrackers(), 1);
  CheckStats();
}

TEST_F(FillerTest, ReentrantAllocateDuringRelease) {
  randomize_density_ = false;
  PAlloc a = Allocate(Length(10));
  PAlloc b = Allocate(Length(20));
  PAlloc c = Allocate(Length(10));
  ASSERT_EQ(a.pt, b.pt);
  ASSERT_EQ(b.pt, c.pt);
  EXPECT_FALSE(Delete(b));

  // While a.pt is being released it is off the filler lists, so an allocation
  // that would otherwise fit in the hole b left must miss.
  int calls = 0;
  blocking_unback_without_lock_.unlocked_hook_ = [&](Range r) {
    ++calls;
    PageHeapSpinLockHolder l;
    EXPECT_EQ(
        filler_
            .TryGet(Length(5), a.span_alloc_info, PreferBackedPages::kDisabled,
                    PreferReleasedOverDonated::kDisabled)
            .pt,
        nullptr);
  };
  EXPECT_EQ(ReleasePartialPages(kPagesPerHugePage),
            kPagesPerHugePage - Length(20));
  blocking_unback_without_lock_.unlocked_hook_ = nullptr;
  EXPECT_EQ(calls, 2);
  CheckStats();

  PAlloc d = Allocate(Length(5));
  EXPECT_EQ(d.pt, a.pt);
  EXPECT_TRUE(d.from_released);
  EXPECT_FALSE(Delete(d));
  EXPECT_FALSE(Delete(a));
  EXPECT_TRUE(Delete(c));
}

TEST_F(FillerTest, UnbackFailureRestoresAccounting) {
  randomize_density_ = false;
  PAlloc a = Allocate(Length(1));

  // The pages are accounted as unmapped while the unback is in flight; when
  // it fails they are backed and free again.
  blocking_unback_.success_ = false;
  int calls = 0;
  blocking_unback_without_lock_.unlocked_hook_ = [&](Range r) {
    ++calls;
    PageHeapSpinLockHolder l;
    EXPECT_EQ(filler_.unmapped_pages(), kPagesPerHugePage - Length(1));
    EXPECT_EQ(filler_.free_pages(), Length(0));
  };
  EXPECT_EQ(ReleasePages(kPagesPerHugePage), Length(0));
  blocking_unback_without_lock_.unlocked_hook_ = nullptr;
  blocking_unback_.success_ = true;
  EXPECT_EQ(calls, 1);

  EXPECT_FALSE(a.pt->released());
  EXPECT_FALSE(a.pt->BeingReleased());
  EXPECT_FALSE(a.pt->DontFreeTracker());
  EXPECT_EQ(filler_.unmapped_pages(), Length(0));
  EXPECT_EQ(filler_.free_pages(), kPagesPerHugePage - Length(1));
  CheckStats();
  EXPECT_TRUE(Delete(a));
}

TEST_F(FillerTest, UnbackFailureWithPutDuringRelease) {
  randomize_density_ = false;
  PAlloc a = Allocate(Length(1));
  PAlloc b = Allocate(kPagesPerHugePage - Length(1));
  ASSERT_EQ(a.pt, b.pt);
  EXPECT_FALSE(Delete(b));

  // The unback fails and the last allocation is returned meanwhile: nothing is
  // released, and the emptied tracker is retired without a second unback.
  blocking_unback_.success_ = false;
  int calls = 0;
  blocking_unback_without_lock_.unlocked_hook_ = [&](Range r) {
    ++calls;
    EXPECT_FALSE(DeleteRaw(a));
  };
  EXPECT_EQ(ReleasePartialPages(kPagesPerHugePage), Length(0));
  blocking_unback_without_lock_.unlocked_hook_ = nullptr;
  blocking_unback_.success_ = true;
  EXPECT_EQ(calls, 1);

  EXPECT_FALSE(a.pt->released());
  EXPECT_EQ(filler_.size(), NHugePages(0));
  EXPECT_EQ(filler_.unmapped_pages(), Length(0));
  EXPECT_EQ(DrainFreedTrackers(), 1);
  CheckStats();
}

// A release that runs while a hugepage is being collapsed leaves it alone:
// collapsing requires that none of its pages are released.
TEST_F(FillerTest, ReleaseDuringCollapse) {
  randomize_density_ = false;
  PAlloc a = Allocate(Length(1));

  FakePageFlags pageflags;
  FakeResidency residency;
  pageflags.MarkHugePageBacked(a.p.start_addr(), /*is_hugepage_backed=*/false);
  pageflags.SetStaleBitmap(a.p.start_addr(), {});
  residency.SetUnbackedAndSwappedBitmaps(a.p.start_addr(), {}, {});

  int calls = 0;
  collapse_.unlocked_hook_ = [&](Range r) {
    ++calls;
    EXPECT_EQ(HugePageContaining(r.p), a.pt->location());
    EXPECT_TRUE(a.pt->BeingCollapsed());
    EXPECT_EQ(ReleasePages(kPagesPerHugePage), Length(0));
    EXPECT_EQ(HardReleasePages(kPagesPerHugePage), Length(0));
    EXPECT_FALSE(a.pt->released());
  };
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  collapse_.unlocked_hook_ = nullptr;
  EXPECT_EQ(calls, 1);
  EXPECT_FALSE(a.pt->BeingCollapsed());
  EXPECT_FALSE(a.pt->released());
  EXPECT_EQ(filler_.unmapped_pages(), Length(0));
  CheckStats();

  EXPECT_EQ(ReleasePages(kPagesPerHugePage), kPagesPerHugePage - Length(1));
  EXPECT_TRUE(Delete(a));
}

// A second treatment pass that runs while an earlier pass has dropped
// pageheap_lock must skip trackers the earlier pass already pinned, rather than
// re-selecting them, collapsing them a second time, or clearing their
// treatment pin before the earlier pass finishes.
TEST_F(FillerTest, ConcurrentTreatmentDoesNotClobberPins) {
  randomize_density_ = false;
  PAlloc a = Allocate(Length(1));

  FakePageFlags pageflags;
  FakeResidency residency;
  pageflags.MarkHugePageBacked(a.p.start_addr(), /*is_hugepage_backed=*/false);
  pageflags.SetStaleBitmap(a.p.start_addr(), {});
  residency.SetUnbackedAndSwappedBitmaps(a.p.start_addr(), {}, {});

  int collapse_calls = 0;
  collapse_.unlocked_hook_ = [&](Range r) {
    if (++collapse_calls > 1) {
      return;
    }
    EXPECT_EQ(HugePageContaining(r.p), a.pt->location());
    // A nested pass with collapse disabled must skip a.pt rather than
    // selecting it and clearing its kCollapse pin in Restore().
    TreatHugepageTrackers(EnableCollapse::kDisabled,
                          EnableUnfilteredCollapse::kDisabled, &pageflags,
                          &residency);
    // A nested pass with collapse enabled must also skip a.pt rather than
    // calling Collapse a second time while BeingCollapsed() is set.
    TreatHugepageTrackers(EnableCollapse::kEnabled,
                          EnableUnfilteredCollapse::kDisabled, &pageflags,
                          &residency);
    // Free the last allocation on a.pt while the outer treatment still holds
    // a.pt: it must remain pinned and be parked rather than retired.
    EXPECT_FALSE(DeleteRaw(a));
  };
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  collapse_.unlocked_hook_ = nullptr;

  EXPECT_EQ(collapse_calls, 1);
  EXPECT_EQ(DrainFreedTrackers(), 1);
  CheckStats();

  PAlloc b = Allocate(Length(1));
  b.pt->SetTagState({.sampled_for_tagging = true});
  FakeClock::Advance(absl::Minutes(6));
  pageflags.MarkHugePageBacked(b.p.start_addr(), /*is_hugepage_backed=*/true);

  set_anon_vma_name_.SetIgnoreName(true);
  int sampled_calls = 0;
  set_anon_vma_name_.unlocked_hook_ =
      [&](Range r, std::optional<absl::string_view> name) {
        if (!name.has_value() || ++sampled_calls > 1) {
          return;
        }
        EXPECT_EQ(HugePageContaining(r.p), b.pt->location());
        FakeClock::Advance(absl::Minutes(6));
        // Even if kRecordInterval elapses while the outer pass is naming b.pt,
        // a nested pass must skip b.pt while its kSampled pin is held.
        TreatHugepageTrackers(EnableCollapse::kDisabled,
                              EnableUnfilteredCollapse::kDisabled, &pageflags,
                              &residency);
        EXPECT_FALSE(DeleteRaw(b));
      };
  TreatHugepageTrackers(EnableCollapse::kDisabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  set_anon_vma_name_.unlocked_hook_ = nullptr;

  EXPECT_EQ(sampled_calls, 1);
  EXPECT_EQ(DrainFreedTrackers(), 1);
  CheckStats();
}

// Releases and collapses from the background while allocations are returned
// and made concurrently.  Every operation that drops pageheap_lock must cope
// with the trackers changing underneath it.
TEST_F(FillerTest, ParallelReleaseCollapseAndFree) {
  std::atomic<bool> done(false);

  FakePageFlags pageflags;
  FakeResidency residency;
  SpanAllocInfo info;
  info.objects_per_span = 1;
  info.density = AccessDensityPrediction::kSparse;
  std::vector<PAlloc> allocated;
  const Length kAlloc = kPagesPerHugePage / 2 + Length(1);
  // Some trackers are sampled so that retiring them names their VMA; some
  // have swapped pages and others stale pages so that treatment releases from
  // them through both paths.
  set_anon_vma_name_.SetIgnoreName(true);
  for (int i = 0; i < 1000; ++i) {
    PAlloc p1 = AllocateWithSpanAllocInfo(kAlloc, info);
    allocated.push_back(p1);
    p1.pt->SetTagState({.sampled_for_tagging = (i % 8 == 0)});
    pageflags.MarkHugePageBacked(p1.p.start_addr(),
                                 /*is_hugepage_backed=*/false);
    Bitmap<kMaxResidencyBits> unbacked, swapped, stale;
    unbacked.SetRange(/*index=*/0, /*n=*/128);
    if (i % 2 == 0) {
      swapped.SetRange(/*index=*/128, /*n=*/128);
    } else {
      stale.SetRange(/*index=*/128, /*n=*/128);
    }
    residency.SetUnbackedAndSwappedBitmaps(p1.p.start_addr(), unbacked,
                                           swapped);
    pageflags.SetStaleBitmap(p1.p.start_addr(), stale);
  }

  // Widen the window in which the lock is dropped.
  auto on_drop = [&](Range) { std::this_thread::yield(); };
  blocking_unback_without_lock_.unlocked_hook_ = on_drop;
  collapse_.unlocked_hook_ = on_drop;
  // All background threads are running before the foreground loop starts.
  absl::Barrier started(4);
  std::thread release_thread([&]() {
    started.Block();
    while (!done.load(std::memory_order_acquire)) {
      FakeClock::Advance(absl::Minutes(10));
      HardReleasePages(kPagesPerHugePage);
      ReleasePartialPages(kPagesPerHugePage);
    }
  });
  auto run_collapse = [&]() {
    started.Block();
    while (!done.load(std::memory_order_acquire)) {
      TreatHugepageTrackers(EnableCollapse::kEnabled,
                            EnableUnfilteredCollapse::kDisabled, &pageflags,
                            &residency);
    }
  };
  std::thread collapse_thread1(run_collapse);
  std::thread collapse_thread2(run_collapse);
  started.Block();

  // See ParallelCollapseRelease for why DeleteRaw is used here.  Deallocations
  // are interleaved with small allocations from existing hugepages so that
  // trackers move between lists while releases and treatments are in flight.
  for (int i = 0; i < 20000; ++i) {
    if (absl::Bernoulli(gen_, 0.4)) {
      PageTracker* pt;
      PageId page;
      {
        PageHeapSpinLockHolder l;
        auto result =
            filler_.TryGet(Length(1), info, PreferBackedPages::kDisabled,
                           PreferReleasedOverDonated::kDisabled);
        pt = result.pt;
        page = result.page;
      }
      if (pt != nullptr) {
        total_allocated_ += Length(1);
        allocated.push_back(PAlloc{.pt = pt,
                                   .p = page,
                                   .n = Length(1),
                                   .mark = 0,
                                   .span_alloc_info = info,
                                   .from_released = false});
      }
    } else if (!allocated.empty()) {
      const size_t idx = absl::Uniform<size_t>(gen_, 0, allocated.size());
      std::swap(allocated[idx], allocated.back());
      DeleteRaw(allocated.back());
      allocated.pop_back();
    }
  }
  for (const PAlloc& p : allocated) {
    DeleteRaw(p);
  }

  done = true;
  release_thread.join();
  collapse_thread1.join();
  collapse_thread2.join();
  blocking_unback_without_lock_.unlocked_hook_ = nullptr;
  collapse_.unlocked_hook_ = nullptr;

  DrainFreedTrackers();
  CheckStats();
}

// HandleFullyFreedTracker drops pageheap_lock to unback the remainder of a
// partially released hugepage.  Another thread can report filler stats at a
// later time in that window, so the retirement must not then report with the
// time it read before dropping the lock: the time series tracker treats a
// regressing clock as a snapshot restore and discards the demand history that
// skip-subrelease consults.
TEST_F(FillerTest, RetirementUnbackKeepsSubreleaseHistory) {
  randomize_density_ = false;
  const Length kHalf = kPagesPerHugePage / 2;
  // hp1 holds a and b; hp2 holds c, d, and e.  Peak demand is two hugepages.
  PAlloc a = Allocate(kHalf);
  PAlloc b = Allocate(kHalf);
  PAlloc c = Allocate(kHalf);
  PAlloc d = Allocate(kHalf - Length(1));
  PAlloc e = Allocate(Length(1));
  ASSERT_EQ(a.pt, b.pt);
  ASSERT_EQ(c.pt, d.pt);
  ASSERT_EQ(c.pt, e.pt);

  // Partially release hp1 (hp2 is full, so it contributes nothing).
  ASSERT_FALSE(Delete(b));
  EXPECT_EQ(ReleasePages(kHalf), kHalf);
  EXPECT_TRUE(a.pt->released());
  // Leave free pages in hp2 for the subrelease decision below.
  ASSERT_FALSE(Delete(d));

  // Freeing a retires hp1.  Model another thread freeing e two minutes later
  // while the retirement unbacks with pageheap_lock dropped.
  int hook_calls = 0;
  blocking_unback_without_lock_.unlocked_hook_ = [&](Range r) {
    ++hook_calls;
    EXPECT_EQ(r.n, kPagesPerHugePage);
    FakeClock::Advance(absl::Minutes(2));
    EXPECT_FALSE(DeleteRaw(e));
  };
  EXPECT_TRUE(Delete(a));
  blocking_unback_without_lock_.unlocked_hook_ = nullptr;
  EXPECT_EQ(hook_calls, 1);

  // Flush the pages the retirement unbacked, which ReleasePages counts first.
  EXPECT_EQ(ReleasePages(Length(0)), kHalf);

  // The two-hugepage demand peak lies within peak_interval, so skip-subrelease
  // must keep hp2's free pages mapped.  A retirement that reported with a
  // stale time reset the time series, leaving only the current demand.
  EXPECT_EQ(
      ReleasePages(kPagesPerHugePage,
                   SkipSubreleaseIntervals{.peak_interval = absl::Minutes(10)}),
      Length(0));
  EXPECT_FALSE(c.pt->released());

  ASSERT_TRUE(Delete(c));
}

// A hugepage can be released between its collapse succeeding and Restore
// running: the treatment continues with other trackers while pageheap_lock is
// dropped, and only trackers whose collapse is in flight are exempt from
// release.  The release breaks the hugepage again, so the recorded collapse
// result is stale and must not be written back over the tracker.
TEST_F(FillerTestWithSubreleaseUnbacked, ReleaseAfterCollapseBeforeRestore) {
  randomize_density_ = false;
  PAlloc a = Allocate(Length(1));
  PAlloc b = Allocate(Length(1), /*donated=*/true);
  ASSERT_NE(a.pt, b.pt);

  FakePageFlags pageflags;
  FakeResidency residency;
  for (const PAlloc& p : {a, b}) {
    pageflags.MarkHugePageBacked(p.p.start_addr(),
                                 /*is_hugepage_backed=*/false);
    pageflags.SetStaleBitmap(p.p.start_addr(), {});
    residency.SetUnbackedAndSwappedBitmaps(p.p.start_addr(), {}, {});
  }

  // The second collapse runs after the first has succeeded.  Release from it:
  // the tracker being collapsed is exempt, so the first tracker is released.
  int calls = 0;
  PageTracker* first = nullptr;
  collapse_.unlocked_hook_ = [&](Range r) {
    ++calls;
    if (calls == 1) {
      first = HugePageContaining(r.p) == a.pt->location() ? a.pt : b.pt;
      return;
    }
    EXPECT_NE(HugePageContaining(r.p), first->location());
    EXPECT_EQ(ReleasePages(kPagesPerHugePage), kPagesPerHugePage - Length(1));
    EXPECT_TRUE(first->released());
  };
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  collapse_.unlocked_hook_ = nullptr;
  ASSERT_EQ(calls, 2);
  ASSERT_NE(first, nullptr);
  PageTracker* second = first == a.pt ? b.pt : a.pt;

  HugePageTreatmentStats stats = GetHugePageTreatmentStats();
  EXPECT_EQ(stats.collapse_attempted, NHugePages(2));
  EXPECT_EQ(stats.collapse_succeeded, NHugePages(2));

  // The first hugepage is broken again and must be eligible for another
  // collapse; the second one stays collapsed.
  {
    PageHeapSpinLockHolder l;
    EXPECT_TRUE(first->released());
    EXPECT_FALSE(first->unbroken());
    EXPECT_FALSE(first->GetHugePageResidencyState().maybe_hugepage_backed);
    EXPECT_FALSE(second->released());
    EXPECT_TRUE(second->unbroken());
    EXPECT_TRUE(second->GetHugePageResidencyState().maybe_hugepage_backed);
  }
  CheckStats();

  EXPECT_TRUE(Delete(a));
  EXPECT_TRUE(Delete(b));
}

TEST_F(FillerTestWithSubreleaseUnbacked,
       ReleaseAndRefillAfterCollapseBeforeRestore) {
  randomize_density_ = false;
  PAlloc a = Allocate(Length(1));
  PAlloc b = Allocate(Length(1), /*donated=*/true);
  ASSERT_NE(a.pt, b.pt);

  FakePageFlags pageflags;
  FakeResidency residency;
  for (const PAlloc& p : {a, b}) {
    pageflags.MarkHugePageBacked(p.p.start_addr(),
                                 /*is_hugepage_backed=*/false);
    pageflags.SetStaleBitmap(p.p.start_addr(), {});
    residency.SetUnbackedAndSwappedBitmaps(p.p.start_addr(), {}, {});
  }

  // As in ReleaseAfterCollapseBeforeRestore, release the first tracker from
  // the second collapse, then reallocate every released page:  the first
  // hugepage is broken but no longer released() when the pass restores its
  // findings.
  int calls = 0;
  PageTracker* first = nullptr;
  std::vector<PAlloc> refill;
  collapse_.unlocked_hook_ = [&](Range r) {
    ++calls;
    if (calls == 1) {
      first = HugePageContaining(r.p) == a.pt->location() ? a.pt : b.pt;
      return;
    }
    EXPECT_NE(HugePageContaining(r.p), first->location());
    EXPECT_EQ(ReleasePages(kPagesPerHugePage), kPagesPerHugePage - Length(1));
    EXPECT_TRUE(first->released());
    // The filler prefers the unreleased hugepage; the second allocation fills
    // the released one.
    refill.push_back(Allocate(kPagesPerHugePage - Length(1)));
    refill.push_back(Allocate(kPagesPerHugePage - Length(1)));
    EXPECT_FALSE(first->released());
  };
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  collapse_.unlocked_hook_ = nullptr;
  ASSERT_EQ(calls, 2);
  ASSERT_NE(first, nullptr);
  PageTracker* second = first == a.pt ? b.pt : a.pt;

  HugePageTreatmentStats stats = GetHugePageTreatmentStats();
  EXPECT_EQ(stats.collapse_attempted, NHugePages(2));
  EXPECT_EQ(stats.collapse_succeeded, NHugePages(2));

  {
    PageHeapSpinLockHolder l;
    EXPECT_FALSE(first->released());
    EXPECT_FALSE(first->unbroken());
    EXPECT_FALSE(first->GetHugePageResidencyState().maybe_hugepage_backed);
    EXPECT_TRUE(second->unbroken());
    EXPECT_TRUE(second->GetHugePageResidencyState().maybe_hugepage_backed);
  }
  CheckStats();

  DeleteVector(refill);
  EXPECT_TRUE(Delete(a));
  EXPECT_TRUE(Delete(b));
}

TEST_F(FillerTestWithSubreleaseUnbacked,
       PreCollapseBitmapsNotAppliedAfterReleaseBeforeRestore) {
  randomize_density_ = false;
  // Place a and b on distinct hugepages so treatment collapses two trackers in
  // sequence.
  PAlloc a = Allocate(Length(1));
  PAlloc b = Allocate(Length(1), /*donated=*/true);
  ASSERT_NE(a.pt, b.pt);

  // Give both trackers non-empty pre-collapse unbacked and swapped bitmaps
  // below kMaxUnbackedPagesForCollapse and kMaxSwappedPagesForCollapse so
  // Observe records those bitmaps before attempting TryUserspaceCollapse.
  FakePageFlags pageflags;
  FakeResidency residency;
  Bitmap<kMaxResidencyBits> unbacked, swapped;
  unbacked.SetRange(
      0, 2 * (kHugePageSize / kPageSize) / kPagesPerHugePage.raw_num());
  swapped.SetBit(0);
  for (const PAlloc& p : {a, b}) {
    pageflags.MarkHugePageBacked(p.p.start_addr(),
                                 /*is_hugepage_backed=*/false);
    pageflags.SetStaleBitmap(p.p.start_addr(), {});
    residency.SetUnbackedAndSwappedBitmaps(p.p.start_addr(), unbacked, swapped);
  }

  // While the second tracker is collapsing (after the first has already
  // collapsed), release the first tracker to set released_since_selected, then
  // reallocate and free its pages so they return to the backed-and-free state
  // before RestoreOne runs.
  int calls = 0;
  PageTracker* first = nullptr;
  std::vector<PAlloc> keep;
  collapse_.unlocked_hook_ = [&](Range r) {
    ++calls;
    if (calls == 1) {
      first = HugePageContaining(r.p) == a.pt->location() ? a.pt : b.pt;
      return;
    }
    EXPECT_NE(HugePageContaining(r.p), first->location());
    EXPECT_EQ(ReleasePages(kPagesPerHugePage), kPagesPerHugePage - Length(1));
    EXPECT_TRUE(first->released());
    PAlloc r1 = Allocate(kPagesPerHugePage - Length(1));
    PAlloc r2 = Allocate(kPagesPerHugePage - Length(1));
    EXPECT_FALSE(first->released());
    if (r1.pt == first) {
      EXPECT_FALSE(Delete(r1));
      keep.push_back(r2);
    } else {
      EXPECT_FALSE(Delete(r2));
      keep.push_back(r1);
    }
    EXPECT_FALSE(first->released());
  };
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  collapse_.unlocked_hook_ = nullptr;
  ASSERT_EQ(calls, 2);
  ASSERT_NE(first, nullptr);

  // Even though released_since_selected clears first's maybe_hugepage_backed
  // flag in RestoreOne so a later pass re-examines it, the pre-collapse swapped
  // and unbacked bitmaps were superseded by the collapse and must not
  // subrelease or mark unbacked the newly backed free pages on first.
  HugePageTreatmentStats stats = GetHugePageTreatmentStats();
  EXPECT_EQ(stats.collapse_attempted, NHugePages(2));
  EXPECT_EQ(stats.collapse_succeeded, NHugePages(2));
  EXPECT_EQ(stats.treated_pages_subreleased, Length(0));
  EXPECT_EQ(stats.treated_pages_unbacked_subreleased, Length(0));
  EXPECT_FALSE(first->released());
  EXPECT_EQ(first->released_pages(), Length(0));
  CheckStats();

  DeleteVector(keep);
  EXPECT_TRUE(Delete(a));
  EXPECT_TRUE(Delete(b));
}

// Makes sure that we do not collapse the pages that are already hugepage
// backed.
TEST_F(FillerTest, DontCollapseAlreadyHugepages) {
  const Length kAlloc = kPagesPerHugePage / 2;
  std::vector<PAlloc> p1 = AllocateVector(kAlloc - Length(1));
  ASSERT_TRUE(!p1.empty());
  FakePageFlags pageflags;
  FakeResidency residency;

  for (const auto& pa : p1) {
    pageflags.MarkHugePageBacked(pa.p.start_addr(),
                                 /*is_hugepage_backed=*/true);
    EXPECT_TRUE(pageflags.IsHugepageBacked(pa.p.start_addr()).value());
    Bitmap<kMaxResidencyBits> unbacked, swapped;
    residency.SetUnbackedAndSwappedBitmaps(pa.p.start_addr(), unbacked,
                                           swapped);
    pageflags.SetStaleBitmap(pa.p.start_addr(), {});
  }
  ASSERT_EQ(filler_.size(), NHugePages(1));
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);

  for (const auto& pa : p1) {
    EXPECT_FALSE(collapse_.TriedCollapse(pa.p.start_addr()));
  }
  HugePageTreatmentStats treatment_stats = GetHugePageTreatmentStats();
  EXPECT_EQ(treatment_stats.collapse_eligible, NHugePages(1));
  EXPECT_EQ(treatment_stats.collapse_attempted, NHugePages(0));
  EXPECT_EQ(treatment_stats.collapse_succeeded, NHugePages(0));
  EXPECT_EQ(treatment_stats.collapse_time_total_cycles, 0);
  EXPECT_EQ(treatment_stats.collapse_time_max_cycles, 0);
  DeleteVector(p1);
}

TEST_F(FillerTest, DontCollapseUnknownHugepages) {
  const Length kAlloc = kPagesPerHugePage / 2;
  std::vector<PAlloc> p1 = AllocateVector(kAlloc - Length(1));
  ASSERT_TRUE(!p1.empty());
  FakePageFlags pageflags;
  FakeResidency residency;

  for (const auto& pa : p1) {
    pageflags.MarkHugePageBackedUnknown(pa.p.start_addr());
    EXPECT_EQ(pageflags.IsHugepageBacked(pa.p.start_addr()), std::nullopt);
    Bitmap<kMaxResidencyBits> unbacked, swapped;
    residency.SetUnbackedAndSwappedBitmaps(pa.p.start_addr(), unbacked,
                                           swapped);
    pageflags.SetStaleBitmap(pa.p.start_addr(), {});
  }
  ASSERT_EQ(filler_.size(), NHugePages(1));
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);

  for (const auto& pa : p1) {
    EXPECT_FALSE(collapse_.TriedCollapse(pa.p.start_addr()));
  }
  HugePageTreatmentStats treatment_stats = GetHugePageTreatmentStats();
  EXPECT_EQ(treatment_stats.collapse_eligible, NHugePages(1));
  EXPECT_EQ(treatment_stats.collapse_attempted, NHugePages(0));
  EXPECT_EQ(treatment_stats.collapse_succeeded, NHugePages(0));
  EXPECT_EQ(treatment_stats.collapse_time_total_cycles, 0);
  EXPECT_EQ(treatment_stats.collapse_time_max_cycles, 0);
  DeleteVector(p1);
}

TEST_F(FillerTest, DontCollapseAlreadyCollapsed) {
  const Length kAlloc = kPagesPerHugePage / 2;
  std::vector<PAlloc> p1 = AllocateVector(kAlloc - Length(1));
  ASSERT_TRUE(!p1.empty());
  FakePageFlags pageflags;
  FakeResidency residency;
  auto check_stats = [&](HugeLength expected_eligible,
                         HugeLength expected_attempted,
                         HugeLength expected_succeeded) {
    HugePageTreatmentStats treatment_stats = GetHugePageTreatmentStats();
    EXPECT_EQ(treatment_stats.collapse_eligible, expected_eligible);
    EXPECT_EQ(treatment_stats.collapse_attempted, expected_attempted);
    EXPECT_EQ(treatment_stats.collapse_succeeded, expected_succeeded);
    EXPECT_EQ(treatment_stats.collapse_time_total_cycles, 0);
    EXPECT_EQ(treatment_stats.collapse_time_max_cycles, 0);
  };

  for (const auto& pa : p1) {
    pageflags.MarkHugePageBacked(pa.p.start_addr(),
                                 /*is_hugepage_backed=*/false);
    EXPECT_FALSE(pageflags.IsHugepageBacked(pa.p.start_addr()).value());
    Bitmap<kMaxResidencyBits> unbacked, swapped;
    residency.SetUnbackedAndSwappedBitmaps(pa.p.start_addr(), unbacked,
                                           swapped);
    pageflags.SetStaleBitmap(pa.p.start_addr(), {});
  }
  ASSERT_EQ(filler_.size(), NHugePages(1));
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  check_stats(/*expected_eligible=*/NHugePages(1),
              /*expected_attempted=*/NHugePages(1),
              /*expected_succeeded=*/NHugePages(1));

  HugePageTreatmentStats treatment_stats = GetHugePageTreatmentStats();
  EXPECT_EQ(treatment_stats.collapse_eligible, NHugePages(1));
  EXPECT_EQ(treatment_stats.collapse_attempted, NHugePages(1));
  EXPECT_EQ(treatment_stats.collapse_succeeded, NHugePages(1));

  for (const auto& pa : p1) {
    EXPECT_TRUE(collapse_.TriedCollapse(pa.p.start_addr()));
    EXPECT_EQ(collapse_.TimesCollapsed(pa.p.start_addr()), 1);
  }

  // The first collapse was successful, so the second collapse should not
  // occur.
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  for (const auto& pa : p1) {
    EXPECT_EQ(collapse_.TimesCollapsed(pa.p.start_addr()), 1);
  }
  check_stats(/*expected_eligible=*/NHugePages(1),
              /*expected_attempted=*/NHugePages(1),
              /*expected_succeeded=*/NHugePages(1));
  DeleteVector(p1);
}

// A tracker recorded as hugepage backed is trusted for kRecordInterval and
// then re-observed when re-observation is enabled, recording the split or
// collapsing it in the same pass.
TEST_F(FillerTest, ReobservesStaleHugepageBackedTracker) {
  randomize_density_ = false;
  reobserve_hugepage_backed_ = ReobserveHugepageBacked::kDisabled;

  std::vector<PAlloc> p1 = AllocateVector(kPagesPerHugePage / 2 - Length(1));
  ASSERT_TRUE(!p1.empty());
  ASSERT_EQ(filler_.size(), NHugePages(1));
  PageTracker* pt = p1.front().pt;
  void* addr = pt->location().start_addr();

  FakePageFlags pageflags;
  FakeResidency residency;
  MarkHugePageBackedInResidency(*pt, pageflags, residency);
  Bitmap<kMaxResidencyBits> unbacked, swapped;
  unbacked.SetRange(/*index=*/0, /*n=*/8);
  residency.SetUnbackedAndSwappedBitmaps(addr, unbacked, swapped);

  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  const PageTracker::HugePageResidencyState initial = GetResidencyState(*pt);
  EXPECT_TRUE(initial.entry_valid);
  EXPECT_TRUE(initial.maybe_hugepage_backed);
  EXPECT_FALSE(collapse_.TriedCollapse(addr));

  // With re-observation disabled, a stale hugepage-backed record is retained
  // without querying pageflags or attempting collapse.
  pageflags.MarkHugePageBacked(addr, /*is_hugepage_backed=*/false);
  FakeClock::Advance(kRecordInterval + absl::Seconds(1));
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  EXPECT_EQ(GetResidencyState(*pt).record_time, initial.record_time);
  EXPECT_TRUE(GetResidencyState(*pt).maybe_hugepage_backed);
  EXPECT_FALSE(collapse_.TriedCollapse(addr));
  EXPECT_EQ(GetHugePageTreatmentStats().collapse_eligible, NHugePages(1));

  // Enable re-observation at runtime with collapse disabled: the pass records
  // the split and its unbacked bitmap without attempting collapse.
  reobserve_hugepage_backed_ = ReobserveHugepageBacked::kEnabled;

  TreatHugepageTrackers(EnableCollapse::kDisabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  PageTracker::HugePageResidencyState split_state = GetResidencyState(*pt);
  EXPECT_TRUE(split_state.entry_valid);
  EXPECT_FALSE(split_state.maybe_hugepage_backed);
  EXPECT_FALSE(split_state.unbacked.IsZero());
  EXPECT_FALSE(collapse_.TriedCollapse(addr));

  // Re-record the tracker as hugepage-backed. Once that record ages past
  // kRecordInterval, re-observing it while still hugepage-backed refreshes its
  // record_time without attempting collapse, so a subsequent split within the
  // refreshed kRecordInterval window is still trusted as fresh.
  pageflags.MarkHugePageBacked(addr, /*is_hugepage_backed=*/true);
  FakeClock::Advance(kRecordInterval + absl::Seconds(1));
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  const double backed_record_time = GetResidencyState(*pt).record_time;
  EXPECT_TRUE(GetResidencyState(*pt).maybe_hugepage_backed);
  EXPECT_FALSE(collapse_.TriedCollapse(addr));

  FakeClock::Advance(kRecordInterval + absl::Seconds(1));
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  EXPECT_GT(GetResidencyState(*pt).record_time, backed_record_time);
  EXPECT_TRUE(GetResidencyState(*pt).maybe_hugepage_backed);
  EXPECT_FALSE(collapse_.TriedCollapse(addr));
  EXPECT_EQ(GetHugePageTreatmentStats().collapse_eligible, NHugePages(3));

  pageflags.MarkHugePageBacked(addr, /*is_hugepage_backed=*/false);
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  EXPECT_TRUE(GetResidencyState(*pt).maybe_hugepage_backed);
  EXPECT_FALSE(collapse_.TriedCollapse(addr));
  EXPECT_EQ(GetHugePageTreatmentStats().collapse_eligible, NHugePages(3));

  // Once the refreshed record is stale, the pass re-observes the tracker, finds
  // the split, and collapses it in the same pass.
  FakeClock::Advance(kRecordInterval + absl::Seconds(1));
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  EXPECT_TRUE(collapse_.TriedCollapse(addr));
  EXPECT_EQ(collapse_.TimesCollapsed(addr), 1);
  EXPECT_TRUE(GetResidencyState(*pt).maybe_hugepage_backed);
  HugePageTreatmentStats stats = GetHugePageTreatmentStats();
  EXPECT_EQ(stats.collapse_eligible, NHugePages(4));
  EXPECT_EQ(stats.collapse_attempted, NHugePages(1));
  EXPECT_EQ(stats.collapse_succeeded, NHugePages(1));

  // If a concurrent ReleasePages unbacks and refills the tracker while
  // pageheap_lock is dropped during re-observation, Restore must not assert or
  // overwrite the broken state with maybe_hugepage_backed = true.
  pageflags.MarkHugePageBacked(addr, /*is_hugepage_backed=*/true);
  FakeClock::Advance(kRecordInterval + absl::Seconds(1));
  std::optional<PAlloc> refill;
  pageflags.unlocked_hook_ = [&](const void*) {
    const Length free_pages =
        kPagesPerHugePage - (kPagesPerHugePage / 2 - Length(1));
    EXPECT_EQ(ReleasePages(kPagesPerHugePage), free_pages);
    EXPECT_TRUE(pt->released());
    refill = Allocate(free_pages);
    EXPECT_FALSE(pt->released());
  };
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  pageflags.unlocked_hook_ = nullptr;
  ASSERT_TRUE(refill.has_value());
  EXPECT_FALSE(GetResidencyState(*pt).maybe_hugepage_backed);

  EXPECT_FALSE(Delete(*refill));
  DeleteVector(p1);
}

// Checks that the anonymous VMA name is being recorded correctly for the
// sampled tracker.
TEST_F(FillerTest, SetAnonVmaName) {
  FakePageFlags pageflags;
  FakeResidency residency;
  SpanAllocInfo info;
  info.objects_per_span = 256;
  info.density = AccessDensityPrediction::kDense;
  PAlloc p = AllocateWithSpanAllocInfo(Length(1), info);
  p.pt->SetTagState({.sampled_for_tagging = true});
  pageflags.MarkHugePageBacked(p.pt->location().start_addr(), true);
  set_anon_vma_name_.SetExpectedName(
      "tcmalloc_region_NORMAL_pg_8192_lfr_240_na_0_no_256_d_1_r_0_a_1");

  FakeClock::Advance(absl::Minutes(10));
  TreatHugepageTrackers(EnableCollapse::kDisabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  EXPECT_EQ(set_anon_vma_name_.TimesCalled(), 1);

  // Advance clock by 10 seconds, which is not enough to sample the tracker
  // again.
  FakeClock::Advance(absl::Seconds(10));
  TreatHugepageTrackers(EnableCollapse::kDisabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  EXPECT_EQ(set_anon_vma_name_.TimesCalled(), 1);

  // Allocate and advance.  nobjects should round up.
  info.objects_per_span = 128;
  PAlloc p2 = AllocateWithSpanAllocInfo(Length(1), info);

  set_anon_vma_name_.SetExpectedName(
      "tcmalloc_region_NORMAL_pg_8192_lfr_240_na_0_no_512_d_1_r_0_a_1");

  FakeClock::Advance(absl::Minutes(10));
  TreatHugepageTrackers(EnableCollapse::kDisabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  EXPECT_EQ(set_anon_vma_name_.TimesCalled(), 2);

  // Advance without new allocations so the age bucket increases (3h10m -> a_2).
  set_anon_vma_name_.SetExpectedName(
      "tcmalloc_region_NORMAL_pg_8192_lfr_240_na_0_no_512_d_1_r_0_a_2");
  FakeClock::Advance(absl::Hours(3));
  TreatHugepageTrackers(EnableCollapse::kDisabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  EXPECT_EQ(set_anon_vma_name_.TimesCalled(), 3);

  // Allocate and advance. nobjects should remain unchanged and age bucket
  // resets to a_1 (10m since p3).
  PAlloc p3 = AllocateWithSpanAllocInfo(Length(1), info);
  set_anon_vma_name_.SetExpectedName(
      "tcmalloc_region_NORMAL_pg_8192_lfr_240_na_0_no_512_d_1_r_0_a_1");

  FakeClock::Advance(absl::Minutes(10));
  TreatHugepageTrackers(EnableCollapse::kDisabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  EXPECT_EQ(set_anon_vma_name_.TimesCalled(), 4);

  set_anon_vma_name_.SetExpectedName("tcmalloc_region_NORMAL");
  Delete(p);
  Delete(p2);
  Delete(p3);
  EXPECT_EQ(set_anon_vma_name_.TimesCalled(), 5);
}

// Checks that we collapse hugepages that are eligible to be collapsed.
TEST_F(FillerTest, CollapseHugepages) {
  const Length kAlloc = kPagesPerHugePage / 2;
  std::vector<PAlloc> p1 = AllocateVector(kAlloc - Length(1));
  ASSERT_TRUE(!p1.empty());

  FakePageFlags pageflags;
  FakeResidency residency;
  for (const auto& pa : p1) {
    pageflags.MarkHugePageBacked(pa.p.start_addr(),
                                 /*is_hugepage_backed=*/false);
    EXPECT_FALSE(pageflags.IsHugepageBacked(pa.p.start_addr()).value());

    Bitmap<kMaxResidencyBits> unbacked, swapped;
    unbacked.SetRange(/*index=*/0, /*n=*/1);
    swapped.SetRange(/*index=*/0, /*n=*/1);
    residency.SetUnbackedAndSwappedBitmaps(pa.p.start_addr(), unbacked,
                                           swapped);
    pageflags.SetStaleBitmap(pa.p.start_addr(), {});
  }

  ASSERT_EQ(filler_.size(), NHugePages(1));
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  for (const auto& pa : p1) {
    EXPECT_TRUE(collapse_.TriedCollapse(pa.p.start_addr()));
    EXPECT_EQ(collapse_.TimesCollapsed(pa.p.start_addr()), 1);
  }
  HugePageTreatmentStats treatment_stats = GetHugePageTreatmentStats();
  EXPECT_EQ(treatment_stats.collapse_eligible, NHugePages(1));
  EXPECT_EQ(treatment_stats.collapse_attempted, NHugePages(1));
  EXPECT_EQ(treatment_stats.collapse_succeeded, NHugePages(1));

  DeleteVector(p1);
}

// Checks that we do not collapse hugepages that are not eligible to be
// collapsed.
TEST_F(FillerTest, DontCollapseHugepages) {
  const Length kAlloc = kPagesPerHugePage / 2;

  auto test_collapse = [&](size_t total_unbacked, size_t total_swapped) {
    std::vector<PAlloc> p1 = AllocateVector(kAlloc - Length(1));
    ASSERT_TRUE(!p1.empty());

    FakePageFlags pageflags;
    FakeResidency residency;
    for (const auto& pa : p1) {
      pageflags.MarkHugePageBacked(pa.p.start_addr(),
                                   /*is_hugepage_backed=*/false);
      EXPECT_FALSE(pageflags.IsHugepageBacked(pa.p.start_addr()).value());

      Bitmap<kMaxResidencyBits> unbacked, swapped;
      unbacked.SetRange(/*index=*/0, total_unbacked);
      swapped.SetRange(/*index=*/0, total_swapped);
      residency.SetUnbackedAndSwappedBitmaps(pa.p.start_addr(), unbacked,
                                             swapped);
      pageflags.SetStaleBitmap(pa.p.start_addr(), {});
    }

    ASSERT_EQ(filler_.size(), NHugePages(1));
    TreatHugepageTrackers(EnableCollapse::kEnabled,
                          EnableUnfilteredCollapse::kDisabled, &pageflags,
                          &residency);
    for (const auto& pa : p1) {
      EXPECT_FALSE(collapse_.TriedCollapse(pa.p.start_addr()));
    }

    DeleteVector(p1);
  };

  for (auto unbacked : {kMaxResidencyBits / 2, kMaxResidencyBits}) {
    for (auto swapped : {kMaxResidencyBits / 2, kMaxResidencyBits}) {
      test_collapse(unbacked, swapped);
    }
  }

  HugePageTreatmentStats treatment_stats = GetHugePageTreatmentStats();
  EXPECT_EQ(treatment_stats.collapse_eligible, NHugePages(4));
  EXPECT_EQ(treatment_stats.collapse_attempted, NHugePages(0));
  EXPECT_EQ(treatment_stats.collapse_succeeded, NHugePages(0));
  EXPECT_EQ(treatment_stats.collapse_time_total_cycles, 0);
  EXPECT_EQ(treatment_stats.collapse_time_max_cycles, 0);
}

// Checks that, when unfiltered collapse is enabled, we do collapse hugepages
// that are generally not eligible for collapse.
TEST_F(FillerTest, CollapseHugepagesDueToUnfilteredCollapse) {
  const Length kAlloc = kPagesPerHugePage / 2;

  auto test_collapse = [&](size_t total_unbacked, size_t total_swapped) {
    std::vector<PAlloc> p1 = AllocateVector(kAlloc - Length(1));
    ASSERT_TRUE(!p1.empty());

    FakePageFlags pageflags;
    FakeResidency residency;
    for (const auto& pa : p1) {
      pageflags.MarkHugePageBacked(pa.p.start_addr(),
                                   /*is_hugepage_backed=*/false);
      EXPECT_FALSE(pageflags.IsHugepageBacked(pa.p.start_addr()).value());

      Bitmap<kMaxResidencyBits> unbacked, swapped;
      if (total_unbacked > 0) unbacked.SetRange(/*index=*/0, total_unbacked);
      if (total_swapped > 0) swapped.SetRange(/*index=*/0, total_swapped);
      residency.SetUnbackedAndSwappedBitmaps(pa.p.start_addr(), unbacked,
                                             swapped);
      pageflags.SetStaleBitmap(pa.p.start_addr(), {});
    }

    ASSERT_EQ(filler_.size(), NHugePages(1));

    TreatHugepageTrackers(EnableCollapse::kEnabled,
                          EnableUnfilteredCollapse::kEnabled, &pageflags,
                          &residency);
    for (const auto& pa : p1) {
      EXPECT_TRUE(collapse_.TriedCollapse(pa.p.start_addr()));
    }

    DeleteVector(p1);
  };

  for (auto unbacked : {kMaxResidencyBits, kMaxResidencyBits / 2, size_t{0}}) {
    for (auto swapped : {kMaxResidencyBits, kMaxResidencyBits / 2, size_t{0}}) {
      test_collapse(unbacked, swapped);
    }
  }

  HugePageTreatmentStats treatment_stats = GetHugePageTreatmentStats();
  EXPECT_EQ(treatment_stats.collapse_eligible, NHugePages(9));
  EXPECT_EQ(treatment_stats.collapse_attempted, NHugePages(9));
  EXPECT_EQ(treatment_stats.collapse_succeeded, NHugePages(9));
  EXPECT_EQ(treatment_stats.collapse_time_total_cycles, 0);
  EXPECT_EQ(treatment_stats.collapse_time_max_cycles, 0);
}

TEST_F(FillerTest, CollapseLatency) {
  const Length kAlloc = kPagesPerHugePage / 2;
  std::vector<PAlloc> p1 = AllocateVector(kAlloc - Length(1));
  ASSERT_TRUE(!p1.empty());

  FakePageFlags pageflags;
  FakeResidency residency;
  for (const auto& pa : p1) {
    pageflags.MarkHugePageBacked(pa.p.start_addr(),
                                 /*is_hugepage_backed=*/false);
    EXPECT_FALSE(pageflags.IsHugepageBacked(pa.p.start_addr()).value());

    Bitmap<kMaxResidencyBits> unbacked, swapped;
    unbacked.SetRange(/*index=*/0, /*n=*/1);
    swapped.SetRange(/*index=*/0, /*n=*/1);
    residency.SetUnbackedAndSwappedBitmaps(pa.p.start_addr(), unbacked,
                                           swapped);
    pageflags.SetStaleBitmap(pa.p.start_addr(), {});
  }

  ASSERT_EQ(filler_.size(), NHugePages(1));

  HugePageTreatmentStats treatment_stats = GetHugePageTreatmentStats();
  EXPECT_EQ(treatment_stats.collapse_time_total_cycles, 0);
  EXPECT_EQ(treatment_stats.collapse_time_max_cycles, 0);

  const absl::Duration latency = absl::Microseconds(100);
  collapse_.SetLatency(latency);
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  for (const auto& pa : p1) {
    EXPECT_TRUE(collapse_.TriedCollapse(pa.p.start_addr()));
    EXPECT_EQ(collapse_.TimesCollapsed(pa.p.start_addr()), 1);
  }
  treatment_stats = GetHugePageTreatmentStats();
  EXPECT_EQ(treatment_stats.collapse_eligible, NHugePages(1));
  EXPECT_EQ(treatment_stats.collapse_attempted, NHugePages(1));
  EXPECT_EQ(treatment_stats.collapse_succeeded, NHugePages(1));
  EXPECT_EQ(treatment_stats.collapse_time_total_cycles,
            absl::ToDoubleSeconds(latency) * FakeClock::freq());
  EXPECT_EQ(treatment_stats.collapse_time_max_cycles,
            absl::ToDoubleSeconds(latency) * FakeClock::freq());

  DeleteVector(p1);
}

// Test that collapse mechanism backs off as soon as it encounters the first
// operation with a high latency.
TEST_F(FillerTest, EarlyBackoff) {
  const Length kAlloc = kPagesPerHugePage - Length(1);

  collapse_.SetLatency(kMaxCollapseLatencyThreshold + absl::Milliseconds(1));

  SpanAllocInfo info;
  info.objects_per_span = 1;
  info.density = AccessDensityPrediction::kSparse;
  std::vector<PAlloc> p1 = AllocateVectorWithSpanAllocInfo(kAlloc, info);
  std::vector<PAlloc> p2 =
      AllocateVectorWithSpanAllocInfo(kAlloc - Length(1), info);
  ASSERT_TRUE(!p1.empty());
  ASSERT_TRUE(!p2.empty());

  FakePageFlags pageflags;
  FakeResidency residency;
  for (const auto& pa : p1) {
    pageflags.MarkHugePageBacked(pa.p.start_addr(),
                                 /*is_hugepage_backed=*/false);
    EXPECT_FALSE(pageflags.IsHugepageBacked(pa.p.start_addr()).value());

    Bitmap<kMaxResidencyBits> unbacked, swapped;
    unbacked.SetRange(/*index=*/0, /*n=*/1);
    swapped.SetRange(/*index=*/0, /*n=*/1);
    residency.SetUnbackedAndSwappedBitmaps(pa.p.start_addr(), unbacked,
                                           swapped);
    pageflags.SetStaleBitmap(pa.p.start_addr(), {});
  }

  // Allocate a second hugepage with longer free range than p1. This ensures
  // collapse mechanism will first attempt to collapse p1, and then p2.
  for (const auto& pa : p2) {
    pageflags.MarkHugePageBacked(pa.p.start_addr(),
                                 /*is_hugepage_backed=*/false);
    EXPECT_FALSE(pageflags.IsHugepageBacked(pa.p.start_addr()).value());

    Bitmap<kMaxResidencyBits> unbacked, swapped;
    unbacked.SetRange(/*index=*/0, /*n=*/1);
    swapped.SetRange(/*index=*/0, /*n=*/1);
    residency.SetUnbackedAndSwappedBitmaps(pa.p.start_addr(), unbacked,
                                           swapped);
    pageflags.SetStaleBitmap(pa.p.start_addr(), {});
  }

  ASSERT_EQ(filler_.size(), NHugePages(2));

  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);

  // As latency of each collapse is high, p1 should have been collapsed, but
  // p2 should have been skipped.
  for (const auto& pa : p1) {
    EXPECT_TRUE(collapse_.TriedCollapse(pa.p.start_addr()));
    EXPECT_EQ(collapse_.TimesCollapsed(pa.p.start_addr()), 1);
  }

  for (const auto& pa : p2) {
    EXPECT_FALSE(collapse_.TriedCollapse(pa.p.start_addr()));
    EXPECT_EQ(collapse_.TimesCollapsed(pa.p.start_addr()), 0);
  }

  HugePageTreatmentStats treatment_stats = GetHugePageTreatmentStats();
  EXPECT_EQ(treatment_stats.collapse_eligible, NHugePages(2));
  EXPECT_EQ(treatment_stats.collapse_attempted, NHugePages(1));
  EXPECT_EQ(treatment_stats.collapse_succeeded, NHugePages(1));

  DeleteVector(p1);
  DeleteVector(p2);
}

// Tests that, due to increased collapse latency, we exponentially backoff from
// collapse.
TEST_F(FillerTest, BackoffFromCollapse) {
  const Length kAlloc = kPagesPerHugePage / 2;

  constexpr size_t kMaxBackoffDelay =
      HugePageFiller<PageTracker>::kMaxBackoffDelay;
  bool expect_collapse = true;
  HugeLength expected_collapse_count;
  int backoff_count = 0;
  int max_backoff = 1;
  int expected_collapse_intervals_skipped = 0;
  absl::Duration total_latency = absl::ZeroDuration();
  for (absl::Duration latency : {absl::Seconds(1), absl::Milliseconds(1)}) {
    collapse_.SetLatency(latency);
    bool backoff_increase = latency == absl::Seconds(1);
    while (true) {
      std::vector<PAlloc> p1 = AllocateVector(kAlloc - Length(1));
      ASSERT_TRUE(!p1.empty());

      FakePageFlags pageflags;
      FakeResidency residency;
      for (const auto& pa : p1) {
        pageflags.MarkHugePageBacked(pa.p.start_addr(),
                                     /*is_hugepage_backed=*/false);
        EXPECT_FALSE(pageflags.IsHugepageBacked(pa.p.start_addr()).value());

        Bitmap<kMaxResidencyBits> unbacked, swapped;
        unbacked.SetRange(/*index=*/0, /*n=*/1);
        swapped.SetRange(/*index=*/0, /*n=*/1);
        residency.SetUnbackedAndSwappedBitmaps(pa.p.start_addr(), unbacked,
                                               swapped);
        pageflags.SetStaleBitmap(pa.p.start_addr(), {});
      }

      ASSERT_EQ(filler_.size(), NHugePages(1));

      TreatHugepageTrackers(EnableCollapse::kEnabled,
                            EnableUnfilteredCollapse::kDisabled, &pageflags,
                            &residency);
      // We exponentially backoff from collapse, depending on the latency.
      // If the latency is high, increase max_backoff periodically. In case it
      // is low, periodically decrease max_backoff.
      ++backoff_count;
      expect_collapse = backoff_count >= max_backoff;
      if (expect_collapse) {
        expected_collapse_count += NHugePages(1);
        max_backoff = backoff_increase
                          ? std::min<size_t>(max_backoff * 2, kMaxBackoffDelay)
                          : std::max<size_t>(max_backoff / 2, 1);
        backoff_count = 0;
      } else {
        ++expected_collapse_intervals_skipped;
      }

      for (const auto& pa : p1) {
        EXPECT_EQ(collapse_.TriedCollapse(pa.p.start_addr()), expect_collapse);
        EXPECT_EQ(collapse_.TimesCollapsed(pa.p.start_addr()),
                  expect_collapse ? 1 : 0);
      }
      HugePageTreatmentStats treatment_stats = GetHugePageTreatmentStats();
      EXPECT_EQ(treatment_stats.collapse_eligible, expected_collapse_count);
      EXPECT_EQ(treatment_stats.collapse_attempted, expected_collapse_count);
      EXPECT_EQ(treatment_stats.collapse_succeeded, expected_collapse_count);
      EXPECT_EQ(treatment_stats.collapse_intervals_skipped,
                expected_collapse_intervals_skipped);
      total_latency += expect_collapse ? latency : absl::ZeroDuration();
      EXPECT_EQ(treatment_stats.collapse_time_total_cycles,
                absl::ToDoubleSeconds(total_latency) * FakeClock::freq());
      EXPECT_EQ(treatment_stats.collapse_time_max_cycles,
                absl::ToDoubleSeconds(absl::Seconds(1)) * FakeClock::freq());

      DeleteVector(p1);
      if (backoff_increase && max_backoff >= kMaxBackoffDelay) break;
      if (!backoff_increase && max_backoff <= 1) break;
    }
  }
}

// Don't collapse pages that are released.
TEST_F(FillerTest, DontCollapseReleasedPages) {
  const Length kAlloc = kPagesPerHugePage / 2;
  std::vector<PAlloc> p1 = AllocateVector(kAlloc);
  std::vector<PAlloc> p2 =
      AllocateVectorWithSpanAllocInfo(kAlloc, p1.front().span_alloc_info);
  ASSERT_TRUE(!p1.empty());
  ASSERT_TRUE(!p2.empty());

  FakePageFlags pageflags;
  FakeResidency residency;
  for (const auto& pa : p1) {
    pageflags.MarkHugePageBacked(pa.p.start_addr(),
                                 /*is_hugepage_backed=*/false);
    EXPECT_FALSE(pageflags.IsHugepageBacked(pa.p.start_addr()).value());

    Bitmap<kMaxResidencyBits> unbacked, swapped;
    unbacked.SetRange(/*index=*/0, kMaxResidencyBits / 2);
    swapped.SetRange(/*index=*/0, kMaxResidencyBits / 2);
    residency.SetUnbackedAndSwappedBitmaps(pa.p.start_addr(), unbacked,
                                           swapped);
    pageflags.SetStaleBitmap(pa.p.start_addr(), {});
  }

  DeleteVector(p2);
  EXPECT_EQ(ReleasePartialPages(kAlloc), kAlloc);
  ASSERT_EQ(filler_.unmapped_pages(), kAlloc);
  ASSERT_TRUE(AllReleased(p2));

  ASSERT_EQ(filler_.size(), NHugePages(1));
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);

  HugePageTreatmentStats treatment_stats = GetHugePageTreatmentStats();
  EXPECT_EQ(treatment_stats.collapse_eligible, NHugePages(1));
  EXPECT_EQ(treatment_stats.collapse_attempted, NHugePages(0));
  EXPECT_EQ(treatment_stats.collapse_succeeded, NHugePages(0));
  EXPECT_EQ(treatment_stats.collapse_time_total_cycles, 0);
  EXPECT_EQ(treatment_stats.collapse_time_max_cycles, 0);
  for (const auto& pa : p1) {
    EXPECT_FALSE(collapse_.TriedCollapse(pa.p.start_addr()));
  }

  DeleteVector(p1);
}

TEST_F(FillerTest, CollapseFailure) {
  const Length kAlloc = kPagesPerHugePage / 2;
  std::vector<PAlloc> p1 = AllocateVector(kAlloc - Length(1));
  ASSERT_TRUE(!p1.empty());
  collapse_.SetSuccess(/*success=*/false);
  collapse_.SetErrorNumber(EINVAL);

  auto check_stats = [&](HugeLength expected_eligible,
                         HugeLength expected_attempted,
                         HugeLength expected_succeeded,
                         CollapseErrorType error_type, int error_count) {
    HugePageTreatmentStats treatment_stats = GetHugePageTreatmentStats();
    EXPECT_EQ(treatment_stats.collapse_eligible, expected_eligible);
    EXPECT_EQ(treatment_stats.collapse_attempted, expected_attempted);
    EXPECT_EQ(treatment_stats.collapse_succeeded, expected_succeeded);
    EXPECT_EQ(treatment_stats.collapse_errors[static_cast<int>(error_type)],
              error_count);
    EXPECT_EQ(treatment_stats.collapse_time_total_cycles, 0);
    EXPECT_EQ(treatment_stats.collapse_time_max_cycles, 0);
  };

  FakePageFlags pageflags;
  FakeResidency residency;
  for (const auto& pa : p1) {
    pageflags.MarkHugePageBacked(pa.p.start_addr(),
                                 /*is_hugepage_backed=*/false);
    EXPECT_FALSE(pageflags.IsHugepageBacked(pa.p.start_addr()).value());

    Bitmap<kMaxResidencyBits> unbacked, swapped;
    unbacked.SetRange(/*index=*/0, 1);
    residency.SetUnbackedAndSwappedBitmaps(pa.p.start_addr(), unbacked,
                                           swapped);
    pageflags.SetStaleBitmap(pa.p.start_addr(), {});
  }
  ASSERT_EQ(filler_.size(), NHugePages(1));
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  for (const auto& pa : p1) {
    EXPECT_TRUE(collapse_.TriedCollapse(pa.p.start_addr()));
    EXPECT_EQ(collapse_.TimesCollapsed(pa.p.start_addr()), 1);
  }

  check_stats(/*expected_eligible=*/NHugePages(1),
              /*expected_attempted=*/NHugePages(1),
              /*expected_succeeded=*/NHugePages(0), CollapseErrorType::kEInval,
              /*error_count=*/1);

  FakeClock::Advance(absl::Minutes(10));
  collapse_.SetErrorNumber(ENOMEM);
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  check_stats(/*expected_eligible=*/NHugePages(2),
              /*expected_attempted=*/NHugePages(2),
              /*expected_succeeded=*/NHugePages(0), CollapseErrorType::kENoMem,
              /*error_count=*/1);

  FakeClock::Advance(absl::Minutes(10));
  collapse_.SetErrorNumber(EBUSY);
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  check_stats(/*expected_eligible=*/NHugePages(3),
              /*expected_attempted=*/NHugePages(3),
              /*expected_succeeded=*/NHugePages(0), CollapseErrorType::kEBusy,
              /*error_count=*/1);

  FakeClock::Advance(absl::Minutes(10));
  collapse_.SetErrorNumber(EAGAIN);
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  check_stats(/*expected_eligible=*/NHugePages(4),
              /*expected_attempted=*/NHugePages(4),
              /*expected_succeeded=*/NHugePages(0), CollapseErrorType::kEAgain,
              /*error_count=*/1);

  FakeClock::Advance(absl::Minutes(10));
  collapse_.SetErrorNumber(EACCES);
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  check_stats(/*expected_eligible=*/NHugePages(5),
              /*expected_attempted=*/NHugePages(5),
              /*expected_succeeded=*/NHugePages(0), CollapseErrorType::kEAcces,
              /*error_count=*/1);

  FakeClock::Advance(absl::Minutes(10));
  collapse_.SetErrorNumber(EFAULT);
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  check_stats(/*expected_eligible=*/NHugePages(6),
              /*expected_attempted=*/NHugePages(6),
              /*expected_succeeded=*/NHugePages(0), CollapseErrorType::kEFault,
              /*error_count=*/1);

  FakeClock::Advance(absl::Minutes(10));
  collapse_.SetErrorNumber(0);
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  check_stats(/*expected_eligible=*/NHugePages(7),
              /*expected_attempted=*/NHugePages(7),
              /*expected_succeeded=*/NHugePages(0),
              CollapseErrorType::kRejected, /*error_count=*/1);

  FakeClock::Advance(absl::Minutes(10));
  collapse_.SetErrorNumber(ENOSYS);
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  check_stats(/*expected_eligible=*/NHugePages(8),
              /*expected_attempted=*/NHugePages(8),
              /*expected_succeeded=*/NHugePages(0), CollapseErrorType::kOther,
              /*error_count=*/1);

  DeleteVector(p1);
}

TEST_F(FillerTest, CollapseFailureOnReleasedTrackerReportsRejected) {
  SpanAllocInfo info = {1, AccessDensityPrediction::kSparse};
  PAlloc p_keep = AllocateWithSpanAllocInfo(Length(1), info);
  PAlloc p_release = AllocateWithSpanAllocInfo(Length(1), info);
  PAlloc p_free_backed = AllocateWithSpanAllocInfo(Length(1), info);
  HugePage hp = HugePageContaining(p_keep.p);
  ASSERT_EQ(HugePageContaining(p_release.p), hp);
  ASSERT_EQ(HugePageContaining(p_free_backed.p), hp);

  // Free a span, subrelease it, and then free a second span so the tracker has
  // both released and backed free pages (entering
  // regular_alloc_partial_released_).
  Delete(p_release);
  ReleasePages(p_release.n);
  Delete(p_free_backed);

  FakePageFlags pageflags;
  FakeResidency residency;
  pageflags.MarkHugePageBacked(hp.start_addr(), /*is_hugepage_backed=*/false);
  Bitmap<kMaxResidencyBits> unbacked, swapped;
  unbacked.SetRange(/*index=*/0, 1);
  residency.SetUnbackedAndSwappedBitmaps(hp.start_addr(), unbacked, swapped);
  pageflags.SetStaleBitmap(hp.start_addr(), {});

  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  EXPECT_FALSE(collapse_.TriedCollapse(hp.start_addr()));

  HugePageTreatmentStats treatment_stats = GetHugePageTreatmentStats();
  EXPECT_EQ(treatment_stats.collapse_attempted, NHugePages(1));
  EXPECT_EQ(treatment_stats.collapse_succeeded, NHugePages(0));
  EXPECT_EQ(
      treatment_stats
          .collapse_errors[static_cast<size_t>(CollapseErrorType::kRejected)],
      1);
  EXPECT_EQ(
      treatment_stats
          .collapse_errors[static_cast<size_t>(CollapseErrorType::kEBusy)],
      0);
  EXPECT_EQ(
      treatment_stats
          .collapse_errors[static_cast<size_t>(CollapseErrorType::kOther)],
      0);

  Delete(p_keep);
}

// Tests that the pages are revisited periodically (after the clock threshold
// expires), if the collapse wasn't successful before.
TEST_F(FillerTest, CollapseClock) {
  const Length kAlloc = kPagesPerHugePage / 2;
  std::vector<PAlloc> p1 = AllocateVector(kAlloc - Length(1));
  ASSERT_TRUE(!p1.empty());
  // Sets up collapse for failure. This is because we want to test the case
  // where we want to try collapse multiple times after the clock expires.
  collapse_.SetSuccess(/*success=*/false);

  auto check_stats = [&](HugeLength expected_eligible,
                         HugeLength expected_attempted,
                         HugeLength expected_succeeded) {
    HugePageTreatmentStats treatment_stats = GetHugePageTreatmentStats();
    EXPECT_EQ(treatment_stats.collapse_eligible, expected_eligible);
    EXPECT_EQ(treatment_stats.collapse_attempted, expected_attempted);
    EXPECT_EQ(treatment_stats.collapse_succeeded, expected_succeeded);
  };

  FakePageFlags pageflags;
  FakeResidency residency;
  for (const auto& pa : p1) {
    pageflags.MarkHugePageBacked(pa.p.start_addr(),
                                 /*is_hugepage_backed=*/false);
    EXPECT_FALSE(pageflags.IsHugepageBacked(pa.p.start_addr()).value());

    Bitmap<kMaxResidencyBits> unbacked, swapped;
    unbacked.SetRange(/*index=*/0, 1);
    residency.SetUnbackedAndSwappedBitmaps(pa.p.start_addr(), unbacked,
                                           swapped);
    pageflags.SetStaleBitmap(pa.p.start_addr(), {});
  }
  ASSERT_EQ(filler_.size(), NHugePages(1));
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  for (const auto& pa : p1) {
    EXPECT_TRUE(collapse_.TriedCollapse(pa.p.start_addr()));
    EXPECT_EQ(collapse_.TimesCollapsed(pa.p.start_addr()), 1);
  }
  check_stats(/*expected_eligible=*/NHugePages(1),
              /*expected_attempted=*/NHugePages(1),
              /*expected_succeeded=*/NHugePages(0));

  FakeClock::Advance(absl::Seconds(1));
  for (const auto& pa : p1) {
    pageflags.MarkHugePageBacked(pa.p.start_addr(),
                                 /*is_hugepage_backed=*/false);
    EXPECT_FALSE(pageflags.IsHugepageBacked(pa.p.start_addr()).value());
  }

  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  for (const auto& pa : p1) {
    EXPECT_TRUE(collapse_.TriedCollapse(pa.p.start_addr()));
    EXPECT_EQ(collapse_.TimesCollapsed(pa.p.start_addr()), 1);
  }
  check_stats(/*expected_eligible=*/NHugePages(1),
              /*expected_attempted=*/NHugePages(1),
              /*expected_succeeded=*/NHugePages(0));

  FakeClock::Advance(absl::Minutes(10));
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  for (const auto& pa : p1) {
    EXPECT_TRUE(collapse_.TriedCollapse(pa.p.start_addr()));
    EXPECT_EQ(collapse_.TimesCollapsed(pa.p.start_addr()), 2);
  }
  check_stats(/*expected_eligible=*/NHugePages(2),
              /*expected_attempted=*/NHugePages(2),
              /*expected_succeeded=*/NHugePages(0));

  DeleteVector(p1);
}

// This test confirms that when enable_subrelease_unbacked is set to true,
// unbacked native pages on non-hugepage-backed trackers are marked as
// subreleased and treatment statistics are updated accordingly.
TEST_F(FillerTestWithSubreleaseUnbacked, SubreleaseUnbackedPages) {
  randomize_density_ = false;
  const Length kAlloc = kPagesPerHugePage - Length(1);
  std::vector<PAlloc> p1 = AllocateVector(kAlloc);
  ASSERT_TRUE(!p1.empty());

  FakePageFlags pageflags;
  FakeResidency residency;
  for (const auto& pa : p1) {
    pageflags.MarkHugePageBacked(pa.p.start_addr(),
                                 /*is_hugepage_backed=*/false);
    Bitmap<kMaxResidencyBits> unbacked, swapped;
    unbacked.SetRange(0, kMaxResidencyBits);
    residency.SetUnbackedAndSwappedBitmaps(pa.p.start_addr(), unbacked,
                                           swapped);
    pageflags.SetStaleBitmap(pa.p.start_addr(), {});
  }

  TreatHugepageTrackers(EnableCollapse::kDisabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  EXPECT_EQ(filler_.subrelease_stats().total_pages_subreleased, Length(1));
  EXPECT_EQ(GetHugePageTreatmentStats().treated_pages_unbacked_subreleased,
            Length(1));
  std::string buffer = PrintToString(1024 * 1024, [&](Printer& printer) {
    PageHeapSpinLockHolder l;
    filler_.Print(printer, true, pageflags);
  });
  EXPECT_THAT(buffer, testing::HasSubstr(
                          "HugePageFiller: In the previous treatment "
                          "interval, marked 1 unbacked pages as subreleased."));
  EXPECT_EQ(ReleasePages(Length(1)), Length(1));
  PAlloc tmp = Allocate(Length(1));
  EXPECT_EQ(filler_.subrelease_stats().total_pages_subreleased, Length(1));
  Delete(tmp);
  DeleteVector(p1);
}

// This test confirms that when enable_subrelease_unbacked is set to false,
// no unbacked pages are subreleased from non-hugepage-backed trackers.
TEST_F(FillerTest, SubreleaseUnbackedPagesDisabled) {
  randomize_density_ = false;
  const Length kAlloc = kPagesPerHugePage - Length(1);
  std::vector<PAlloc> p1 = AllocateVector(kAlloc);
  ASSERT_TRUE(!p1.empty());

  FakePageFlags pageflags;
  FakeResidency residency;
  for (const auto& pa : p1) {
    pageflags.MarkHugePageBacked(pa.p.start_addr(),
                                 /*is_hugepage_backed=*/false);
    Bitmap<kMaxResidencyBits> unbacked, swapped;
    unbacked.SetRange(0, kMaxResidencyBits);
    residency.SetUnbackedAndSwappedBitmaps(pa.p.start_addr(), unbacked,
                                           swapped);
    pageflags.SetStaleBitmap(pa.p.start_addr(), {});
  }

  TreatHugepageTrackers(EnableCollapse::kDisabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  EXPECT_EQ(filler_.subrelease_stats().total_pages_subreleased, Length(0));
  EXPECT_EQ(GetHugePageTreatmentStats().treated_pages_unbacked_subreleased,
            Length(0));
  DeleteVector(p1);
}

// This test confirms that after subreleasing unbacked pages from a
// non-hugepage-backed tracker, the tracker transitions to the released
// list and is correctly classified in telemetry reports.
TEST_F(FillerTestWithSubreleaseUnbacked, SubreleaseUnbackedTelemetry) {
  randomize_density_ = false;
  const Length kAlloc = kPagesPerHugePage - Length(10);
  std::vector<PAlloc> p1 = AllocateVector(kAlloc);
  ASSERT_TRUE(!p1.empty());

  FakePageFlags pageflags;
  FakeResidency residency;
  for (const auto& pa : p1) {
    pageflags.MarkHugePageBacked(pa.p.start_addr(),
                                 /*is_hugepage_backed=*/false);
    Bitmap<kMaxResidencyBits> unbacked, swapped;
    unbacked.SetRange(0, kMaxResidencyBits);
    residency.SetUnbackedAndSwappedBitmaps(pa.p.start_addr(), unbacked,
                                           swapped);
    pageflags.SetStaleBitmap(pa.p.start_addr(), {});
  }

  TreatHugepageTrackers(EnableCollapse::kDisabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);

  std::string buffer_text = PrintToString(1024 * 1024, [&](Printer& printer) {
    PageHeapSpinLockHolder l;
    filler_.Print(printer, /*everything=*/true, pageflags);
  });

  EXPECT_THAT(buffer_text,
              testing::HasSubstr(
                  "HugePageFiller: Of the non-hugepage backed pages of type "
                  "sparsely-accessed released, 0 tcmalloc pages are free, 246 "
                  "tcmalloc pages are used."));

  DeleteVector(p1);
}

// This test confirms that when only a subset of free pages on a
// non-hugepage-backed tracker are subreleased, the tracker transitions to the
// partial released list and is correctly classified in telemetry reports.
TEST_F(FillerTestWithSubreleaseUnbacked, SubreleaseUnbackedPartial) {
  randomize_density_ = false;
  PAlloc p1 = Allocate(Length(240));
  PAlloc p2 = AllocateWithSpanAllocInfo(Length(8), p1.span_alloc_info);
  PAlloc p3 = AllocateWithSpanAllocInfo(Length(8), p1.span_alloc_info);
  ASSERT_EQ(p2.pt, p1.pt);
  ASSERT_EQ(p3.pt, p1.pt);

  Delete(p2);

  FakePageFlags pageflags;
  FakeResidency residency;
  pageflags.MarkHugePageBacked(p1.p.start_addr(), /*is_hugepage_backed=*/false);
  Bitmap<kMaxResidencyBits> unbacked, swapped;
  unbacked.SetRange(0, kMaxResidencyBits);
  residency.SetUnbackedAndSwappedBitmaps(p1.p.start_addr(), unbacked, swapped);
  pageflags.SetStaleBitmap(p1.p.start_addr(), {});

  TreatHugepageTrackers(EnableCollapse::kDisabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);

  Delete(p3);

  std::string buffer_text = PrintToString(1024 * 1024, [&](Printer& printer) {
    PageHeapSpinLockHolder l;
    filler_.Print(printer, /*everything=*/true, pageflags);
  });

  EXPECT_THAT(buffer_text,
              testing::HasSubstr(
                  "HugePageFiller: Of the non-hugepage backed pages of type "
                  "sparsely-accessed partial released, 8 tcmalloc pages are "
                  "free, 240 tcmalloc pages are used."));

  Delete(p1);
}

// This test confirms that when only some (but not all) native pages within a
// free TCMalloc page are unbacked, the TCMalloc page is NOT marked as
// subreleased.
TEST_F(FillerTestWithSubreleaseUnbacked,
       SubreleaseUnbackedPartialHardwarePages) {
  const size_t kHardwarePagesInHugePage = kHugePageSize / kPageSize;
  const int shift = kHardwarePagesInHugePage / kPagesPerHugePage.raw_num();
  if (shift <= 1) {
    return;
  }

  randomize_density_ = false;
  const Length kAlloc = kPagesPerHugePage - Length(10);
  std::vector<PAlloc> p1 = AllocateVector(kAlloc);
  ASSERT_TRUE(!p1.empty());

  FakePageFlags pageflags;
  FakeResidency residency;
  for (const auto& pa : p1) {
    pageflags.MarkHugePageBacked(pa.p.start_addr(),
                                 /*is_hugepage_backed=*/false);
    Bitmap<kMaxResidencyBits> unbacked, swapped;
    for (size_t j = 0; j < kMaxResidencyBits; j += 2) {
      unbacked.SetBit(j);
    }
    residency.SetUnbackedAndSwappedBitmaps(pa.p.start_addr(), unbacked,
                                           swapped);
    pageflags.SetStaleBitmap(pa.p.start_addr(), {});
  }

  TreatHugepageTrackers(EnableCollapse::kDisabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);

  EXPECT_EQ(filler_.subrelease_stats().total_pages_subreleased, Length(0));

  DeleteVector(p1);
}

// This test confirms that when both unbacked and swapped subrelease are
// enabled, they operate correctly together.
TEST_F(FillerTestWithSubreleaseUnbacked, SubreleaseUnbackedAndSwapped) {
  randomize_density_ = false;
  const Length kAlloc = kPagesPerHugePage - Length(2);
  std::vector<PAlloc> p1 = AllocateVector(kAlloc);
  ASSERT_TRUE(!p1.empty());

  FakePageFlags pageflags;
  FakeResidency residency;
  for (const auto& pa : p1) {
    pageflags.MarkHugePageBacked(pa.p.start_addr(),
                                 /*is_hugepage_backed=*/false);
    Bitmap<kMaxResidencyBits> unbacked, swapped;
    unbacked.SetRange(0, kMaxResidencyBits);
    swapped.SetRange(0, kMaxResidencyBits);
    residency.SetUnbackedAndSwappedBitmaps(pa.p.start_addr(), unbacked,
                                           swapped);
    pageflags.SetStaleBitmap(pa.p.start_addr(), {});
  }

  TreatHugepageTrackers(EnableCollapse::kDisabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  EXPECT_EQ(filler_.subrelease_stats().total_pages_subreleased, Length(2));
  DeleteVector(p1);
}

// This test confirms that if a tracker is partially subreleased via
// unbacked subrelease, subsequent allocations claim its remaining free and
// released pages and successfully transition it back to regular state.
TEST_F(FillerTestWithSubreleaseUnbacked, SubreleaseUnbackedRecovery) {
  randomize_density_ = false;
  const Length kAlloc = kPagesPerHugePage - Length(10);
  std::vector<PAlloc> p1 = AllocateVector(kAlloc);
  ASSERT_TRUE(!p1.empty());

  FakePageFlags pageflags;
  FakeResidency residency;
  for (const auto& pa : p1) {
    pageflags.MarkHugePageBacked(pa.p.start_addr(),
                                 /*is_hugepage_backed=*/false);
    Bitmap<kMaxResidencyBits> unbacked, swapped;
    unbacked.SetRange(0, kMaxResidencyBits);
    residency.SetUnbackedAndSwappedBitmaps(pa.p.start_addr(), unbacked,
                                           swapped);
    pageflags.SetStaleBitmap(pa.p.start_addr(), {});
  }

  TreatHugepageTrackers(EnableCollapse::kDisabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);

  EXPECT_EQ(filler_.subrelease_stats().total_pages_subreleased, Length(10));

  std::vector<PAlloc> p2 = AllocateVector(Length(10));
  ASSERT_TRUE(!p2.empty());
  for (const auto& pa : p2) {
    EXPECT_EQ(pa.pt, p1.front().pt);
  }

  DeleteVector(p2);
  DeleteVector(p1);
}

// When treatment observes a hugepage that is no longer hugepage-backed while
// its pages remain backed:
// 1. We touch/allocate a piece of memory and get a hugepage, so everything is
//    backed.
// 2. We treat the tracker and observe that the memory is still backed (empty
//    unbacked bitmap), but it is no longer a hugepage (e.g., the kernel
//    swapped/unswapped or split it) and collapse fails. Because it is no longer
//    a hugepage, MarkSubreleased puts the broken tracker on the released list
//    (regular_alloc_partial_released_) even though zero pages were released.
// 3. When we allocate the remaining page from that tracker, TryGet pulls it
//    from the released (non-hugepage) list, but because zero pages were
//    released (and nothing needs to be backed), it must not report
//    was_released or increment previously_released_huge_pages().
TEST_F(FillerTestWithSubreleaseUnbacked,
       BrokenTrackerWithZeroReleasedPagesDoesNotIncrementPreviouslyReleased) {
  randomize_density_ = false;
  SpanAllocInfo info = {.objects_per_span = 1,
                        .density = AccessDensityPrediction::kSparse};

  // 1. Allocate kPagesPerHugePage - 1 pages on a single tracker.
  PAlloc a1 = AllocateWithSpanAllocInfo(kPagesPerHugePage - Length(1), info);
  PageTracker* pt = a1.pt;
  ASSERT_NE(pt, nullptr);

  // 2. Mark the tracker as non-hugepage-backed with 0 unbacked pages and run
  // treatment with collapse failing so the tracker becomes broken
  // (unbroken() == false) with 0 released pages (released() == false) on
  // regular_alloc_partial_released_.
  FakePageFlags pageflags;
  FakeResidency residency;
  pageflags.MarkHugePageBacked(a1.p.start_addr(), /*is_hugepage_backed=*/false);
  Bitmap<kMaxResidencyBits> empty_unbacked, empty_swapped;
  residency.SetUnbackedAndSwappedBitmaps(a1.p.start_addr(), empty_unbacked,
                                         empty_swapped);
  pageflags.SetStaleBitmap(a1.p.start_addr(), {});
  collapse_.SetSuccess(/*success=*/false);
  collapse_.SetErrorNumber(EINVAL);
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  EXPECT_FALSE(pt->unbroken());
  EXPECT_FALSE(pt->released());
  EXPECT_EQ(pt->released_pages(), Length(0));

  // 3. Allocate the remaining free page; because zero pages were ever released
  // from this tracker, was_released() must remain false and
  // previously_released_huge_pages() must remain 0.
  PAlloc a2 = AllocateWithSpanAllocInfo(Length(1), info);
  ASSERT_EQ(a2.pt, pt);
  EXPECT_FALSE(pt->released());
  EXPECT_FALSE(pt->was_released());
  EXPECT_EQ(filler_.previously_released_huge_pages(), NHugePages(0));

  DeleteRaw(a2);
  DeleteRaw(a1);
}

// This test confirms that when a tracker is hugepage backed, unbacked
// subrelease is skipped.
TEST_F(FillerTestWithSubreleaseUnbacked,
       SubreleaseUnbackedSkippedWhenHugepageBacked) {
  randomize_density_ = false;
  const Length kAlloc = kPagesPerHugePage - Length(1);
  std::vector<PAlloc> p1 = AllocateVector(kAlloc);
  ASSERT_TRUE(!p1.empty());

  FakePageFlags pageflags;
  FakeResidency residency;
  for (const auto& pa : p1) {
    pageflags.MarkHugePageBacked(pa.p.start_addr(),
                                 /*is_hugepage_backed=*/true);
    Bitmap<kMaxResidencyBits> unbacked, swapped;
    unbacked.SetRange(0, kMaxResidencyBits);
    residency.SetUnbackedAndSwappedBitmaps(pa.p.start_addr(), unbacked,
                                           swapped);
  }

  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  EXPECT_EQ(filler_.subrelease_stats().total_pages_subreleased, Length(0));
  DeleteVector(p1);
}

// This test confirms that when enable_subrelease_unbacked is set to true,
// unbacked native pages on donated trackers are marked as subreleased.
TEST_F(FillerTestWithSubreleaseUnbacked, SubreleaseUnbackedDonated) {
  randomize_density_ = false;
  const Length kAlloc = kPagesPerHugePage - Length(1);
  std::vector<PAlloc> p1 = AllocateVector(kAlloc, /*donated=*/true);
  ASSERT_TRUE(!p1.empty());

  FakePageFlags pageflags;
  FakeResidency residency;
  for (const auto& pa : p1) {
    pageflags.MarkHugePageBacked(pa.p.start_addr(),
                                 /*is_hugepage_backed=*/false);
    Bitmap<kMaxResidencyBits> unbacked, swapped;
    unbacked.SetRange(0, kMaxResidencyBits);
    residency.SetUnbackedAndSwappedBitmaps(pa.p.start_addr(), unbacked,
                                           swapped);
    pageflags.SetStaleBitmap(pa.p.start_addr(), {});
  }

  TreatHugepageTrackers(EnableCollapse::kDisabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  EXPECT_EQ(filler_.subrelease_stats().total_pages_subreleased, Length(1));
  EXPECT_EQ(GetHugePageTreatmentStats().treated_pages_unbacked_subreleased,
            Length(1));
  DeleteVector(p1);
}

// Pages that were observed as unbacked in Treat() while pageheap_lock was
// dropped may be allocated (or already allocated), faulted in, and freed back
// to the tracker before Restore() runs. Restore() must skip unbacked
// subrelease on a tracker that had pages freed during treatment.
TEST_F(FillerTestWithSubreleaseUnbacked,
       SubreleaseUnbackedSkipsTrackerWithPagesFreedDuringTreat) {
  randomize_density_ = false;
  PAlloc kept = Allocate(kPagesPerHugePage - Length(8));
  PAlloc alloc_before_treat =
      AllocateWithSpanAllocInfo(Length(4), kept.span_alloc_info);
  PAlloc alloc_during_treat =
      AllocateWithSpanAllocInfo(Length(4), kept.span_alloc_info);
  PageTracker* pt = kept.pt;
  ASSERT_EQ(alloc_before_treat.pt, pt);
  ASSERT_EQ(alloc_during_treat.pt, pt);

  // Leave a 4-page free hole at alloc_during_treat before treatment.
  Delete(alloc_during_treat);

  FakePageFlags pageflags;
  FakeResidency residency;
  pageflags.MarkHugePageBacked(kept.p.start_addr(),
                               /*is_hugepage_backed=*/false);
  Bitmap<kMaxResidencyBits> unbacked, swapped;
  unbacked.SetRange(0, kMaxResidencyBits);
  residency.SetUnbackedAndSwappedBitmaps(kept.p.start_addr(), unbacked,
                                         swapped);
  pageflags.SetStaleBitmap(kept.p.start_addr(), {});

  // After Treat() snapshots residency with pageheap_lock dropped:
  // 1. Allocate, back, and free the 4-page hole (alloc_during_treat).
  // 2. Back and free the 4-page span that was already allocated before
  //    treatment selected the tracker (alloc_before_treat).
  residency.unlocked_hook_ = [&](const void*) {
    PAlloc reallocated =
        AllocateWithSpanAllocInfo(Length(4), kept.span_alloc_info);
    EXPECT_EQ(reallocated.pt, pt);
    EXPECT_EQ(reallocated.p, alloc_during_treat.p);
    Delete(reallocated);
    Delete(alloc_before_treat);
  };

  TreatHugepageTrackers(EnableCollapse::kDisabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);

  // Because pages were freed to pt while it was selected for treatment,
  // unbacked subrelease must skip pt so the 8 backed free pages stay
  // unreleased.
  EXPECT_EQ(pt->released_pages(), Length(0));
  EXPECT_EQ(filler_.unmapped_pages(), Length(0));
  EXPECT_EQ(filler_.subrelease_stats().total_pages_subreleased, Length(0));
  EXPECT_EQ(GetHugePageTreatmentStats().treated_pages_unbacked_subreleased,
            Length(0));

  // Because the 8 backed free pages were not falsely marked released, their
  // simulated page contents remain intact until an explicit subrelease unbacks
  // them.
  EXPECT_NE(*GetFakePage(alloc_before_treat.p), 0);
  EXPECT_NE(*GetFakePage(alloc_during_treat.p), 0);
  EXPECT_EQ(ReleasePages(Length(8)), Length(8));
  EXPECT_EQ(*GetFakePage(alloc_before_treat.p), 0);
  EXPECT_EQ(*GetFakePage(alloc_during_treat.p), 0);
  EXPECT_EQ(pt->released_pages(), Length(8));
  EXPECT_EQ(filler_.unmapped_pages(), Length(8));

  EXPECT_TRUE(Delete(kept));
}

// Restore() drops pageheap_lock again inside HandleReleaseFree() when
// releasing swapped or stale pages before calling HandleUnbackedHugePage().
// A tracker that has pages freed during that second unlocked window must also
// be skipped by HandleUnbackedHugePage().
TEST_F(FillerTestWithSubreleaseUnbacked,
       SubreleaseUnbackedSkipsTrackerWithPagesFreedDuringRestoreReleaseFree) {
  randomize_density_ = false;
  PAlloc kept = Allocate(kPagesPerHugePage - Length(6));
  PAlloc freed_in_restore =
      AllocateWithSpanAllocInfo(Length(4), kept.span_alloc_info);
  PAlloc stale_free =
      AllocateWithSpanAllocInfo(Length(2), kept.span_alloc_info);
  PageTracker* pt = kept.pt;
  ASSERT_EQ(freed_in_restore.pt, pt);
  ASSERT_EQ(stale_free.pt, pt);

  Delete(stale_free);

  FakePageFlags pageflags;
  FakeResidency residency;
  pageflags.MarkHugePageBacked(kept.p.start_addr(),
                               /*is_hugepage_backed=*/false);
  Bitmap<kMaxResidencyBits> unbacked, swapped, stale;
  unbacked.SetRange(0, kMaxResidencyBits);
  stale.SetRange(0, kMaxResidencyBits);
  residency.SetUnbackedAndSwappedBitmaps(kept.p.start_addr(), unbacked,
                                         swapped);
  pageflags.SetStaleBitmap(kept.p.start_addr(), stale);

  // While Restore()'s HandleReleaseFree() drops pageheap_lock to unback
  // stale_free, free freed_in_restore (which was allocated and faulted in
  // after Treat()'s pagemap snapshot).
  blocking_unback_without_lock_.unlocked_hook_ = [&](Range) {
    blocking_unback_without_lock_.unlocked_hook_ = nullptr;
    Delete(freed_in_restore);
  };

  TreatHugepageTrackers(EnableCollapse::kDisabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  blocking_unback_without_lock_.unlocked_hook_ = nullptr;

  // HandleReleaseFree() unbacked stale_free (2 pages), and
  // HandleUnbackedHugePage() must skip the 4 pages of freed_in_restore.
  EXPECT_EQ(GetHugePageTreatmentStats().treated_pages_stale_subreleased,
            Length(2));
  EXPECT_EQ(GetHugePageTreatmentStats().treated_pages_unbacked_subreleased,
            Length(0));
  EXPECT_EQ(pt->released_pages(), Length(2));
  EXPECT_EQ(filler_.unmapped_pages(), Length(2));

  EXPECT_TRUE(Delete(kept));
}

// This test makes sure that we continue releasing from regular (non-partial)
// allocs when we enable a feature to release all free pages from partial
// allocs.
TEST_F(FillerTest, ReleaseFromFullAllocs) {
  const Length kAlloc = kPagesPerHugePage / 2;
  // Maintain the object count for the second allocation so that the alloc
  // list remains the same for the two allocations.
  std::vector<PAlloc> p1 = AllocateVector(kAlloc - Length(1));
  ASSERT_TRUE(!p1.empty());
  std::vector<PAlloc> p2 = AllocateVectorWithSpanAllocInfo(
      kAlloc + Length(1), p1.front().span_alloc_info);

  std::vector<PAlloc> p3 = AllocateVector(kAlloc - Length(2));
  ASSERT_TRUE(!p3.empty());
  std::vector<PAlloc> p4 = AllocateVectorWithSpanAllocInfo(
      kAlloc + Length(2), p3.front().span_alloc_info);
  // We have two hugepages, both full: nothing to release.
  ASSERT_EQ(ReleasePartialPages(kMaxValidPages), Length(0));
  DeleteVector(p1);
  DeleteVector(p3);
  // Now we should see the p1 hugepage - emptier - released.
  ASSERT_EQ(ReleasePartialPages(kAlloc - Length(1)), kAlloc - Length(1));
  EXPECT_EQ(filler_.unmapped_pages(), kAlloc - Length(1));
  ASSERT_TRUE(AllReleased(p1));
  ASSERT_FALSE(AllReleased(p3));
  for (const auto& pa : p3) {
    ASSERT_FALSE(pa.from_released);
  }

  // Check subrelease stats.
  SubreleaseStats subrelease = filler_.subrelease_stats();
  EXPECT_EQ(subrelease.num_pages_subreleased, kAlloc - Length(1));
  EXPECT_EQ(subrelease.num_partial_alloc_pages_subreleased, Length(0));

  // We expect to reuse both p1.pt and p3.pt.
  std::vector<PAlloc> p5 = AllocateVectorWithSpanAllocInfo(
      kAlloc - Length(1), p1.front().span_alloc_info);
  for (const auto& pa : p5) {
    ASSERT_TRUE(pa.pt == p1.front().pt || pa.pt == p3.front().pt);
  }

  DeleteVector(p2);
  DeleteVector(p4);
  ASSERT_TRUE(DeleteVector(p5));
}

// This test makes sure that we release all the free pages from partial allocs
// even when we request fewer pages to release. It also confirms that we
// continue to release desired number of pages from the full allocs even when
// release_partial_alloc_pages option is enabled.
TEST_F(FillerTest, ReleaseFreePagesInPartialAllocs) {
  static const Length kAlloc = kPagesPerHugePage / 2;
  static const Length kL1 = kAlloc - Length(1);
  static const Length kL2 = kAlloc + Length(1);

  static const Length kL3 = kAlloc - Length(1);
  static const Length kL4 = kAlloc + Length(1);
  std::vector<PAlloc> p1 = AllocateVector(kL1);
  ASSERT_TRUE(!p1.empty());
  std::vector<PAlloc> p2 =
      AllocateVectorWithSpanAllocInfo(kL2, p1.back().span_alloc_info);
  std::vector<PAlloc> p3 = AllocateVector(kL3);
  ASSERT_TRUE(!p3.empty());
  std::vector<PAlloc> p4 =
      AllocateVectorWithSpanAllocInfo(kL4, p3.back().span_alloc_info);

  // As there are no free pages, we shouldn't be able to release anything.
  EXPECT_EQ(ReleasePartialPages(kMaxValidPages), Length(0));

  DeleteVector(p2);
  DeleteVector(p4);

  // Check subrelease stats.
  SubreleaseStats subrelease = filler_.subrelease_stats();
  EXPECT_EQ(subrelease.num_pages_subreleased, Length(0));
  EXPECT_EQ(subrelease.num_partial_alloc_pages_subreleased, Length(0));

  // As we do not have any pages in partially-released lists, we should
  // continue to release the requested number of pages.
  EXPECT_EQ(filler_.used_pages_in_partial_released(), Length(0));
  EXPECT_EQ(ReleasePartialPages(kL2), kL2);
  EXPECT_EQ(ReleasePartialPages(kL4), kL4);

  // Check subrelease stats.
  subrelease = filler_.subrelease_stats();
  EXPECT_EQ(subrelease.num_pages_subreleased, kL2 + kL4);
  EXPECT_EQ(subrelease.num_partial_alloc_pages_subreleased, Length(0));
  // Now we allocate more.
  static const Length kL5 = kL2 - Length(2);
  static const Length kL6 = kL4 - Length(2);
  std::vector<PAlloc> p5 =
      AllocateVectorWithSpanAllocInfo(kL5, p1.back().span_alloc_info);
  std::vector<PAlloc> p6 =
      AllocateVectorWithSpanAllocInfo(kL6, p3.back().span_alloc_info);
  // When the two hugepages have different densities or both them are sparse,
  // p5 and p6 go to different hugepages.
  const bool p5_and_p6_on_different_hugepages =
      (p1.back().span_alloc_info.density != p3.back().span_alloc_info.density ||
       p3.back().span_alloc_info.density == AccessDensityPrediction::kSparse);
  if (p5_and_p6_on_different_hugepages) {
    EXPECT_EQ(filler_.used_pages_in_released(), kL1 + kL3 + kL5 + kL6);
    EXPECT_EQ(filler_.used_pages_in_partial_released(), Length(0));
  } else {
    EXPECT_EQ(filler_.used_pages_in_released(), kL3 + kL6 - Length(2));
    EXPECT_EQ(filler_.used_pages_in_partial_released(), Length(0));
  }

  DeleteVector(p5);
  DeleteVector(p6);

  if (p5_and_p6_on_different_hugepages) {
    // We have some free pages in partially-released allocs now.
    EXPECT_EQ(filler_.used_pages_in_partial_released(), kL1 + kL3);
    // Because we gradually release free pages from partially-released allocs,
    // we shouldn't be able to release all the k5+k6 free pages at once.
    EXPECT_EQ(ReleasePartialPages(kL5), kL5);
    EXPECT_EQ(ReleasePartialPages(kL6), kL6);

    // Check subrelease stats.
    subrelease = filler_.subrelease_stats();
    EXPECT_EQ(subrelease.num_pages_subreleased, kL5 + kL6);
    EXPECT_EQ(subrelease.num_partial_alloc_pages_subreleased, kL5 + kL6);
  } else {
    // We have some free pages in partially-released allocs now.
    EXPECT_EQ(filler_.used_pages_in_partial_released(), kL1);
    // We should be able to release all the k5+k6 free pages at once.
    EXPECT_EQ(ReleasePartialPages(kL5), kL5 + kL6);
    EXPECT_EQ(ReleasePartialPages(kL6), Length(0));

    // Check subrelease stats.
    subrelease = filler_.subrelease_stats();
    EXPECT_EQ(subrelease.num_pages_subreleased, kL5 + kL6);
    EXPECT_EQ(subrelease.num_partial_alloc_pages_subreleased, kL6 - Length(2));
  }

  DeleteVector(p1);
  DeleteVector(p3);
}

TEST_F(FillerTest, ReleaseFreePagesInPartialAllocs_SpansAllocated) {
  randomize_density_ = false;
  SpanAllocInfo info = {kPagesPerHugePage.raw_num(),
                        AccessDensityPrediction::kDense};
  static const Length kAlloc = kPagesPerHugePage / 2;
  static const Length kL1 = kAlloc - Length(1);
  static const Length kL2 = kAlloc + Length(1);

  static const Length kL3 = kAlloc - Length(1);
  static const Length kL4 = kAlloc + Length(1);
  std::vector<PAlloc> p1 = AllocateVectorWithSpanAllocInfo(kL1, info);
  ASSERT_TRUE(!p1.empty());
  std::vector<PAlloc> p2 =
      AllocateVectorWithSpanAllocInfo(kL2, p1.front().span_alloc_info);
  std::vector<PAlloc> p3 = AllocateVectorWithSpanAllocInfo(kL3, info);
  ASSERT_TRUE(!p3.empty());
  std::vector<PAlloc> p4 =
      AllocateVectorWithSpanAllocInfo(kL4, p3.front().span_alloc_info);

  // As there are no free pages, we shouldn't be able to release anything.
  EXPECT_EQ(ReleasePartialPages(kMaxValidPages), Length(0));

  DeleteVector(p2);
  DeleteVector(p4);

  // Check subrelease stats.
  SubreleaseStats subrelease = filler_.subrelease_stats();
  EXPECT_EQ(subrelease.num_pages_subreleased, Length(0));
  EXPECT_EQ(subrelease.num_partial_alloc_pages_subreleased, Length(0));

  // As we do not have any pages in partially-released lists, we should
  // continue to release the requested number of pages.
  EXPECT_EQ(filler_.used_pages_in_partial_released(), Length(0));
  EXPECT_EQ(ReleasePartialPages(kL2), kL2);
  EXPECT_EQ(ReleasePartialPages(kL4), kL4);

  // Check subrelease stats.
  subrelease = filler_.subrelease_stats();
  EXPECT_EQ(subrelease.num_pages_subreleased, kL2 + kL4);
  EXPECT_EQ(subrelease.num_partial_alloc_pages_subreleased, Length(0));
  // Now we allocate more.
  static const Length kL5 = kL2 - Length(2);
  static const Length kL6 = kL4 - Length(2);
  std::vector<PAlloc> p5 =
      AllocateVectorWithSpanAllocInfo(kL5, p1.front().span_alloc_info);
  std::vector<PAlloc> p6 =
      AllocateVectorWithSpanAllocInfo(kL6, p3.front().span_alloc_info);
  EXPECT_EQ(filler_.used_pages_in_released(), kL3 + kL6 - Length(2));
  EXPECT_EQ(filler_.used_pages_in_partial_released(), Length(0));

  DeleteVector(p5);
  DeleteVector(p6);

  // We have some free pages in partially-released allocs now.
  EXPECT_EQ(filler_.used_pages_in_partial_released(), kL3);
  // Because we gradually release free pages from partially-released allocs,
  // we should be able to release all the k5+k6 free pages when the dense
  // tracker is sorted on spans allocated.
  static const Length kLReleased5 = ReleasePartialPages(kL5);
  static const Length kLReleased6 = ReleasePartialPages(kL6);
  EXPECT_TRUE(kLReleased5 == kL5 + kL6 && kLReleased6 == Length(0));

  // Check subrelease stats.
  subrelease = filler_.subrelease_stats();
  EXPECT_EQ(subrelease.num_pages_subreleased, kL5 + kL6);
  EXPECT_EQ(subrelease.num_partial_alloc_pages_subreleased, kL6 - Length(2));

  DeleteVector(p1);
  DeleteVector(p3);
}

TEST_F(FillerTest, AccountingForUsedPartialReleased) {
  static const Length kAlloc = kPagesPerHugePage / 2;
  static const Length kL1 = kAlloc + Length(3);
  static const Length kL2 = kAlloc + Length(5);
  std::vector<PAlloc> p1 = AllocateVector(kL1);
  ASSERT_TRUE(!p1.empty());
  std::vector<PAlloc> p2 = AllocateVector(kL2);
  ASSERT_TRUE(!p2.empty());
  // We have two hugepages.  They maybe both partially allocated, or one of
  // them is fully allocated and the other partially when the hugepages in the
  // dense tracker are sorted on spans allocated.
  ASSERT_EQ(ReleasePages(kMaxValidPages),
            kPagesPerHugePage - kL1 + kPagesPerHugePage - kL2);
  ASSERT_TRUE(filler_.used_pages_in_released() == kL1 + kL2 ||
              // When the hugepages in the dense tracker are sorted on spans
              // and the two allocations above are both for dense spans.
              filler_.used_pages_in_released() ==
                  kL1 + kL2 - kPagesPerHugePage);
  // Now we allocate more.
  static const Length kL3 = kAlloc - Length(4);
  static const Length kL4 = kAlloc - Length(7);
  // Maintain the object count as above so that same alloc lists are used for
  // the following two allocations.
  std::vector<PAlloc> p3 =
      AllocateVectorWithSpanAllocInfo(kL3, p1.front().span_alloc_info);
  std::vector<PAlloc> p4 =
      AllocateVectorWithSpanAllocInfo(kL4, p2.front().span_alloc_info);
  EXPECT_TRUE(filler_.used_pages_in_released() == kL1 + kL2 + kL3 + kL4 ||
              filler_.used_pages_in_released() ==
                  kL1 + kL2 + kL3 + kL4 - kPagesPerHugePage);
  DeleteVector(p3);
  DeleteVector(p4);
  EXPECT_TRUE(filler_.used_pages_in_partial_released() == kL1 + kL2 ||
              // When the hugepages in the dense tracker are sorted on spans
              // and the two allocations above are both for dense spans.
              filler_.used_pages_in_partial_released() ==
                  kL1 + kL2 - kPagesPerHugePage);
  EXPECT_EQ(filler_.used_pages_in_released(), Length(0));
  DeleteVector(p1);
  DeleteVector(p2);
}

TEST_F(FillerTest, Release) {
  static const Length kAlloc = kPagesPerHugePage / 2;
  // Maintain the object count for the second allocation so that the alloc
  // list
  // remains the same for the two allocations.
  std::vector<PAlloc> p1 = AllocateVector(kAlloc - Length(1));
  ASSERT_TRUE(!p1.empty());
  std::vector<PAlloc> p2 = AllocateVectorWithSpanAllocInfo(
      kAlloc + Length(1), p1.front().span_alloc_info);

  std::vector<PAlloc> p3 = AllocateVector(kAlloc - Length(2));
  ASSERT_TRUE(!p3.empty());
  std::vector<PAlloc> p4 = AllocateVectorWithSpanAllocInfo(
      kAlloc + Length(2), p3.front().span_alloc_info);
  // We have two hugepages, both full: nothing to release.
  ASSERT_EQ(ReleasePages(kMaxValidPages), Length(0));
  DeleteVector(p1);
  DeleteVector(p3);
  // Now we should see the p1 hugepage - emptier - released.
  ASSERT_EQ(ReleasePages(kAlloc - Length(1)), kAlloc - Length(1));
  EXPECT_EQ(filler_.unmapped_pages(), kAlloc - Length(1));
  EXPECT_EQ(filler_.previously_released_huge_pages(), NHugePages(0));
  ASSERT_TRUE(AllReleased(p1));
  for (const auto& pa : p1) {
    ASSERT_FALSE(pa.from_released);
  }
  ASSERT_FALSE(AllReleased(p3));
  for (const auto& pa : p3) {
    ASSERT_FALSE(pa.from_released);
  }

  // We expect to reuse p1.pt.
  std::vector<PAlloc> p5 = AllocateVectorWithSpanAllocInfo(
      kAlloc - Length(1), p1.front().span_alloc_info);
  ASSERT_TRUE(p1.front().pt == p5.front().pt || p3.front().pt == p5.front().pt);

  DeleteVector(p2);
  DeleteVector(p4);
  DeleteVector(p5);
  EXPECT_EQ(filler_.previously_released_huge_pages(), NHugePages(0));
}

TEST_F(FillerTest, ReleaseZero) {
  // Trying to release no pages should not crash.
  EXPECT_EQ(
      ReleasePages(Length(0),
                   SkipSubreleaseIntervals{.peak_interval = absl::Seconds(1)}),
      Length(0));
}

// Verifies that the filler prefers allocating from fully backed (unbroken)
// hugepages over broken (partially unbacked) ones to avoid page faults.
TEST_F(FillerTestWithSubreleaseUnbacked, PreferFullyBackedOverUnbackedBroken) {
  randomize_density_ = false;

  // 1. Create Tracker A (to be hugepage backed).
  // Allocate 10 pages.
  PAlloc a = Allocate(Length(10));

  // 2. Create Tracker B (to be non-hugepage backed).
  // Allocate 5 pages. Force new tracker by marking as donated.
  PAlloc b = Allocate(Length(5), /*donated=*/true);

  // We should have 2 hugepages in the filler.
  EXPECT_EQ(filler_.size(), NHugePages(2));

  // Both should be unbroken initially.
  EXPECT_TRUE(a.pt->unbroken());
  EXPECT_TRUE(b.pt->unbroken());

  // Setup FakePageFlags and FakeResidency.
  FakePageFlags pageflags;
  FakeResidency residency;

  // Mark A as hugepage backed.
  pageflags.MarkHugePageBacked(a.p.start_addr(), /*is_hugepage_backed=*/true);

  // Mark B as non-hugepage backed, with no unbacked/swapped pages.
  pageflags.MarkHugePageBacked(b.p.start_addr(), /*is_hugepage_backed=*/false);
  Bitmap<kMaxResidencyBits> empty_unbacked, empty_swapped;
  residency.SetUnbackedAndSwappedBitmaps(b.p.start_addr(), empty_unbacked,
                                         empty_swapped);
  pageflags.SetStaleBitmap(b.p.start_addr(), {});

  // Set collapse to fail so that we fail to collapse Tracker B.
  collapse_.SetSuccess(/*success=*/false);
  collapse_.SetErrorNumber(EINVAL);

  // Trigger treatment.
  // We want to run with:
  // - EnableCollapse::kEnabled
  // - SubreleaseUnbackedMode::kEnabled
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);

  // Verify their unbroken status after treatment.
  // A should still be unbroken.
  // B should now be marked broken (unbroken = false).
  EXPECT_TRUE(a.pt->unbroken());
  EXPECT_FALSE(b.pt->unbroken());

  // Both A and B have 0 released pages (we didn't actually release anything).
  EXPECT_EQ(a.pt->released_pages(), Length(0));
  EXPECT_EQ(b.pt->released_pages(), Length(0));

  // Allocate 2 pages. Both A and B have enough free space.
  // We should prefer A because it is fully backed (unbroken).
  PAlloc c = Allocate(Length(2));

  // Verify that the allocation came from A.
  EXPECT_EQ(c.pt, a.pt);
  EXPECT_FALSE(c.from_released);

  // Clean up.
  Delete(a);
  Delete(b);
  Delete(c);
}

// Verifies that if all released pages in a broken tracker are re-allocated
// (rendering the tracker residency state invalid), a subsequent successful
// collapse correctly restores the tracker's unbroken status.
TEST_F(FillerTestWithSubreleaseUnbacked,
       CollapseSucceedsAfterAllocationInvalidatesEntryValid) {
  randomize_density_ = false;

  // 1. Create a tracker.
  // Allocate 10 pages.
  PAlloc a = Allocate(Length(10));
  EXPECT_TRUE(a.pt->unbroken());

  // Setup FakePageFlags and FakeResidency.
  FakePageFlags pageflags;
  FakeResidency residency;

  // Mark A as non-hugepage backed.
  pageflags.MarkHugePageBacked(a.p.start_addr(), /*is_hugepage_backed=*/false);

  // Set 5 pages as unbacked in residency.
  // Tracker has 10 used pages (0-9), and 246 free pages (10-255).
  // Let's mark pages 10-14 as unbacked in the kernel.
  Bitmap<kMaxResidencyBits> unbacked, swapped;
  // Page size is 8KB, native page size is 4KB.
  // So 2 native pages per TCMalloc page.
  // TCMalloc pages 10-14 correspond to native pages 20-29.
  unbacked.SetRange(20, 10);  // 10 native pages = 5 TCMalloc pages.
  residency.SetUnbackedAndSwappedBitmaps(a.p.start_addr(), unbacked, swapped);
  pageflags.SetStaleBitmap(a.p.start_addr(), {});

  // 2. Mark collapse as failed.
  collapse_.SetSuccess(/*success=*/false);
  collapse_.SetErrorNumber(EINVAL);

  // 3. Trigger treatment (collapse fails, subrelease happens).
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);

  // 4. Verify it is marked broken and has released pages.
  EXPECT_FALSE(a.pt->unbroken());
  EXPECT_EQ(a.pt->released_pages(), Length(5));

  // 5. Allocate from it.
  // Since we have 5 released pages (10-14), allocating 5 pages should
  // allocate them and re-back them.
  PAlloc b = Allocate(Length(5));
  EXPECT_EQ(b.pt, a.pt);
  EXPECT_TRUE(b.from_released);

  // Now all released pages should be allocated.
  EXPECT_EQ(a.pt->released_pages(), Length(0));

  // Verify that entry_valid remains true.
  {
    PageHeapSpinLockHolder l;
    PageTracker::HugePageResidencyState state =
        a.pt->GetHugePageResidencyState();
    EXPECT_TRUE(state.entry_valid);
  }

  // Advance the clock to exceed kRecordInterval (5 minutes) so that the tracker
  // is revisited for collapse.
  FakeClock::Advance(absl::Minutes(6));

  // 6. Treat the tracker again with collapse set to success.
  collapse_.SetSuccess(/*success=*/true);

  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);

  // 7. Confirm that the tracker is marked unbroken.
  EXPECT_TRUE(a.pt->unbroken());

  // Clean up.
  Delete(a);
  Delete(b);
}

// Verifies that when collapse fails on a tracker whose free pages are backed
// in residency, the tracker is moved to the partially_released list without
// releasing any pages, and that a subsequent successful collapse moves it
// back to the regular list.
TEST_F(FillerTestWithSubreleaseUnbacked, CollapsePartiallyReleasedTrackers) {
  randomize_density_ = false;
  const Length N = kPagesPerHugePage;
  const Length kAlloc = N - Length(5);

  // 1. A tracker has some used pages, rest are free, so it is in a regular_list
  // at first.
  std::vector<PAlloc> p1 = AllocateVector(kAlloc);
  ASSERT_EQ(filler_.size(), NHugePages(1));
  PAlloc pa = p1.front();
  EXPECT_TRUE(pa.pt->unbroken());
  EXPECT_EQ(filler_.used_pages_in_partial_released(), Length(0));

  // Setup FakePageFlags and FakeResidency.
  FakePageFlags pageflags;
  FakeResidency residency;

  // Mark pa as non-hugepage backed.
  pageflags.MarkHugePageBacked(pa.p.start_addr(), /*is_hugepage_backed=*/false);
  Bitmap<kMaxResidencyBits> unbacked, swapped;
  residency.SetUnbackedAndSwappedBitmaps(pa.p.start_addr(), unbacked, swapped);
  pageflags.SetStaleBitmap(pa.p.start_addr(), {});

  // 2. Set collapse to fail, set free page as backed in residency, treat the
  // tracker. Nothing is released, but tracker is moved to the
  // partially_released list. confirm that.
  collapse_.SetSuccess(/*success=*/false);
  collapse_.SetErrorNumber(EINVAL);

  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);

  EXPECT_FALSE(pa.pt->unbroken());
  EXPECT_EQ(pa.pt->released_pages(), Length(0));
  EXPECT_EQ(filler_.subrelease_stats().total_pages_subreleased, Length(0));
  EXPECT_EQ(filler_.used_pages_in_partial_released(), kAlloc);

  // 3. Set collapse to succeed next, advance the clock so that the tracker may
  // be treated again.
  collapse_.SetSuccess(/*success=*/true);
  FakeClock::Advance(absl::Minutes(6));

  // 4. Treat the trackers. Now the tracker should be successfully collapsed.
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);

  EXPECT_TRUE(pa.pt->unbroken());
  EXPECT_EQ(filler_.used_pages_in_partial_released(), Length(0));

  // Clean up.
  DeleteVector(p1);
}

// Verifies that unbacked subrelease applies to trackers in released lists,
// subreleasing their free unbacked pages without collapsing the tracker.
TEST_F(FillerTestWithSubreleaseUnbacked, GardenReleasedTrackers) {
  randomize_density_ = false;
  const Length N = kPagesPerHugePage;

  // 1. A tracker with some used pages, some free but unbacked pages, and some
  // released pages. Confirm this tracker is in one of the released lists.
  std::vector<PAlloc> p1 = AllocateVector(Length(10));
  ASSERT_EQ(filler_.size(), NHugePages(1));
  PAlloc pa = p1.front();

  // Release all remaining 246 free pages.
  EXPECT_EQ(ReleasePages(N - Length(10)), N - Length(10));
  EXPECT_EQ(pa.pt->released_pages(), N - Length(10));
  EXPECT_EQ(filler_.used_pages_in_released(), Length(10));

  // Allocate 5 pages from the released pages, then free them without releasing.
  std::vector<PAlloc> p2 = AllocateVector(Length(5));
  DeleteVector(p2);
  // Now we have 10 used pages, 5 free (unreleased) pages, and 241 released
  // pages.
  EXPECT_EQ(pa.pt->released_pages(), N - Length(15));
  EXPECT_EQ(filler_.used_pages_in_partial_released(), Length(10));

  // Mark the 5 free pages (TCMalloc pages 10 to 14) and the already-released
  // tail pages (TCMalloc pages 15 to N-1) as unbacked in the kernel.
  FakePageFlags pageflags;
  FakeResidency residency;
  pageflags.MarkHugePageBacked(pa.p.start_addr(), /*is_hugepage_backed=*/false);
  Bitmap<kMaxResidencyBits> unbacked, swapped;
  const size_t native_per_page = std::max<size_t>(1, kPageSize / GetPageSize());
  unbacked.SetRange(10 * native_per_page,
                    (N - Length(10)).raw_num() * native_per_page);
  residency.SetUnbackedAndSwappedBitmaps(pa.p.start_addr(), unbacked, swapped);
  pageflags.SetStaleBitmap(pa.p.start_addr(), {});

  // 2. Treat this tracker.
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);

  // 3. Confirm it isn't collapsed and remains broken.
  EXPECT_FALSE(collapse_.TriedCollapse(pa.p.start_addr()));
  EXPECT_FALSE(pa.pt->unbroken());

  // 4. Confirm that treatment marks free but unbacked pages as released as
  // well. We had 241 released pages. Now we should have 241 + 5 = 246 released
  // pages.
  EXPECT_EQ(pa.pt->released_pages(), N - Length(10));
  EXPECT_EQ(filler_.subrelease_stats().total_pages_subreleased, N - Length(5));
  EXPECT_EQ(GetHugePageTreatmentStats().treated_pages_unbacked_subreleased,
            Length(5));

  // Clean up.
  DeleteVector(p1);
}

void FillerTest::FragmentationTest() {
  constexpr Length kRequestLimit = Length(32);
  constexpr Length kSizeLimit = Length(512 * 1024);
  constexpr size_t kReps = 1000;

  absl::BitGen rng;
  auto dist = EmpiricalDistribution(kRequestLimit);

  std::vector<std::vector<PAlloc>> allocs;
  std::vector<Length> lengths;
  Length total;
  while (total < kSizeLimit) {
    auto n = Length(dist(rng));
    total += n;
    allocs.push_back(AllocateVector(n));
    lengths.push_back(n);
  }

  double max_slack = 0.0;
  for (size_t i = 0; i < kReps; ++i) {
    auto stats = filler_.stats();
    double slack = static_cast<double>(stats.free_bytes) / stats.system_bytes;

    max_slack = std::max(slack, max_slack);
    if (i % (kReps / 40) == 0) {
      absl::PrintF("%zu events: %zu allocs totalling %v slack %f\n", i,
                   allocs.size(), total, slack);
    }
    if (absl::Bernoulli(rng, 1.0 / 2)) {
      size_t index = absl::Uniform<int32_t>(rng, 0, allocs.size());
      std::swap(allocs[index], allocs.back());
      std::swap(lengths[index], lengths.back());
      DeleteVector(allocs.back());
      total -= lengths.back();
      allocs.pop_back();
      lengths.pop_back();
    } else {
      auto n = Length(dist(rng));
      allocs.push_back(AllocateVector(n));
      lengths.push_back(n);
      total += n;
    }
  }

  EXPECT_LE(max_slack, 0.06);

  for (auto a : allocs) {
    DeleteVector(a);
  }
}

TEST_F(FillerTest, Fragmentation) { FragmentationTest(); }

TEST_F(FillerTest, PrintFreeRatio) {
  // This test is sensitive to the number of pages per hugepage, as we are
  // printing raw stats.
  if (kPagesPerHugePage != Length(256)) {
    GTEST_SKIP();
  }

  // We prevent randomly choosing the number of objects per span since this
  // test has hardcoded output which will change if the objects per span are
  // chosen at random.
  randomize_density_ = false;
  FakePageFlags pageflags;

  // Allocate two huge pages, release one, verify that we do not get an
  // invalid
  // (>1.) ratio of free : non-fulls.

  // First huge page
  std::vector<PAlloc> a1 = AllocateVector(kPagesPerHugePage / 2);
  ASSERT_TRUE(!a1.empty());
  std::vector<PAlloc> a2 = AllocateVectorWithSpanAllocInfo(
      kPagesPerHugePage / 2, a1.front().span_alloc_info);

  // Second huge page
  constexpr Length kQ = kPagesPerHugePage / 4;

  std::vector<PAlloc> a3 = AllocateVector(kQ);
  ASSERT_TRUE(!a3.empty());
  std::vector<PAlloc> a4 =
      AllocateVectorWithSpanAllocInfo(kQ, a3.front().span_alloc_info);
  std::vector<PAlloc> a5 =
      AllocateVectorWithSpanAllocInfo(kQ, a3.front().span_alloc_info);
  std::vector<PAlloc> a6 =
      AllocateVectorWithSpanAllocInfo(kQ, a3.front().span_alloc_info);

  DeleteVector(a6);
  ReleasePages(kQ);
  DeleteVector(a5);
  std::string buffer = PrintToString(1024 * 1024, [&](Printer& printer) {
    PageHeapSpinLockHolder l;
    filler_.Print(printer, /*everything=*/true, pageflags);
  });

  EXPECT_THAT(buffer,
              testing::StartsWith(
                  R"(HugePageFiller: densely pack small requests into hugepages
HugePageFiller: Overall, 2 total, 1 full, 0 partial, 1 released (1 partially), 0 quarantined
HugePageFiller: those with sparsely-accessed spans, 2 total, 1 full, 0 partial, 1 released (1 partially), 0 quarantined
HugePageFiller: those with densely-accessed spans, 0 total, 0 full, 0 partial, 0 released (0 partially), 0 quarantined
HugePageFiller: 64 pages free in 2 hugepages, 0.1250 free
HugePageFiller: among non-fulls, 0.2500 free
HugePageFiller: 128 used pages in subreleased hugepages (128 of them in partially released)
HugePageFiller: 1 hugepages partially released, 0.2500 released
HugePageFiller: 0.6667 of used pages hugepageable)"));

  // Cleanup remaining allocs.
  DeleteVector(a1);
  DeleteVector(a2);
  DeleteVector(a3);
  DeleteVector(a4);
}

static double BytesToMiB(size_t bytes) { return bytes / (1024.0 * 1024.0); }

using testing::AnyOf;
using testing::Eq;
using testing::StrEq;

TEST_F(FillerTest, HugePageFrac) {
  // I don't actually care which we get, both are
  // reasonable choices, but don't report a NaN/complain
  // about divide by 0s/ give some bogus number for empty.
  EXPECT_THAT(filler_.hugepage_frac(), AnyOf(Eq(0), Eq(1)));
  static const Length kQ = kPagesPerHugePage / 4;
  // These are all on one page:
  auto a1 = AllocateVector(kQ);
  ASSERT_TRUE(!a1.empty());
  auto a2 = AllocateVectorWithSpanAllocInfo(kQ, a1.front().span_alloc_info);
  auto a3 = AllocateVectorWithSpanAllocInfo(kQ - Length(1),
                                            a1.front().span_alloc_info);
  auto a4 = AllocateVectorWithSpanAllocInfo(kQ + Length(1),
                                            a1.front().span_alloc_info);

  // As are these:
  auto a5 = AllocateVector(kPagesPerHugePage - kQ);
  ASSERT_TRUE(!a5.empty());
  auto a6 = AllocateVectorWithSpanAllocInfo(kQ, a5.front().span_alloc_info);

  EXPECT_EQ(filler_.hugepage_frac(), 1);
  // Free space doesn't affect it...
  DeleteVector(a4);
  DeleteVector(a6);

  EXPECT_EQ(filler_.hugepage_frac(), 1);

  // Releasing the hugepage does.
  ASSERT_EQ(ReleasePages(kQ + Length(1)), kQ + Length(1));
  EXPECT_EQ(filler_.hugepage_frac(),
            (3.0 * kQ.raw_num()) / (6.0 * kQ.raw_num() - 1.0));

  // Check our arithmetic in a couple scenarios.

  // 2 kQs on the release and 3 on the hugepage
  DeleteVector(a2);
  EXPECT_EQ(filler_.hugepage_frac(),
            (3.0 * kQ.raw_num()) / (5.0 * kQ.raw_num() - 1));
  // This releases the free page on the partially released hugepage.
  ASSERT_EQ(ReleasePages(kQ), kQ);
  EXPECT_EQ(filler_.hugepage_frac(),
            (3.0 * kQ.raw_num()) / (5.0 * kQ.raw_num() - 1));

  // just-over-1 kQ on the release and 3 on the hugepage
  DeleteVector(a3);
  EXPECT_EQ(filler_.hugepage_frac(), (3 * kQ.raw_num()) / (4.0 * kQ.raw_num()));
  // This releases the free page on the partially released hugepage.
  ASSERT_EQ(ReleasePages(kQ - Length(1)), kQ - Length(1));
  EXPECT_EQ(filler_.hugepage_frac(), (3 * kQ.raw_num()) / (4.0 * kQ.raw_num()));

  // All huge!
  DeleteVector(a1);
  EXPECT_EQ(filler_.hugepage_frac(), 1);

  DeleteVector(a5);
}

// Repeatedly grow from FLAG_bytes to FLAG_bytes * growth factor, then shrink
// back down by random deletion. Then release partial hugepages until
// pageheap is bounded by some fraction of usage.
// Measure the effective hugepage fraction at peak and baseline usage,
// and the blowup in VSS footprint.
//
// This test is a tool for analyzing parameters -- not intended as an actual
// unit test.
TEST_F(FillerTest, DISABLED_ReleaseFrac) {
  absl::BitGen rng;
  const Length baseline = LengthFromBytes(absl::GetFlag(FLAGS_bytes));
  const Length peak = baseline * absl::GetFlag(FLAGS_growth_factor);
  const Length free_target = baseline * absl::GetFlag(FLAGS_release_until);

  std::vector<PAlloc> allocs;
  while (filler_.used_pages() < baseline) {
    allocs.push_back(Allocate(Length(1)));
  }

  while (true) {
    while (filler_.used_pages() < peak) {
      allocs.push_back(Allocate(Length(1)));
    }
    const double peak_frac = filler_.hugepage_frac();
    // VSS
    const size_t footprint = filler_.size().in_bytes();

    std::shuffle(allocs.begin(), allocs.end(), rng);

    size_t limit = allocs.size();
    while (filler_.used_pages() > baseline) {
      --limit;
      Delete(allocs[limit]);
    }
    allocs.resize(limit);
    while (filler_.free_pages() > free_target) {
      ReleasePages(kMaxValidPages);
    }
    const double baseline_frac = filler_.hugepage_frac();

    printf("%.3f %.3f %6.1f MiB\n", peak_frac, baseline_frac,
           BytesToMiB(footprint));
  }
}

// Make sure we release appropriate number of pages when using
// ReleasePartialPages.
TEST_F(FillerTest, ReleasePagesFromPartialAllocs) {
  const Length N = kPagesPerHugePage;
  auto big = AllocateVector(N - Length(2));
  ASSERT_TRUE(!big.empty());
  auto tiny1 =
      AllocateWithSpanAllocInfo(Length(1), big.front().span_alloc_info);
  auto tiny2 =
      AllocateWithSpanAllocInfo(Length(1), big.front().span_alloc_info);
  auto half1 = AllocateVector(N / 2);
  ASSERT_TRUE(!half1.empty());
  auto half2 =
      AllocateVectorWithSpanAllocInfo(N / 2, half1.front().span_alloc_info);

  DeleteVector(half1);
  DeleteVector(big);

  ASSERT_EQ(filler_.size(), NHugePages(2));

  // We should pick the [empty big][full tiny] hugepage here.
  EXPECT_EQ(ReleasePartialPages(N - Length(2)), N - Length(2));
  EXPECT_EQ(filler_.unmapped_pages(), N - Length(2));
  // This shouldn't trigger a release.
  Delete(tiny1);
  EXPECT_EQ(filler_.unmapped_pages(), N - Length(2));
  // Until we call ReleasePartialPages() again.
  EXPECT_EQ(ReleasePartialPages(Length(1)), Length(1));

  // As should this, but this will drop the whole hugepage.
  Delete(tiny2);
  EXPECT_EQ(filler_.unmapped_pages(), Length(0));
  EXPECT_EQ(filler_.size(), NHugePages(1));

  // We should release tiny2 here.
  EXPECT_EQ(ReleasePartialPages(Length(1)), Length(1));
  EXPECT_EQ(filler_.unmapped_pages(), Length(0));
  EXPECT_EQ(filler_.size(), NHugePages(1));

  // Check subrelease stats.
  EXPECT_EQ(filler_.used_pages(), N / 2);
  EXPECT_EQ(filler_.used_pages_in_any_subreleased(), Length(0));
  EXPECT_EQ(filler_.used_pages_in_partial_released(), Length(0));
  EXPECT_EQ(filler_.used_pages_in_released(), Length(0));

  // Now we pick the half/half hugepage. We should be able to release pages
  // from full allocs with ReleasePartialPages even though partially-released
  // allocs are empty.
  EXPECT_EQ(ReleasePartialPages(kMaxValidPages), N / 2);
  EXPECT_EQ(filler_.unmapped_pages(), N / 2);

  // Check subrelease stats.
  EXPECT_EQ(filler_.used_pages(), N / 2);
  EXPECT_EQ(filler_.used_pages_in_any_subreleased(), N / 2);
  EXPECT_EQ(filler_.used_pages_in_partial_released(), Length(0));
  EXPECT_EQ(filler_.used_pages_in_released(), N / 2);

  DeleteVector(half2);
  EXPECT_EQ(filler_.size(), NHugePages(0));
  EXPECT_EQ(filler_.unmapped_pages(), Length(0));
}

TEST_F(FillerTest, ReleaseAccounting) {
  const Length N = kPagesPerHugePage;
  auto big = AllocateVector(N - Length(2));
  ASSERT_TRUE(!big.empty());
  auto tiny1 =
      AllocateWithSpanAllocInfo(Length(1), big.front().span_alloc_info);
  auto tiny2 =
      AllocateWithSpanAllocInfo(Length(1), big.front().span_alloc_info);
  auto half1 = AllocateVector(N / 2);
  ASSERT_TRUE(!half1.empty());
  auto half2 =
      AllocateVectorWithSpanAllocInfo(N / 2, half1.front().span_alloc_info);
  ASSERT_TRUE(!half2.empty());

  DeleteVector(half1);
  DeleteVector(big);

  ASSERT_EQ(filler_.size(), NHugePages(2));

  // We should pick the [empty big][full tiny] hugepage here.
  EXPECT_EQ(ReleasePages(N - Length(2)), N - Length(2));
  EXPECT_EQ(filler_.unmapped_pages(), N - Length(2));
  // This shouldn't trigger a release
  Delete(tiny1);
  EXPECT_EQ(filler_.unmapped_pages(), N - Length(2));
  // Until we call ReleasePages()
  EXPECT_EQ(ReleasePages(Length(1)), Length(1));
  EXPECT_EQ(filler_.unmapped_pages(), N - Length(1));

  // As should this, but this will drop the whole hugepage
  Delete(tiny2);
  EXPECT_EQ(filler_.unmapped_pages(), Length(0));
  EXPECT_EQ(filler_.size(), NHugePages(1));

  // This shouldn't trigger any release: we just claim credit for the
  // releases we did automatically on tiny2.
  EXPECT_EQ(ReleasePages(Length(1)), Length(1));
  EXPECT_EQ(filler_.unmapped_pages(), Length(0));
  EXPECT_EQ(filler_.size(), NHugePages(1));

  // Check subrelease stats
  EXPECT_EQ(filler_.used_pages(), N / 2);
  EXPECT_EQ(filler_.used_pages_in_any_subreleased(), Length(0));
  EXPECT_EQ(filler_.used_pages_in_partial_released(), Length(0));
  EXPECT_EQ(filler_.used_pages_in_released(), Length(0));

  // Now we pick the half/half hugepage
  EXPECT_EQ(ReleasePages(kMaxValidPages), N / 2);
  EXPECT_EQ(filler_.unmapped_pages(), N / 2);

  // Check subrelease stats
  EXPECT_EQ(filler_.used_pages(), N / 2);
  EXPECT_EQ(filler_.used_pages_in_any_subreleased(), N / 2);
  EXPECT_EQ(filler_.used_pages_in_partial_released(), Length(0));
  EXPECT_EQ(filler_.used_pages_in_released(), N / 2);

  // Check accounting for partially released hugepages with partial rerelease.
  // Allocating and deallocating a small object causes the page to turn from a
  // released hugepage into a partially released hugepage.
  //
  // The number of objects for each allocation is same as that for half2 so to
  // ensure that same alloc list is used.
  auto tiny3 =
      AllocateWithSpanAllocInfo(Length(1), half2.front().span_alloc_info);
  auto tiny4 =
      AllocateWithSpanAllocInfo(Length(1), half2.front().span_alloc_info);
  Delete(tiny4);
  EXPECT_EQ(filler_.used_pages(), N / 2 + Length(1));
  EXPECT_EQ(filler_.used_pages_in_any_subreleased(), N / 2 + Length(1));
  EXPECT_EQ(filler_.used_pages_in_partial_released(), N / 2 + Length(1));
  EXPECT_EQ(filler_.used_pages_in_released(), Length(0));
  Delete(tiny3);

  DeleteVector(half2);
  EXPECT_EQ(filler_.size(), NHugePages(0));
  EXPECT_EQ(filler_.unmapped_pages(), Length(0));
}

TEST_F(FillerTest, ReleaseWithReuse) {
  const Length N = kPagesPerHugePage;
  auto half = AllocateVector(N / 2);
  ASSERT_TRUE(!half.empty());
  auto tiny1 =
      AllocateVectorWithSpanAllocInfo(N / 4, half.front().span_alloc_info);
  auto tiny2 =
      AllocateVectorWithSpanAllocInfo(N / 4, half.front().span_alloc_info);

  DeleteVector(half);
  ASSERT_EQ(filler_.size(), NHugePages(1));

  // We should be able to release the pages from half1.
  EXPECT_EQ(ReleasePages(kMaxValidPages), N / 2);
  EXPECT_EQ(filler_.unmapped_pages(), N / 2);
  EXPECT_EQ(filler_.previously_released_huge_pages(), NHugePages(0));

  // Release tiny1, release more.
  DeleteVector(tiny1);

  EXPECT_EQ(ReleasePages(kMaxValidPages), N / 4);
  EXPECT_EQ(filler_.unmapped_pages(), 3 * N / 4);
  EXPECT_EQ(filler_.previously_released_huge_pages(), NHugePages(0));

  // Repopulate, confirm we can't release anything and unmapped pages goes to
  // 0.
  tiny1 = AllocateVectorWithSpanAllocInfo(N / 4, half.front().span_alloc_info);
  EXPECT_EQ(Length(0), ReleasePages(kMaxValidPages));
  EXPECT_EQ(N / 2, filler_.unmapped_pages());
  EXPECT_EQ(filler_.previously_released_huge_pages(), NHugePages(0));

  // Continue repopulating.
  half = AllocateVectorWithSpanAllocInfo(N / 2, half.front().span_alloc_info);
  EXPECT_EQ(ReleasePages(kMaxValidPages), Length(0));
  EXPECT_EQ(filler_.unmapped_pages(), Length(0));
  EXPECT_EQ(filler_.size(), NHugePages(1));
  EXPECT_EQ(filler_.previously_released_huge_pages(), NHugePages(1));

  // Release everything and cleanup.
  DeleteVector(half);
  DeleteVector(tiny1);
  DeleteVector(tiny2);
  EXPECT_EQ(filler_.size(), NHugePages(0));
  EXPECT_EQ(filler_.unmapped_pages(), Length(0));
  EXPECT_EQ(filler_.previously_released_huge_pages(), NHugePages(0));
}

TEST_F(FillerTest, CheckPreviouslyReleasedStats) {
  FakePageFlags pageflags;
  const Length N = kPagesPerHugePage;
  auto half = AllocateVector(N / 2);
  ASSERT_TRUE(!half.empty());
  auto tiny1 =
      AllocateVectorWithSpanAllocInfo(N / 4, half.front().span_alloc_info);
  auto tiny2 =
      AllocateVectorWithSpanAllocInfo(N / 4, half.front().span_alloc_info);

  DeleteVector(half);
  ASSERT_EQ(filler_.size(), NHugePages(1));

  // We should be able to release the pages from half1.
  EXPECT_EQ(ReleasePages(kMaxValidPages), N / 2);
  EXPECT_EQ(filler_.previously_released_huge_pages(), NHugePages(0));

  std::string buffer = PrintToString(1024 * 1024, [&](Printer& printer) {
    PageHeapSpinLockHolder l;
    filler_.Print(printer, true, pageflags);
  });
  EXPECT_THAT(buffer, testing::HasSubstr(
                          "HugePageFiller: 0 hugepages became full after "
                          "being previously released, "
                          "out of which 0 pages are hugepage backed."));

  // Repopulate.
  ASSERT_TRUE(!tiny1.empty());
  half = AllocateVectorWithSpanAllocInfo(N / 2, tiny1.front().span_alloc_info);
  EXPECT_EQ(ReleasePages(kMaxValidPages), Length(0));
  EXPECT_EQ(filler_.previously_released_huge_pages(), NHugePages(1));
  buffer = PrintToString(1024 * 1024, [&](Printer& printer) {
    PageHeapSpinLockHolder l;
    filler_.Print(printer, true, pageflags);
  });
  EXPECT_THAT(buffer,
              testing::HasSubstr("HugePageFiller: 1 hugepages became full "
                                 "after being previously released, "
                                 "out of which 0 pages are hugepage backed."));

  // Release everything and cleanup.
  DeleteVector(half);
  DeleteVector(tiny1);
  DeleteVector(tiny2);
  EXPECT_EQ(filler_.previously_released_huge_pages(), NHugePages(0));
  buffer = PrintToString(1024 * 1024, [&](Printer& printer) {
    PageHeapSpinLockHolder l;
    filler_.Print(printer, true, pageflags);
  });
  EXPECT_THAT(buffer,
              testing::HasSubstr("HugePageFiller: 0 hugepages became full "
                                 "after being previously released, "
                                 "out of which 0 pages are hugepage backed."));
}

// Make sure that previously_released_huge_pages stat is correct when a huge
// page toggles from full -> released -> full -> released.
TEST_F(FillerTest, CheckFullReleasedFullReleasedState) {
  FakePageFlags pageflags;
  const Length N = kPagesPerHugePage;
  auto half = AllocateVector(N / 2);
  ASSERT_TRUE(!half.empty());
  ASSERT_EQ(filler_.size(), NHugePages(1));

  // We should be able to release the N/2 pages that are free.
  EXPECT_EQ(ReleasePages(kMaxValidPages), N / 2);
  EXPECT_EQ(filler_.previously_released_huge_pages(), NHugePages(0));

  std::string buffer = PrintToString(1024 * 1024, [&](Printer& printer) {
    PageHeapSpinLockHolder l;
    filler_.Print(printer, true, pageflags);
  });
  EXPECT_THAT(buffer,
              testing::HasSubstr("HugePageFiller: 0 hugepages became full "
                                 "after being previously released, "
                                 "out of which 0 pages are hugepage backed."));

  // Repopulate.
  auto half1 =
      AllocateVectorWithSpanAllocInfo(N / 2, half.front().span_alloc_info);
  EXPECT_EQ(ReleasePages(kMaxValidPages), Length(0));
  EXPECT_EQ(filler_.previously_released_huge_pages(), NHugePages(1));
  buffer = PrintToString(1024 * 1024, [&](Printer& printer) {
    PageHeapSpinLockHolder l;
    filler_.Print(printer, true, pageflags);
  });
  EXPECT_THAT(buffer,
              testing::HasSubstr("HugePageFiller: 1 hugepages became full "
                                 "after being previously released, "
                                 "out of which 0 pages are hugepage backed."));

  // Release again.
  DeleteVector(half1);
  EXPECT_EQ(ReleasePages(kMaxValidPages), N / 2);
  EXPECT_EQ(filler_.previously_released_huge_pages(), NHugePages(0));

  buffer = PrintToString(1024 * 1024, [&](Printer& printer) {
    PageHeapSpinLockHolder l;
    filler_.Print(printer, true, pageflags);
  });
  EXPECT_THAT(buffer,

              testing::HasSubstr("HugePageFiller: 0 hugepages became full "
                                 "after being previously released, "
                                 "out of which 0 pages are hugepage backed."));

  // Release everything and cleanup.
  DeleteVector(half);
  EXPECT_EQ(filler_.previously_released_huge_pages(), NHugePages(0));
  buffer = PrintToString(1024 * 1024, [&](Printer& printer) {
    PageHeapSpinLockHolder l;
    filler_.Print(printer, true, pageflags);
  });
  EXPECT_THAT(buffer,
              testing::HasSubstr("HugePageFiller: 0 hugepages became full "
                                 "after being previously released, "
                                 "out of which 0 pages are hugepage backed."));
}

// Verifies the end-to-end state transitions of a hugepage's unbroken status
// under the filler: it becomes broken upon subrelease, remains broken even
// after being fully allocated, and only returns to unbroken after a successful
// collapse treatment.
TEST_F(FillerTestWithSubreleaseUnbacked,
       CheckUnbrokenStateTransitionOnCollapse) {
  FakePageFlags pageflags;
  FakeResidency residency;
  const Length N = kPagesPerHugePage;

  // 1. Allocate a hugepage partially.
  auto half = AllocateVector(N / 2);
  ASSERT_EQ(filler_.size(), NHugePages(1));
  PAlloc pa = half.front();

  // Initially, it should be unbroken.
  EXPECT_EQ(filler_.previously_released_huge_pages(), NHugePages(0));

  // 2. Subrelease the free pages.
  EXPECT_EQ(ReleasePages(N / 2), N / 2);
  // Now it is broken (unbroken_ == false).
  EXPECT_EQ(filler_.used_pages_in_released(), N / 2);
  EXPECT_EQ(filler_.previously_released_huge_pages(), NHugePages(0));

  // 3. Allocate the remaining pages (so it becomes fully allocated).
  auto half2 = AllocateVectorWithSpanAllocInfo(N / 2, pa.span_alloc_info);
  // It is now fully allocated.
  // In our new design, it should STILL be marked broken (unbroken_ == false).
  EXPECT_EQ(filler_.used_pages_in_released(), N);
  EXPECT_EQ(filler_.previously_released_huge_pages(), NHugePages(1));

  // Verify it is not yet hugepage backed in stats.
  std::string buffer = PrintToString(1024 * 1024, [&](Printer& printer) {
    PageHeapSpinLockHolder l;
    filler_.Print(printer, true, pageflags);
  });
  EXPECT_THAT(buffer,
              testing::HasSubstr("HugePageFiller: 1 hugepages became full "
                                 "after being previously released, "
                                 "out of which 0 pages are hugepage backed."));

  // 4. Trigger a collapse.
  pageflags.MarkHugePageBacked(pa.p.start_addr(), /*is_hugepage_backed=*/false);
  Bitmap<kMaxResidencyBits> unbacked, swapped;
  residency.SetUnbackedAndSwappedBitmaps(pa.p.start_addr(), unbacked, swapped);
  pageflags.SetStaleBitmap(pa.p.start_addr(), {});
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);

  // Verify collapse was tried and succeeded.
  EXPECT_TRUE(collapse_.TriedCollapse(pa.p.start_addr()));
  EXPECT_EQ(collapse_.TimesCollapsed(pa.p.start_addr()), 1);

  // In our design, successful collapse should flip unbroken_ to true.
  // So it should move from regular_alloc_released_ to regular_alloc_.
  EXPECT_EQ(filler_.used_pages_in_released(), Length(0));
  EXPECT_EQ(filler_.previously_released_huge_pages(), NHugePages(1));

  // Mark it as hugepage backed in fake pageflags for stats.
  pageflags.MarkHugePageBacked(pa.p.start_addr(), /*is_hugepage_backed=*/true);

  buffer = PrintToString(1024 * 1024, [&](Printer& printer) {
    PageHeapSpinLockHolder l;
    filler_.Print(printer, true, pageflags);
  });
  EXPECT_THAT(buffer,
              testing::HasSubstr("HugePageFiller: 1 hugepages became full "
                                 "after being previously released, "
                                 "out of which 1 pages are hugepage backed."));

  // Cleanup.
  DeleteVector(half);
  DeleteVector(half2);
}

TEST_F(FillerTest, CollapseSubreleasedTrackerFlagOff) {
  randomize_density_ = false;
  collapse_released_ = CollapseReleasedHugePages::kDisabled;
  const Length N = kPagesPerHugePage;
  ASSERT_GE(N, Length(16));

  std::vector<PAlloc> kept = AllocateVector(N - Length(8));
  ASSERT_EQ(filler_.size(), NHugePages(1));
  PAlloc pa = kept.front();
  PAlloc rel = AllocateWithSpanAllocInfo(Length(4), pa.span_alloc_info);
  PAlloc free_unreleased =
      AllocateWithSpanAllocInfo(Length(4), pa.span_alloc_info);
  ASSERT_EQ(rel.pt, pa.pt);
  ASSERT_EQ(free_unreleased.pt, pa.pt);

  Delete(rel);
  ASSERT_EQ(ReleasePages(Length(4)), Length(4));
  Delete(free_unreleased);

  FakePageFlags pageflags;
  FakeResidency residency;
  MarkUnbackedInResidency(rel, pageflags, residency);

  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  EXPECT_EQ(GetHugePageTreatmentStats().collapse_succeeded, NHugePages(0));
  ExpectTrackerReleaseState(pa.pt,
                            {.released_pages = Length(4),
                             .unbroken = false,
                             .unmapped_pages = Length(4),
                             .used_pages_in_partial_released = N - Length(8),
                             .n_partial_released = NHugePages(1)});

  DeleteVector(kept);
}

TEST_F(FillerTest, CollapseSubreleasedTrackerFlagOn) {
  randomize_density_ = false;
  collapse_released_ = CollapseReleasedHugePages::kEnabled;
  const Length N = kPagesPerHugePage;
  ASSERT_GE(N, Length(16));

  // Tracker 1 sits on regular_alloc_partial_released_ (4 released, 4 free).
  std::vector<PAlloc> kept = AllocateVector(N - Length(8));
  ASSERT_EQ(filler_.size(), NHugePages(1));
  PAlloc pa = kept.front();
  PAlloc rel = AllocateWithSpanAllocInfo(Length(4), pa.span_alloc_info);
  PAlloc free_unreleased =
      AllocateWithSpanAllocInfo(Length(4), pa.span_alloc_info);
  ASSERT_EQ(rel.pt, pa.pt);
  ASSERT_EQ(free_unreleased.pt, pa.pt);

  // Tracker 2 sits on regular_alloc_released_ (all 4 free pages released).
  std::vector<PAlloc> kept2 = AllocateVector(N - Length(4));
  ASSERT_EQ(filler_.size(), NHugePages(2));
  PAlloc pa2 = kept2.front();
  ASSERT_NE(pa2.pt, pa.pt);
  PAlloc rel2 = AllocateWithSpanAllocInfo(Length(4), pa2.span_alloc_info);
  ASSERT_EQ(rel2.pt, pa2.pt);

  Delete(rel);
  Delete(rel2);
  ASSERT_EQ(ReleasePages(Length(8)), Length(8));
  Delete(free_unreleased);
  ASSERT_EQ(filler_.used_pages_in_partial_released(), N - Length(8));
  ASSERT_EQ(filler_.used_pages_in_released(), N - Length(4));

  FakePageFlags pageflags;
  FakeResidency residency;
  MarkUnbackedInResidency(rel, pageflags, residency, /*mark_swapped=*/true);
  MarkUnbackedInResidency(rel2, pageflags, residency, /*mark_swapped=*/true);

  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  EXPECT_EQ(GetHugePageTreatmentStats().collapse_succeeded, NHugePages(2));
  {
    PageHeapSpinLockHolder l;
    EXPECT_TRUE(pa.pt->GetHugePageResidencyState().unbacked.IsZero());
    EXPECT_TRUE(pa.pt->GetHugePageResidencyState().swapped.IsZero());
    EXPECT_TRUE(pa2.pt->GetHugePageResidencyState().unbacked.IsZero());
    EXPECT_TRUE(pa2.pt->GetHugePageResidencyState().swapped.IsZero());
  }
  ExpectTrackerReleaseState(pa.pt, {.released_pages = Length(0),
                                    .unbroken = true,
                                    .unmapped_pages = Length(0),
                                    .used_pages_in_partial_released = Length(0),
                                    .n_partial_released = NHugePages(0)});
  ExpectTrackerReleaseState(pa2.pt,
                            {.released_pages = Length(0),
                             .unbroken = true,
                             .unmapped_pages = Length(0),
                             .used_pages_in_partial_released = Length(0),
                             .n_partial_released = NHugePages(0)});
  EXPECT_EQ(filler_.used_pages_in_released(), Length(0));
  EXPECT_EQ(filler_.previously_released_huge_pages(), NHugePages(0));

  DeleteVector(kept);
  DeleteVector(kept2);
}

TEST_F(FillerTest, CollapseFullyReleasedTrackerAndAllocate) {
  randomize_density_ = false;
  collapse_released_ = CollapseReleasedHugePages::kEnabled;
  const Length N = kPagesPerHugePage;
  ASSERT_GE(N, Length(16));

  std::vector<PAlloc> kept = AllocateVector(N - Length(4));
  ASSERT_EQ(filler_.size(), NHugePages(1));
  PAlloc pa = kept.front();
  PAlloc rel = AllocateWithSpanAllocInfo(Length(4), pa.span_alloc_info);
  ASSERT_EQ(rel.pt, pa.pt);

  Delete(rel);
  ASSERT_EQ(ReleasePages(Length(4)), Length(4));
  ASSERT_EQ(pa.pt->free_pages(), Length(4));
  ASSERT_EQ(pa.pt->released_pages(), Length(4));
  ASSERT_EQ(filler_.used_pages_in_released(), N - Length(4));

  FakePageFlags pageflags;
  FakeResidency residency;
  MarkUnbackedInResidency(rel, pageflags, residency, /*mark_swapped=*/true);

  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  EXPECT_EQ(GetHugePageTreatmentStats().collapse_succeeded, NHugePages(1));
  {
    PageHeapSpinLockHolder l;
    EXPECT_TRUE(pa.pt->GetHugePageResidencyState().unbacked.IsZero());
    EXPECT_TRUE(pa.pt->GetHugePageResidencyState().swapped.IsZero());
  }
  ExpectTrackerReleaseState(pa.pt, {.released_pages = Length(0),
                                    .unbroken = true,
                                    .unmapped_pages = Length(0),
                                    .used_pages_in_partial_released = Length(0),
                                    .n_partial_released = NHugePages(0)});
  EXPECT_EQ(filler_.used_pages_in_released(), Length(0));

  // Allocate from the previously released (now collapsed) 4-page range and
  // confirm that from_released is false.
  PAlloc reallocated = AllocateWithSpanAllocInfo(Length(4), pa.span_alloc_info);
  ASSERT_EQ(reallocated.pt, pa.pt);
  EXPECT_EQ(reallocated.p, rel.p);
  EXPECT_FALSE(reallocated.from_released);
  EXPECT_EQ(filler_.previously_released_huge_pages(), NHugePages(0));

  Delete(reallocated);
  DeleteVector(kept);
}

TEST_F(FillerTest, CollapseSubreleasedTrackerFlagStateTransitions) {
  randomize_density_ = false;
  const Length N = kPagesPerHugePage;
  ASSERT_GE(N, Length(16));

  // Allocate N - 8 pages, allocate 4 pages, allocate 4 pages, then free one
  // 4-page chunk and release it, and free the other 4-page chunk without
  // releasing so the tracker sits on regular_alloc_partial_released_ with
  // released_pages() == 4 and free_pages() == 8.
  std::vector<PAlloc> kept = AllocateVector(N - Length(8));
  ASSERT_EQ(filler_.size(), NHugePages(1));
  PAlloc pa = kept.front();
  PAlloc rel = AllocateWithSpanAllocInfo(Length(4), pa.span_alloc_info);
  PAlloc free_unreleased =
      AllocateWithSpanAllocInfo(Length(4), pa.span_alloc_info);
  ASSERT_EQ(rel.pt, pa.pt);
  ASSERT_EQ(free_unreleased.pt, pa.pt);

  Delete(rel);
  ASSERT_EQ(ReleasePages(Length(4)), Length(4));
  Delete(free_unreleased);

  ExpectTrackerReleaseState(pa.pt,
                            {.released_pages = Length(4),
                             .unbroken = false,
                             .unmapped_pages = Length(4),
                             .used_pages_in_partial_released = N - Length(8),
                             .n_partial_released = NHugePages(1)});

  // Mark the exact released allocation range `rel` as unbacked in residency
  // (well below kMaxUnbackedPagesForCollapse = 64 native pages on 8K/4K).
  FakePageFlags pageflags;
  FakeResidency residency;
  MarkUnbackedInResidency(rel, pageflags, residency);

  // 1. Start with CollapseReleasedHugePages::kDisabled: released trackers are
  // skipped.
  collapse_released_ = CollapseReleasedHugePages::kDisabled;
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  EXPECT_EQ(GetHugePageTreatmentStats().collapse_succeeded, NHugePages(0));
  ExpectTrackerReleaseState(pa.pt,
                            {.released_pages = Length(4),
                             .unbroken = false,
                             .unmapped_pages = Length(4),
                             .used_pages_in_partial_released = N - Length(8),
                             .n_partial_released = NHugePages(1)});

  // 2. Transition to CollapseReleasedHugePages::kEnabled on the same filler
  // instance: collapse succeeds and clears released pages and unmapped
  // accounting.
  FakeClock::Advance(kRecordInterval + absl::Minutes(1));
  collapse_released_ = CollapseReleasedHugePages::kEnabled;
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);

  EXPECT_EQ(GetHugePageTreatmentStats().collapse_succeeded, NHugePages(1));
  ExpectTrackerReleaseState(pa.pt, {.released_pages = Length(0),
                                    .unbroken = true,
                                    .unmapped_pages = Length(0),
                                    .used_pages_in_partial_released = Length(0),
                                    .n_partial_released = NHugePages(0)});

  // 3. Subrelease 4 of the 8 free pages again, then transition back from
  // kEnabled to kDisabled on the same filler instance: the subreleased tracker
  // is skipped again and its released state remains intact.
  PAlloc keep_half_free =
      AllocateWithSpanAllocInfo(Length(4), pa.span_alloc_info);
  ASSERT_EQ(keep_half_free.pt, pa.pt);
  ASSERT_EQ(ReleasePages(Length(4)), Length(4));
  Delete(keep_half_free);
  MarkUnbackedInResidency(rel, pageflags, residency);

  FakeClock::Advance(kRecordInterval + absl::Minutes(1));
  collapse_released_ = CollapseReleasedHugePages::kDisabled;
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);

  EXPECT_EQ(GetHugePageTreatmentStats().collapse_succeeded, NHugePages(1));
  ExpectTrackerReleaseState(pa.pt,
                            {.released_pages = Length(4),
                             .unbroken = false,
                             .unmapped_pages = Length(4),
                             .used_pages_in_partial_released = N - Length(8),
                             .n_partial_released = NHugePages(1)});

  DeleteVector(kept);
}

TEST_F(FillerTestWithSubreleaseUnbacked,
       ConcurrentSubreleaseDuringCollapseSkipsOnCollapseSuccess) {
  randomize_density_ = false;
  collapse_released_ = CollapseReleasedHugePages::kEnabled;
  const Length N = kPagesPerHugePage;
  ASSERT_GE(N, Length(16));

  // Target tracker `pa` sits on regular_alloc_partial_released_ with 4 pages
  // already released and 4 pages free-unreleased (scanned first by
  // TreatHugepageTrackers).
  std::vector<PAlloc> kept = AllocateVector(N - Length(8));
  ASSERT_EQ(filler_.size(), NHugePages(1));
  PAlloc pa = kept.front();

  PAlloc rel = AllocateWithSpanAllocInfo(Length(4), pa.span_alloc_info);
  PAlloc free_unreleased =
      AllocateWithSpanAllocInfo(Length(4), pa.span_alloc_info);
  ASSERT_EQ(rel.pt, pa.pt);
  ASSERT_EQ(free_unreleased.pt, pa.pt);

  // Control tracker `pa2` sits on regular_alloc_ (scanned second by
  // TreatHugepageTrackers) so its collapse runs strictly after
  // `pa.pt->Collapse` has completed and cleared BeingCollapsed().
  std::vector<PAlloc> kept2 = AllocateVector(N - Length(1));
  ASSERT_EQ(filler_.size(), NHugePages(2));
  PAlloc pa2 = kept2.front();
  ASSERT_NE(pa2.pt, pa.pt);

  Delete(rel);
  ASSERT_EQ(ReleasePages(Length(4)), Length(4));
  Delete(free_unreleased);

  FakePageFlags pageflags;
  FakeResidency residency;
  MarkUnbackedInResidency(rel, pageflags, residency, /*mark_swapped=*/true);
  pageflags.MarkHugePageBacked(pa2.p.start_addr(),
                               /*is_hugepage_backed=*/false);
  Bitmap<kMaxResidencyBits> empty_bitmap;
  residency.SetUnbackedAndSwappedBitmaps(pa2.p.start_addr(), empty_bitmap,
                                         empty_bitmap);
  pageflags.SetStaleBitmap(pa2.p.start_addr(), {});

  // While collapsing `pa2` (with pageheap_lock dropped, after `pa.pt->Collapse`
  // succeeded and cleared BeingCollapsed), temporarily allocate the 4-page
  // `rel` range (which had unbacked + swapped bits set in `residency` prior to
  // collapse), subrelease the other 4 free pages on `pa.pt` so
  // `released_since_selected` flips to true, and then free the `rel` range back
  // to `pa.pt` before Restore() runs. Because Treat() cleared `state.unbacked`
  // and `state.swapped` when `pa.pt`'s collapse succeeded, Restore() must not
  // subrelease those 4 re-backed pages via HandleReleaseFree() or
  // HandleUnbackedHugePage() when it falls through on
  // `released_since_selected == true`.
  collapse_.unlocked_hook_ = [&](Range r) {
    if (r.p == pa2.p) {
      EXPECT_EQ(collapse_.TimesCollapsed(pa.p.start_addr()), 1);
      EXPECT_FALSE(pa.pt->BeingCollapsed());
      PAlloc reallocated =
          AllocateWithSpanAllocInfo(Length(4), pa.span_alloc_info);
      EXPECT_EQ(reallocated.pt, pa.pt);
      EXPECT_EQ(reallocated.p, rel.p);
      EXPECT_FALSE(reallocated.from_released);
      EXPECT_EQ(ReleasePages(Length(4)), Length(4));
      {
        PageHeapSpinLockHolder l;
        EXPECT_TRUE(pa.pt->GetHugePageResidencyState().released_since_selected);
      }
      Delete(reallocated);
    }
  };
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  collapse_.unlocked_hook_ = nullptr;

  // Both userspace collapses succeeded, and clearing state.unbacked /
  // state.swapped on collapse prevented Restore() from re-subreleasing the 4
  // free unreleased pages on `pa.pt`.
  EXPECT_EQ(GetHugePageTreatmentStats().collapse_succeeded, NHugePages(2));
  EXPECT_EQ(GetHugePageTreatmentStats().treated_pages_subreleased, Length(0));
  EXPECT_EQ(GetHugePageTreatmentStats().treated_pages_unbacked_subreleased,
            Length(0));
  EXPECT_EQ(collapse_.TimesCollapsed(pa.p.start_addr()), 1);
  EXPECT_EQ(collapse_.TimesCollapsed(pa2.p.start_addr()), 1);

  {
    PageHeapSpinLockHolder l;
    // Control tracker `pa2.pt` had no concurrent subrelease, so its collapse
    // kept maybe_hugepage_backed = true and unbroken = true.
    EXPECT_TRUE(pa2.pt->GetHugePageResidencyState().maybe_hugepage_backed);
    EXPECT_TRUE(pa2.pt->unbroken());

    // Target tracker `pa.pt` was concurrently subreleased (4 of 8 free pages)
    // after its collapse succeeded: Restore() observed
    // released_since_selected == true and reset maybe_hugepage_backed to false,
    // while keeping unbacked and swapped bitmaps cleared and leaving the other
    // 4 free pages backed.
    EXPECT_FALSE(pa.pt->GetHugePageResidencyState().maybe_hugepage_backed);
    EXPECT_TRUE(pa.pt->GetHugePageResidencyState().unbacked.IsZero());
    EXPECT_TRUE(pa.pt->GetHugePageResidencyState().swapped.IsZero());
  }
  ExpectTrackerReleaseState(pa.pt,
                            {.released_pages = Length(4),
                             .unbroken = false,
                             .unmapped_pages = Length(4),
                             .used_pages_in_partial_released = N - Length(8),
                             .n_partial_released = NHugePages(1)});
  EXPECT_EQ(filler_.used_pages_in_released(), Length(0));

  DeleteVector(kept);
  DeleteVector(kept2);
  DrainFreedTrackers();
}

TEST_F(FillerTest, ConcurrentSubreleaseBlockedWhileBeingCollapsed) {
  randomize_density_ = false;
  collapse_released_ = CollapseReleasedHugePages::kEnabled;
  const Length N = kPagesPerHugePage;
  ASSERT_GE(N, Length(16));

  std::vector<PAlloc> kept = AllocateVector(N - Length(8));
  ASSERT_EQ(filler_.size(), NHugePages(1));
  PAlloc pa = kept.front();
  PAlloc rel = AllocateWithSpanAllocInfo(Length(4), pa.span_alloc_info);
  PAlloc free_unreleased =
      AllocateWithSpanAllocInfo(Length(4), pa.span_alloc_info);
  ASSERT_EQ(rel.pt, pa.pt);
  ASSERT_EQ(free_unreleased.pt, pa.pt);

  Delete(rel);
  ASSERT_EQ(ReleasePages(Length(4)), Length(4));
  Delete(free_unreleased);

  FakePageFlags pageflags;
  FakeResidency residency;
  MarkUnbackedInResidency(rel, pageflags, residency);

  int hook_calls = 0;
  collapse_.unlocked_hook_ = [&](Range r) {
    ++hook_calls;
    EXPECT_EQ(r.p, pa.p);
    EXPECT_TRUE(pa.pt->BeingCollapsed());
    // Attempting to subrelease more pages while BeingCollapsed() is true must
    // skip `pa.pt` and release 0 pages.
    EXPECT_EQ(ReleasePages(Length(4)), Length(0));
    EXPECT_EQ(pa.pt->released_pages(), Length(4));
  };
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  collapse_.unlocked_hook_ = nullptr;
  EXPECT_EQ(hook_calls, 1);

  EXPECT_EQ(GetHugePageTreatmentStats().collapse_succeeded, NHugePages(1));
  ExpectTrackerReleaseState(pa.pt, {.released_pages = Length(0),
                                    .unbroken = true,
                                    .unmapped_pages = Length(0),
                                    .used_pages_in_partial_released = Length(0),
                                    .n_partial_released = NHugePages(0)});

  DeleteVector(kept);
}

TEST_F(FillerTest, ConcurrentPutEmptiesSubreleasedTrackerDuringCollapse) {
  randomize_density_ = false;
  const Length N = kPagesPerHugePage;

  for (CollapseReleasedHugePages mode :
       {CollapseReleasedHugePages::kEnabled,
        CollapseReleasedHugePages::kDisabled}) {
    collapse_released_ = mode;

    // Allocate 1 page and subrelease all remaining N - 1 free pages so the
    // tracker is marked broken (`unbroken() == false`).
    PAlloc pa = Allocate(Length(1));
    ASSERT_EQ(filler_.size(), NHugePages(1));
    ASSERT_EQ(ReleasePages(N - Length(1)), N - Length(1));
    ASSERT_FALSE(pa.pt->unbroken());

    if (mode == CollapseReleasedHugePages::kDisabled) {
      // Refill and free the N - 1 pages without subreleasing so
      // `released() == false` while `unbroken()` remains false (eligible for
      // collapse under kDisabled).
      PAlloc refilled =
          AllocateWithSpanAllocInfo(N - Length(1), pa.span_alloc_info);
      ASSERT_EQ(refilled.pt, pa.pt);
      Delete(refilled);
      ASSERT_FALSE(pa.pt->released());
      ASSERT_FALSE(pa.pt->unbroken());
    } else {
      ASSERT_EQ(pa.pt->released_pages(), N - Length(1));
      ASSERT_EQ(filler_.unmapped_pages(), N - Length(1));
    }

    FakePageFlags pageflags;
    FakeResidency residency;
    MarkUnbackedInResidency(pa, pageflags, residency);

    PageTracker* tracker = pa.pt;
    int hook_calls = 0;
    collapse_.unlocked_hook_ = [&](Range r) {
      ++hook_calls;
      EXPECT_EQ(r.p, pa.p);
      EXPECT_TRUE(tracker->BeingCollapsed());
      // Free the last allocated page while pageheap_lock is dropped during
      // Collapse(). Because `tracker` is pinned by kCollapse, Put() parks it on
      // fully_freed_trackers_ instead of returning it immediately.
      EXPECT_FALSE(DeleteRaw(pa));
      EXPECT_TRUE(tracker->fully_freed());
    };
    FakeClock::Advance(kRecordInterval + absl::Minutes(1));
    TreatHugepageTrackers(EnableCollapse::kEnabled,
                          EnableUnfilteredCollapse::kDisabled, &pageflags,
                          &residency);
    collapse_.unlocked_hook_ = nullptr;
    EXPECT_EQ(hook_calls, 1);

    // When Collapse() re-acquired pageheap_lock after the syscall succeeded, it
    // observed tracker->fully_freed(), cleared its released pages (when
    // kEnabled), and marked it unbroken.
    EXPECT_TRUE(tracker->fully_freed());
    EXPECT_FALSE(tracker->released());
    EXPECT_EQ(tracker->released_pages(), Length(0));
    EXPECT_TRUE(tracker->unbroken());
    EXPECT_EQ(filler_.unmapped_pages(), Length(0));

    EXPECT_EQ(DrainFreedTrackers(), 1);
    if (mode == CollapseReleasedHugePages::kEnabled) {
      EXPECT_EQ(ReleasePages(Length(0)), Length(0));
    }
    CheckStats();
  }
}

TEST_F(FillerTest, AvoidArbitraryQuarantineVMGrowth) {
  const Length N = kPagesPerHugePage;
  // Guarantee we have a ton of released pages go empty.
  for (int i = 0; i < 10 * 1000; ++i) {
    auto half1 = AllocateVector(N / 2);
    auto half2 = AllocateVector(N / 2);
    DeleteVector(half1);
    ASSERT_EQ(ReleasePages(N / 2), N / 2);
    DeleteVector(half2);
  }

  auto s = filler_.stats();
  EXPECT_LE(s.system_bytes, 1024 * 1024 * 1024);
}

TEST_F(FillerTest, StronglyPreferNonDonated) {
  // We donate several huge pages of varying fullnesses. Then we make several
  // allocations that would be perfect fits for the donated hugepages, *after*
  // making one allocation that won't fit, to ensure that a huge page is
  // contributed normally. Finally, we verify that we can still get the
  // donated huge pages back. (I.e. they weren't used.)
  std::vector<std::vector<PAlloc>> donated;
  SpanAllocInfo info = {1, AccessDensityPrediction::kSparse};
  ASSERT_GE(kPagesPerHugePage, Length(10));
  for (auto i = Length(1); i <= Length(3); ++i) {
    donated.push_back(AllocateVectorWithSpanAllocInfo(kPagesPerHugePage - i,
                                                      info,
                                                      /*donated=*/true));
  }

  std::vector<std::vector<PAlloc>> regular;
  // Only sparsely-accessed spans are allocated from donated hugepages.  So
  // create a hugepage with a sparsely-accessed span.  The test should prefer
  // this hugepage for sparsely-accessed spans and should allocate a new
  // hugepage for densely-accessed spans.
  regular.push_back(AllocateVectorWithSpanAllocInfo(Length(4), info));

  for (auto i = Length(3); i >= Length(1); --i) {
    regular.push_back(AllocateVector(i));
  }

  for (const std::vector<PAlloc>& alloc : donated) {
    // All the donated huge pages should be freeable.
    EXPECT_TRUE(DeleteVector(alloc));
  }

  for (const std::vector<PAlloc>& alloc : regular) {
    DeleteVector(alloc);
  }
}

// Firstly generates a peak (long-term demand peak) and waits for
// time interval a. Then, it generates a higher peak plus a short-term
// fluctuation peak, and waits for time interval b. It then generates a
// trough in demand and tries to subrelease. Finally, it waits for time
// interval c to generate the highest peak for evaluating subrelease
// correctness. Skip subrelease selects those demand points using provided
// time intervals.
void FillerTest::GenerateDemandPatternForSubrelease(
    SpanAllocInfo allocation_info, absl::Duration a, absl::Duration b,
    absl::Duration c, SkipSubreleaseIntervals intervals,
    bool expected_subrelease, bool release_partial) {
  const Length N = kPagesPerHugePage;
  // First peak: min_demand 1 page, max_demand 1N, diff (N - 1).
  std::vector<PAlloc> peak1a =
      AllocateVectorWithSpanAllocInfo(3 * N / 4, allocation_info);
  ASSERT_TRUE(!peak1a.empty());
  std::vector<PAlloc> peak1b =
      AllocateVectorWithSpanAllocInfo(N / 4, allocation_info);
  ASSERT_TRUE(!peak1b.empty());
  FakeClock::Advance(a);
  // Second peak: min_demand 0, max_demand 2N.
  DeleteVector(peak1a);
  DeleteVector(peak1b);

  std::vector<PAlloc> half =
      AllocateVectorWithSpanAllocInfo(N / 2, allocation_info);
  ASSERT_TRUE(!half.empty());
  std::vector<PAlloc> tiny1 =
      AllocateVectorWithSpanAllocInfo(N / 4, allocation_info);
  ASSERT_TRUE(!tiny1.empty());
  std::vector<PAlloc> tiny2 =
      AllocateVectorWithSpanAllocInfo(N / 4, allocation_info);
  ASSERT_TRUE(!tiny2.empty());

  // To force a peak, we allocate 3/4 and 1/4 of a huge page.  This is
  // necessary after we delete `half` below, as a half huge page for the
  // peak would fill into the gap previously occupied by it.
  std::vector<PAlloc> peak2a =
      AllocateVectorWithSpanAllocInfo(3 * N / 4, allocation_info);
  ASSERT_TRUE(!peak2a.empty());
  std::vector<PAlloc> peak2b =
      AllocateVectorWithSpanAllocInfo(N / 4, allocation_info);
  ASSERT_TRUE(!peak2b.empty());
  EXPECT_EQ(filler_.used_pages(), 2 * N);
  DeleteVector(peak2a);
  DeleteVector(peak2b);
  // Drops max_demand to N - 1 for dense allocations or 1 / 2 for sparse
  // allocations, and min_demand to 0.5N.
  FakeClock::Advance(b);
  DeleteVector(half);
  EXPECT_EQ(filler_.free_pages(), Length(N / 2));
  // The number of released pages is limited to the number of free pages.
  if (release_partial) {
    EXPECT_EQ(expected_subrelease ? N / 2 : Length(0),
              ReleasePartialPages(10 * N, intervals));
  } else {
    EXPECT_EQ(expected_subrelease ? N / 2 : Length(0),
              ReleasePages(10 * N, intervals));
  }
  FakeClock::Advance(c);
  // Third peak: min_demand 1 + 1/2 N page, max_demand (2+1/2)N.
  std::vector<PAlloc> peak3a =
      AllocateVectorWithSpanAllocInfo(3 * N / 4, allocation_info);
  ASSERT_TRUE(!peak3a.empty());
  std::vector<PAlloc> peak3b =
      AllocateVectorWithSpanAllocInfo(N / 4, allocation_info);
  ASSERT_TRUE(!peak3b.empty());
  std::vector<PAlloc> peak4a =
      AllocateVectorWithSpanAllocInfo(3 * N / 4, allocation_info);
  ASSERT_TRUE(!peak4a.empty());
  std::vector<PAlloc> peak4b =
      AllocateVectorWithSpanAllocInfo(N / 4, allocation_info);
  ASSERT_TRUE(!peak4b.empty());
  DeleteVector(tiny1);
  DeleteVector(tiny2);
  DeleteVector(peak3a);
  DeleteVector(peak3b);
  DeleteVector(peak4a);
  DeleteVector(peak4b);

  EXPECT_EQ(filler_.used_pages(), Length(0));
  EXPECT_EQ(filler_.unmapped_pages(), Length(0));
  EXPECT_EQ(filler_.free_pages(), Length(0));
  // It does not matter how much we release here, we check the final state
  // anyhow.
  if (release_partial) {
    ReleasePartialPages(10 * N);
  } else {
    ReleasePages(10 * N);
  }
  // Triggers tracker update via allocation, which also tiggers subrelease
  // correctness evaluation.
  FakeClock::Advance(absl::Seconds(1));
  std::vector<PAlloc> peak5 =
      AllocateVectorWithSpanAllocInfo(N / 2, allocation_info);
  ASSERT_TRUE(!peak5.empty());
  DeleteVector(peak5);
  EXPECT_EQ(filler_.used_pages(), Length(0));
  EXPECT_EQ(filler_.unmapped_pages(), Length(0));
  EXPECT_EQ(filler_.free_pages(), Length(0));
  EXPECT_EQ(Length(0), ReleasePages(10 * N));

  // Insert a time gap to make the pattern as a "history".
  FakeClock::Advance(absl::Minutes(30));
}

void FillerTest::SkipSubreleaseTest(AccessDensityPrediction density,
                                    bool release_partial) {
  size_t n_objects = density == AccessDensityPrediction::kSparse
                         ? 1
                         : kPagesPerHugePage.raw_num();
  SpanAllocInfo info = {n_objects, density};

  {
    // Uses peak interval for skipping subrelease. We should correctly skip
    // 128 pages.
    SCOPED_TRACE("demand_pattern 1");
    GenerateDemandPatternForSubrelease(
        info, absl::Minutes(2), absl::Minutes(1), absl::Minutes(3),
        SkipSubreleaseIntervals{.peak_interval = absl::Minutes(3)},
        /*expected_subrelease=*/false, release_partial);
  }
  {
    // Repeats the "demand_pattern 1" test with additional short-term and
    // long-term intervals, to show that skip-subrelease prioritizes using
    // peak_interval.
    SCOPED_TRACE("demand_pattern 2");
    GenerateDemandPatternForSubrelease(
        info, absl::Minutes(2), absl::Minutes(1), absl::Minutes(3),
        SkipSubreleaseIntervals{.peak_interval = absl::Minutes(3),
                                .short_interval = absl::Milliseconds(10),
                                .long_interval = absl::Milliseconds(20)},
        /*expected_subrelease=*/false, release_partial);
  }
  {
    // Uses peak interval for skipping subrelease, subreleasing all free
    // pages. The short-term interval is not used, as we prioritize using
    // demand peak. For dense allocations, we skipped 1/2 N - 1 pages,
    // allowed to release 1 page (but Filler releases all free pages anyhow).
    SCOPED_TRACE("demand_pattern 3");
    GenerateDemandPatternForSubrelease(
        info, absl::Minutes(6), absl::Minutes(3), absl::Minutes(3),
        SkipSubreleaseIntervals{.peak_interval = absl::Minutes(2),
                                .short_interval = absl::Minutes(5)},
        /*expected_subrelease=*/true, release_partial);
  }
  {
    // Skip subrelease feature is disabled if all intervals are zero.
    SCOPED_TRACE("demand_pattern 4");
    GenerateDemandPatternForSubrelease(
        info, absl::Minutes(1), absl::Minutes(1), absl::Minutes(4),
        SkipSubreleaseIntervals{}, /*expected_subrelease=*/true,
        release_partial);
  }
  {
    // Uses short-term and long-term intervals for skipping subrelease. It
    // incorrectly skips 128 pages.
    SCOPED_TRACE("demand_pattern 5");
    GenerateDemandPatternForSubrelease(
        info, absl::Minutes(3), absl::Minutes(2), absl::Minutes(7),
        SkipSubreleaseIntervals{.short_interval = absl::Minutes(3),
                                .long_interval = absl::Minutes(6)},
        /*expected_subrelease=*/false, release_partial);
  }
  {
    // Uses short-term and long-term intervals for skipping subrelease, no
    // skipping. For dense allocation, we skipped 1/2 N - 1 pages, allowed to
    // release 1 page (but Filler releases all free pages anyhow).
    SCOPED_TRACE("demand_pattern 6");
    GenerateDemandPatternForSubrelease(
        info, absl::Minutes(4), absl::Minutes(2), absl::Minutes(3),
        SkipSubreleaseIntervals{.short_interval = absl::Minutes(1),
                                .long_interval = absl::Minutes(2)},
        /*expected_subrelease=*/true, release_partial);
  }
  {
    // Uses only short-term interval for skipping subrelease. It correctly
    // skips 128 pages.
    SCOPED_TRACE("demand_pattern 7");
    GenerateDemandPatternForSubrelease(
        info, absl::Minutes(4), absl::Minutes(2), absl::Minutes(3),
        SkipSubreleaseIntervals{.short_interval = absl::Minutes(3)},
        /*expected_subrelease=*/false, release_partial);
  }
  {
    // Uses only long-term interval for skipping subrelease, no skipping.
    SCOPED_TRACE("demand_pattern 8");
    GenerateDemandPatternForSubrelease(
        info, absl::Minutes(4), absl::Minutes(2), absl::Minutes(3),
        SkipSubreleaseIntervals{.long_interval = absl::Minutes(2)},
        /*expected_subrelease=*/true, release_partial);
  }

  FakePageFlags pageflags;
  std::string buffer = PrintToString(1024 * 1024, [&](Printer& printer) {
    PageHeapSpinLockHolder l;
    filler_.Print(printer, true, pageflags);
  });
  if (density == AccessDensityPrediction::kSparse) {
    EXPECT_THAT(buffer, testing::HasSubstr(R"(
HugePageFiller: Since the start of the execution, 4 subreleases (512 pages) were skipped due to either recent (120s) peaks, or the sum of short-term (0s) fluctuations and long-term (120s) trends.
HugePageFiller: 75.0000% of decisions confirmed correct, 0 pending (75.0000% of pages, 0 pending), as per anticipated 300s realized fragmentation.
)"));
  } else {
    EXPECT_THAT(buffer, testing::HasSubstr(R"(
HugePageFiller: Since the start of the execution, 6 subreleases (766 pages) were skipped due to either recent (120s) peaks, or the sum of short-term (0s) fluctuations and long-term (120s) trends.
HugePageFiller: 83.3333% of decisions confirmed correct, 0 pending (83.2898% of pages, 0 pending), as per anticipated 300s realized fragmentation.
)"));
  }
}

TEST_F(FillerTest, SkipSubrelease_PartialReleaseDenseAllocation) {
  // This test is sensitive to the number of pages per hugepage, as we are
  // printing raw stats.
  if (kPagesPerHugePage != Length(256)) {
    GTEST_SKIP();
  }
  SkipSubreleaseTest(AccessDensityPrediction::kDense, /*release_partial=*/true);
}

TEST_F(FillerTest, SkipSubrelease_PartialReleaseSparseAllocation) {
  if (kPagesPerHugePage != Length(256)) {
    GTEST_SKIP();
  }
  SkipSubreleaseTest(AccessDensityPrediction::kSparse,
                     /*release_partial=*/true);
}

TEST_F(FillerTest, SkipSubrelease_DenseAllocation) {
  if (kPagesPerHugePage != Length(256)) {
    GTEST_SKIP();
  }
  SkipSubreleaseTest(AccessDensityPrediction::kDense,
                     /*release_partial=*/false);
}

TEST_F(FillerTest, SkipSubrelease_SparseAllocation) {
  if (kPagesPerHugePage != Length(256)) {
    GTEST_SKIP();
  }
  SkipSubreleaseTest(AccessDensityPrediction::kSparse,
                     /*release_partial=*/false);
}

TEST_F(FillerTest, RecordFeatureVectorTest) {
  SpanAllocInfo info_sparsely_accessed = {2, AccessDensityPrediction::kSparse};
  PAlloc small_alloc =
      AllocateWithSpanAllocInfo(Length(1), info_sparsely_accessed);
  small_alloc.pt->SetTagState({.sampled_for_tagging = true});
  EXPECT_EQ(small_alloc.pt->features().allocations, 0);
  EXPECT_EQ(small_alloc.pt->features().objects, 0);
  EXPECT_EQ(small_alloc.pt->features().allocation_time, 0);
  EXPECT_EQ(small_alloc.pt->features().longest_free_range, Length(256));
  EXPECT_EQ(small_alloc.pt->features().is_hugepage_backed, false);
  EXPECT_EQ(small_alloc.pt->features().density, false);
  EXPECT_EQ(small_alloc.pt->last_page_allocation_time(), 0);

  FakeClock::Advance(absl::Seconds(5));
  PAlloc small_alloc2 =
      AllocateWithSpanAllocInfo(Length(5), info_sparsely_accessed);
  auto small_alloc2_time = FakeClock::now();
  EXPECT_EQ(small_alloc.pt, small_alloc2.pt);
  EXPECT_EQ(small_alloc.pt->features().allocations, 1);
  EXPECT_EQ(small_alloc.pt->features().objects, 2);
  EXPECT_FLOAT_EQ(small_alloc.pt->features().allocation_time, 0);
  EXPECT_EQ(small_alloc.pt->features().longest_free_range, Length(255));
  EXPECT_EQ(small_alloc.pt->features().is_hugepage_backed, false);
  EXPECT_EQ(small_alloc.pt->features().density, false);
  EXPECT_EQ(small_alloc.pt->last_page_allocation_time(), small_alloc2_time);

  FakeClock::Advance(absl::Seconds(10));
  PAlloc small_alloc3 =
      AllocateWithSpanAllocInfo(Length(10), info_sparsely_accessed);
  EXPECT_EQ(small_alloc.pt, small_alloc3.pt);
  EXPECT_EQ(small_alloc.pt->features().allocations, 2);
  EXPECT_EQ(small_alloc.pt->features().objects, 4);
  EXPECT_FLOAT_EQ(small_alloc.pt->features().allocation_time,
                  small_alloc2_time);
  EXPECT_EQ(small_alloc.pt->features().longest_free_range, Length(250));
  EXPECT_EQ(small_alloc.pt->features().is_hugepage_backed, false);
  EXPECT_EQ(small_alloc.pt->features().density, false);
  EXPECT_EQ(small_alloc.pt->last_page_allocation_time(), FakeClock::now());

  // Test dense spans.
  SpanAllocInfo info_densely_accessed = {128, AccessDensityPrediction::kDense};
  PAlloc large_alloc =
      AllocateWithSpanAllocInfo(Length(1), info_densely_accessed);
  large_alloc.pt->SetTagState({.sampled_for_tagging = true});
  EXPECT_NE(large_alloc.pt, small_alloc.pt);
  EXPECT_EQ(large_alloc.pt->features().allocations, 0);
  EXPECT_EQ(large_alloc.pt->features().objects, 0);
  EXPECT_FLOAT_EQ(large_alloc.pt->features().allocation_time, 0);
  EXPECT_EQ(large_alloc.pt->features().longest_free_range, Length(256));
  EXPECT_EQ(large_alloc.pt->features().is_hugepage_backed, false);
  // Density is false because it defaults to false and lags behind by
  // one allocation.
  EXPECT_EQ(large_alloc.pt->features().density, false);
  // The allocation time was not updated as this is the first allocation on pt.
  EXPECT_EQ(large_alloc.pt->last_page_allocation_time(), 0);

  FakeClock::Advance(absl::Seconds(10));
  std::vector<PAlloc> large_allocs =
      AllocateVectorWithSpanAllocInfo(Length(100), info_densely_accessed);
  auto large_allocs_time = FakeClock::now();
  EXPECT_EQ(large_alloc.pt->features().allocations, 100);
  EXPECT_EQ(large_alloc.pt->features().objects, 100 * 128);
  // Allocated 100 small objects in a tight loop so the allocation time and last
  // allocation time are all set to "now".
  EXPECT_FLOAT_EQ(large_alloc.pt->features().allocation_time,
                  large_allocs_time);
  EXPECT_EQ(large_alloc.pt->features().longest_free_range, Length(156));
  EXPECT_EQ(large_alloc.pt->features().density, true);
  EXPECT_EQ(large_alloc.pt->features().is_hugepage_backed, false);
  EXPECT_EQ(large_alloc.pt->last_page_allocation_time(), large_allocs_time);

  FakeClock::Advance(absl::Seconds(10));
  PAlloc large_alloc2 =
      AllocateWithSpanAllocInfo(Length(1), info_densely_accessed);
  EXPECT_EQ(large_alloc.pt->features().allocations, 101);
  EXPECT_EQ(large_alloc.pt->features().objects, 101 * 128);
  EXPECT_FLOAT_EQ(large_alloc.pt->features().allocation_time,
                  large_allocs_time);
  EXPECT_EQ(large_alloc.pt->features().longest_free_range, Length(155));
  EXPECT_EQ(large_alloc.pt->features().is_hugepage_backed, false);
  EXPECT_EQ(large_alloc.pt->features().density, true);
  EXPECT_EQ(large_alloc.pt->last_page_allocation_time(), FakeClock::now());

  Delete(small_alloc);
  Delete(small_alloc2);
  Delete(small_alloc3);

  Delete(large_alloc);
  Delete(large_alloc2);
  for (auto& alloc : large_allocs) {
    Delete(alloc);
  }
}

TEST_F(FillerTest, PrintFeatureVectorTest) {
  FakePageFlags pageflags;
  const Length N = kPagesPerHugePage;
  SpanAllocInfo info_sparsely_accessed = {1, AccessDensityPrediction::kSparse};
  SpanAllocInfo info_densely_accessed = {2, AccessDensityPrediction::kDense};
  PAlloc small_alloc = AllocateWithSpanAllocInfo(N / 4, info_sparsely_accessed);
  small_alloc.pt->SetTagState({.sampled_for_tagging = true});
  std::string buffer = PrintToString(1024 * 1024, [&](Printer& printer) {
    PageHeapSpinLockHolder l;
    filler_.Print(printer, true, pageflags);
  });
  EXPECT_THAT(buffer, testing::HasSubstr(R"(
HugePageFiller: Allocations: 0, Longest Free Range: 256, Objects: 0, Is Hugepage Backed?: 0, Density: 0, Reallocation Time: 0.000000
)"));

  FakeClock::Advance(absl::Seconds(100));
  PAlloc small_alloc2 =
      AllocateWithSpanAllocInfo(N / 4, info_sparsely_accessed);
  EXPECT_EQ(small_alloc.pt, small_alloc2.pt);
  EXPECT_EQ(small_alloc.pt->features().allocation_time, 0);
  EXPECT_EQ(small_alloc.pt->last_page_allocation_time(),
            static_cast<uint64_t>(100 * FakeClock::freq()) + 1234);
  EXPECT_EQ(small_alloc.pt->features().allocation_time, 0);
  buffer = PrintToString(1024 * 1024, [&](Printer& printer) {
    PageHeapSpinLockHolder l;
    filler_.Print(printer, true, pageflags);
  });
  EXPECT_THAT(buffer, testing::HasSubstr(R"(
HugePageFiller: Allocations: 1, Longest Free Range: 192, Objects: 1, Is Hugepage Backed?: 0, Density: 0, Reallocation Time: 100.000001
)"));

  PAlloc large_alloc =
      AllocateWithSpanAllocInfo(Length(1), info_densely_accessed);
  large_alloc.pt->SetTagState({.sampled_for_tagging = true});
  FakeClock::Advance(absl::Seconds(100));

  PAlloc large_alloc2 =
      AllocateWithSpanAllocInfo(Length(1), info_densely_accessed);
  EXPECT_EQ(large_alloc.pt, large_alloc2.pt);

  pageflags.MarkHugePageBacked(large_alloc.pt->location().start_addr(), true);
  buffer = PrintToString(1024 * 1024, [&](Printer& printer) {
    PageHeapSpinLockHolder l;
    filler_.Print(printer, true, pageflags);
  });
  // The reallocation time is: "now" - default allocation time (0) as pt does
  // not track the time for its first allocation.
  EXPECT_THAT(buffer, testing::HasSubstr(R"(
HugePageFiller: Allocations: 1, Longest Free Range: 255, Objects: 2, Is Hugepage Backed?: 0, Density: 1, Reallocation Time: 200.000001
)"));

  FakeClock::Advance(absl::Seconds(100));
  std::vector<PAlloc> large_allocs =
      AllocateVectorWithSpanAllocInfo(Length(100), info_densely_accessed);
  buffer = PrintToString(1024 * 1024, [&](Printer& printer) {
    PageHeapSpinLockHolder l;
    filler_.Print(printer, true, pageflags);
  });
  // Time delta is 0 here because the clock is not advanced during vector
  // allocation.
  EXPECT_THAT(buffer, testing::HasSubstr(R"(
HugePageFiller: Allocations: 101, Longest Free Range: 155, Objects: 202, Is Hugepage Backed?: 0, Density: 1, Reallocation Time: 0.000000
)"));

  Delete(small_alloc);
  Delete(small_alloc2);
  Delete(large_alloc);
  Delete(large_alloc2);

  for (auto& alloc : large_allocs) {
    Delete(alloc);
  }
}

// A single hugepage holding exactly two allocations must be reported in the
// [2, 2] bucket of long_lived_hugepages_histogram once it is long-lived, the
// same bucket allocations_histogram already uses for it.
TEST_F(FillerTest, LongLivedHugepagesHistogramBuckets) {
  FakePageFlags pageflags;
  const SpanAllocInfo info = {1, AccessDensityPrediction::kSparse};
  PAlloc a1 = AllocateWithSpanAllocInfo(Length(1), info);
  PAlloc a2 = AllocateWithSpanAllocInfo(Length(1), info);
  ASSERT_EQ(a1.pt, a2.pt);
  ASSERT_EQ(filler_.size(), NHugePages(1));

  // Exceed kLongLivedLifetime (100 s).
  FakeClock::Advance(absl::Seconds(101));

  std::string pbtxt = PrintToString(1024 * 1024, [&](PbtxtRegion& region) {
    PageHeapSpinLockHolder l;
    filler_.PrintInPbtxt(region, pageflags);
  });
  EXPECT_THAT(pbtxt,
              testing::HasSubstr("allocations_histogram { lower_bound: 2 "
                                 "upper_bound: 2 value: 1}"));
  EXPECT_THAT(pbtxt,
              testing::HasSubstr("long_lived_hugepages_histogram { "
                                 "lower_bound: 2 upper_bound: 2 value: 1}"));
  EXPECT_THAT(pbtxt, testing::Not(testing::HasSubstr(
                         "long_lived_hugepages_histogram { lower_bound: 1")));

  std::string text = PrintToString(1024 * 1024, [&](Printer& printer) {
    PageHeapSpinLockHolder l;
    filler_.Print(printer, true, pageflags);
  });
  EXPECT_THAT(text, testing::HasSubstr(R"(
HugePageFiller: # of sparsely-accessed regular hps with a<= # of allocations <b
HugePageFiller: <  1<=     0 <  2<=     1 <  3<=     0)"));
  EXPECT_THAT(text, testing::HasSubstr(R"(
HugePageFiller: # of hps with lifetime >= 100000 ms.
HugePageFiller: # of sparsely-accessed regular hps with a <= # of allocations < b
HugePageFiller: <  1<=     0 <  2<=     1 <  3<=     0)"));

  Delete(a1);
  Delete(a2);
}

TEST_F(FillerTest, LiveLifetimeTelemetryTest) {
  // This test is sensitive to the number of pages per hugepage, as we are
  // printing raw stats.
  if (kPagesPerHugePage != Length(256)) {
    GTEST_SKIP();
  }

  FakePageFlags pageflags;
  const Length N = kPagesPerHugePage;
  SpanAllocInfo info_sparsely_accessed = {1, AccessDensityPrediction::kSparse};
  PAlloc small_alloc = AllocateWithSpanAllocInfo(N / 4, info_sparsely_accessed);
  PAlloc large_alloc =
      AllocateWithSpanAllocInfo(3 * N / 4, info_sparsely_accessed);

  std::string buffer = PrintToString(1024 * 1024, [&](Printer& printer) {
    PageHeapSpinLockHolder l;
    filler_.Print(printer, true, pageflags);
  });
  EXPECT_THAT(buffer, testing::HasSubstr(R"(
HugePageFiller: # of sparsely-accessed regular hps with live lifetime a <= # hps < b
HugePageFiller: <   0 ms <=      1 <   1 ms <=      0 <  10 ms <=      0 < 100 ms <=      0 < 1000 ms <=      0 < 10000 ms <=      0
HugePageFiller: < 100000 ms <=      0 < 1000000 ms <=      0

HugePageFiller: # of hps with >= 224 free pages, with different lifetimes.
HugePageFiller: # of sparsely-accessed regular hps with lifetime a <= # hps < b
HugePageFiller: <   0 ms <=      0 <   1 ms <=      0 <  10 ms <=      0 < 100 ms <=      0 < 1000 ms <=      0 < 10000 ms <=      0
HugePageFiller: < 100000 ms <=      0 < 1000000 ms <=      0

HugePageFiller: # of hps with lifetime >= 100000 ms.
HugePageFiller: # of sparsely-accessed regular hps with a <= # of allocations < b
HugePageFiller: <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0 <  6<=     0
HugePageFiller: <  7<=     0 <  8<=     0 <  9<=     0 < 17<=     0 < 33<=     0 < 49<=     0
HugePageFiller: < 65<=     0 < 81<=     0 < 97<=     0 <113<=     0 <129<=     0 <145<=     0
HugePageFiller: <161<=     0 <177<=     0 <193<=     0 <209<=     0 <225<=     0 <241<=     0
HugePageFiller: <249<=     0 <250<=     0 <251<=     0 <252<=     0 <253<=     0 <254<=     0
HugePageFiller: <255<=     0 <256<=     0
)"));

  EXPECT_THAT(buffer, testing::HasSubstr(R"(
HugePageFiller: # of densely-accessed regular hps with live lifetime a <= # hps < b
HugePageFiller: <   0 ms <=      0 <   1 ms <=      0 <  10 ms <=      0 < 100 ms <=      0 < 1000 ms <=      0 < 10000 ms <=      0
HugePageFiller: < 100000 ms <=      0 < 1000000 ms <=      0

HugePageFiller: # of hps with >= 224 free pages, with different lifetimes.
HugePageFiller: # of densely-accessed regular hps with lifetime a <= # hps < b
HugePageFiller: <   0 ms <=      0 <   1 ms <=      0 <  10 ms <=      0 < 100 ms <=      0 < 1000 ms <=      0 < 10000 ms <=      0
HugePageFiller: < 100000 ms <=      0 < 1000000 ms <=      0

HugePageFiller: # of hps with lifetime >= 100000 ms.
HugePageFiller: # of densely-accessed regular hps with a <= # of allocations < b
HugePageFiller: <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0 <  6<=     0
HugePageFiller: <  7<=     0 <  8<=     0 <  9<=     0 < 17<=     0 < 33<=     0 < 49<=     0
HugePageFiller: < 65<=     0 < 81<=     0 < 97<=     0 <113<=     0 <129<=     0 <145<=     0
HugePageFiller: <161<=     0 <177<=     0 <193<=     0 <209<=     0 <225<=     0 <241<=     0
HugePageFiller: <249<=     0 <250<=     0 <251<=     0 <252<=     0 <253<=     0 <254<=     0
HugePageFiller: <255<=     0 <256<=     0
)"));

  EXPECT_THAT(buffer, testing::HasSubstr(R"(
HugePageFiller: # of donated hps with live lifetime a <= # hps < b
HugePageFiller: <   0 ms <=      0 <   1 ms <=      0 <  10 ms <=      0 < 100 ms <=      0 < 1000 ms <=      0 < 10000 ms <=      0
HugePageFiller: < 100000 ms <=      0 < 1000000 ms <=      0

HugePageFiller: # of hps with >= 224 free pages, with different lifetimes.
HugePageFiller: # of donated hps with lifetime a <= # hps < b
HugePageFiller: <   0 ms <=      0 <   1 ms <=      0 <  10 ms <=      0 < 100 ms <=      0 < 1000 ms <=      0 < 10000 ms <=      0
HugePageFiller: < 100000 ms <=      0 < 1000000 ms <=      0

HugePageFiller: # of hps with lifetime >= 100000 ms.
HugePageFiller: # of donated hps with a <= # of allocations < b
HugePageFiller: <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0 <  6<=     0
HugePageFiller: <  7<=     0 <  8<=     0 <  9<=     0 < 17<=     0 < 33<=     0 < 49<=     0
HugePageFiller: < 65<=     0 < 81<=     0 < 97<=     0 <113<=     0 <129<=     0 <145<=     0
HugePageFiller: <161<=     0 <177<=     0 <193<=     0 <209<=     0 <225<=     0 <241<=     0
HugePageFiller: <249<=     0 <250<=     0 <251<=     0 <252<=     0 <253<=     0 <254<=     0
HugePageFiller: <255<=     0 <256<=     0
)"));

  EXPECT_THAT(buffer, testing::HasSubstr(R"(
HugePageFiller: # of sparsely-accessed partial released hps with live lifetime a <= # hps < b
HugePageFiller: <   0 ms <=      0 <   1 ms <=      0 <  10 ms <=      0 < 100 ms <=      0 < 1000 ms <=      0 < 10000 ms <=      0
HugePageFiller: < 100000 ms <=      0 < 1000000 ms <=      0

HugePageFiller: # of hps with >= 224 free pages, with different lifetimes.
HugePageFiller: # of sparsely-accessed partial released hps with lifetime a <= # hps < b
HugePageFiller: <   0 ms <=      0 <   1 ms <=      0 <  10 ms <=      0 < 100 ms <=      0 < 1000 ms <=      0 < 10000 ms <=      0
HugePageFiller: < 100000 ms <=      0 < 1000000 ms <=      0

HugePageFiller: # of hps with lifetime >= 100000 ms.
HugePageFiller: # of sparsely-accessed partial released hps with a <= # of allocations < b
HugePageFiller: <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0 <  6<=     0
HugePageFiller: <  7<=     0 <  8<=     0 <  9<=     0 < 17<=     0 < 33<=     0 < 49<=     0
HugePageFiller: < 65<=     0 < 81<=     0 < 97<=     0 <113<=     0 <129<=     0 <145<=     0
HugePageFiller: <161<=     0 <177<=     0 <193<=     0 <209<=     0 <225<=     0 <241<=     0
HugePageFiller: <249<=     0 <250<=     0 <251<=     0 <252<=     0 <253<=     0 <254<=     0
HugePageFiller: <255<=     0 <256<=     0
)"));

  EXPECT_THAT(buffer, testing::HasSubstr(R"(
HugePageFiller: # of densely-accessed partial released hps with live lifetime a <= # hps < b
HugePageFiller: <   0 ms <=      0 <   1 ms <=      0 <  10 ms <=      0 < 100 ms <=      0 < 1000 ms <=      0 < 10000 ms <=      0
HugePageFiller: < 100000 ms <=      0 < 1000000 ms <=      0

HugePageFiller: # of hps with >= 224 free pages, with different lifetimes.
HugePageFiller: # of densely-accessed partial released hps with lifetime a <= # hps < b
HugePageFiller: <   0 ms <=      0 <   1 ms <=      0 <  10 ms <=      0 < 100 ms <=      0 < 1000 ms <=      0 < 10000 ms <=      0
HugePageFiller: < 100000 ms <=      0 < 1000000 ms <=      0

HugePageFiller: # of hps with lifetime >= 100000 ms.
HugePageFiller: # of densely-accessed partial released hps with a <= # of allocations < b
HugePageFiller: <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0 <  6<=     0
HugePageFiller: <  7<=     0 <  8<=     0 <  9<=     0 < 17<=     0 < 33<=     0 < 49<=     0
HugePageFiller: < 65<=     0 < 81<=     0 < 97<=     0 <113<=     0 <129<=     0 <145<=     0
HugePageFiller: <161<=     0 <177<=     0 <193<=     0 <209<=     0 <225<=     0 <241<=     0
HugePageFiller: <249<=     0 <250<=     0 <251<=     0 <252<=     0 <253<=     0 <254<=     0
HugePageFiller: <255<=     0 <256<=     0
)"));

  EXPECT_THAT(buffer, testing::HasSubstr(R"(
HugePageFiller: # of sparsely-accessed released hps with live lifetime a <= # hps < b
HugePageFiller: <   0 ms <=      0 <   1 ms <=      0 <  10 ms <=      0 < 100 ms <=      0 < 1000 ms <=      0 < 10000 ms <=      0
HugePageFiller: < 100000 ms <=      0 < 1000000 ms <=      0

HugePageFiller: # of hps with >= 224 free pages, with different lifetimes.
HugePageFiller: # of sparsely-accessed released hps with lifetime a <= # hps < b
HugePageFiller: <   0 ms <=      0 <   1 ms <=      0 <  10 ms <=      0 < 100 ms <=      0 < 1000 ms <=      0 < 10000 ms <=      0
HugePageFiller: < 100000 ms <=      0 < 1000000 ms <=      0

HugePageFiller: # of hps with lifetime >= 100000 ms.
HugePageFiller: # of sparsely-accessed released hps with a <= # of allocations < b
HugePageFiller: <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0 <  6<=     0
HugePageFiller: <  7<=     0 <  8<=     0 <  9<=     0 < 17<=     0 < 33<=     0 < 49<=     0
HugePageFiller: < 65<=     0 < 81<=     0 < 97<=     0 <113<=     0 <129<=     0 <145<=     0
HugePageFiller: <161<=     0 <177<=     0 <193<=     0 <209<=     0 <225<=     0 <241<=     0
HugePageFiller: <249<=     0 <250<=     0 <251<=     0 <252<=     0 <253<=     0 <254<=     0
HugePageFiller: <255<=     0 <256<=     0
)"));

  EXPECT_THAT(buffer, testing::HasSubstr(R"(
HugePageFiller: # of densely-accessed released hps with live lifetime a <= # hps < b
HugePageFiller: <   0 ms <=      0 <   1 ms <=      0 <  10 ms <=      0 < 100 ms <=      0 < 1000 ms <=      0 < 10000 ms <=      0
HugePageFiller: < 100000 ms <=      0 < 1000000 ms <=      0

HugePageFiller: # of hps with >= 224 free pages, with different lifetimes.
HugePageFiller: # of densely-accessed released hps with lifetime a <= # hps < b
HugePageFiller: <   0 ms <=      0 <   1 ms <=      0 <  10 ms <=      0 < 100 ms <=      0 < 1000 ms <=      0 < 10000 ms <=      0
HugePageFiller: < 100000 ms <=      0 < 1000000 ms <=      0

HugePageFiller: # of hps with lifetime >= 100000 ms.
HugePageFiller: # of densely-accessed released hps with a <= # of allocations < b
HugePageFiller: <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0 <  6<=     0
HugePageFiller: <  7<=     0 <  8<=     0 <  9<=     0 < 17<=     0 < 33<=     0 < 49<=     0
HugePageFiller: < 65<=     0 < 81<=     0 < 97<=     0 <113<=     0 <129<=     0 <145<=     0
HugePageFiller: <161<=     0 <177<=     0 <193<=     0 <209<=     0 <225<=     0 <241<=     0
HugePageFiller: <249<=     0 <250<=     0 <251<=     0 <252<=     0 <253<=     0 <254<=     0
HugePageFiller: <255<=     0 <256<=     0
)"));

  FakeClock::Advance(absl::Seconds(101));
  buffer = PrintToString(1024 * 1024, [&](Printer& printer) {
    PageHeapSpinLockHolder l;
    filler_.Print(printer, true, pageflags);
  });

  EXPECT_THAT(buffer, testing::HasSubstr(R"(
HugePageFiller: # of sparsely-accessed regular hps with live lifetime a <= # hps < b
HugePageFiller: <   0 ms <=      0 <   1 ms <=      0 <  10 ms <=      0 < 100 ms <=      0 < 1000 ms <=      0 < 10000 ms <=      0
HugePageFiller: < 100000 ms <=      1 < 1000000 ms <=      0
)"));

  EXPECT_THAT(buffer, testing::HasSubstr(R"(
HugePageFiller: # of hps with >= 224 free pages, with different lifetimes.
HugePageFiller: # of sparsely-accessed regular hps with lifetime a <= # hps < b
HugePageFiller: <   0 ms <=      0 <   1 ms <=      0 <  10 ms <=      0 < 100 ms <=      0 < 1000 ms <=      0 < 10000 ms <=      0
HugePageFiller: < 100000 ms <=      0 < 1000000 ms <=      0
)"));

  EXPECT_THAT(buffer, testing::HasSubstr(R"(
HugePageFiller: # of hps with lifetime >= 100000 ms.
HugePageFiller: # of sparsely-accessed regular hps with a <= # of allocations < b
HugePageFiller: <  1<=     0 <  2<=     1 <  3<=     0 <  4<=     0 <  5<=     0 <  6<=     0
HugePageFiller: <  7<=     0 <  8<=     0 <  9<=     0 < 17<=     0 < 33<=     0 < 49<=     0
HugePageFiller: < 65<=     0 < 81<=     0 < 97<=     0 <113<=     0 <129<=     0 <145<=     0
HugePageFiller: <161<=     0 <177<=     0 <193<=     0 <209<=     0 <225<=     0 <241<=     0
HugePageFiller: <249<=     0 <250<=     0 <251<=     0 <252<=     0 <253<=     0 <254<=     0
HugePageFiller: <255<=     0 <256<=     0
)"));

  Delete(small_alloc);
  Delete(large_alloc);
}

TEST_F(FillerTest, CompletedLifetimeTelemetryTest) {
  // This test is sensitive to the number of pages per hugepage, as we are
  // printing raw stats.
  if (kPagesPerHugePage != Length(256)) {
    GTEST_SKIP();
  }

  FakePageFlags pageflags;
  const Length N = kPagesPerHugePage;
  SpanAllocInfo info_sparsely_accessed = {1, AccessDensityPrediction::kSparse};
  PAlloc alloc0 = AllocateWithSpanAllocInfo(N / 4, info_sparsely_accessed);
  SpanAllocInfo info_densely_accessed = {1, AccessDensityPrediction::kDense};
  PAlloc alloc1 = AllocateWithSpanAllocInfo(Length(1), info_densely_accessed);

  FakeClock::Advance(absl::Seconds(101));
  Delete(alloc0);
  FakeClock::Advance(absl::Seconds(1001));
  Delete(alloc1);
  std::string buffer = PrintToString(1024 * 1024, [&](Printer& printer) {
    PageHeapSpinLockHolder l;
    filler_.Print(printer, true, pageflags);
  });
  EXPECT_THAT(buffer, testing::HasSubstr(R"(
HugePageFiller: # of densely-accessed hps with completed lifetime a <= # hps < b
HugePageFiller: <   0 ms <=      0 <   1 ms <=      0 <  10 ms <=      0 < 100 ms <=      0 < 1000 ms <=      0 < 10000 ms <=      0
HugePageFiller: < 100000 ms <=      0 < 1000000 ms <=      1

HugePageFiller: # of sparsely-accessed hps with completed lifetime a <= # hps < b
HugePageFiller: <   0 ms <=      0 <   1 ms <=      0 <  10 ms <=      0 < 100 ms <=      0 < 1000 ms <=      0 < 10000 ms <=      0
HugePageFiller: < 100000 ms <=      1 < 1000000 ms <=      0
)"));
}

TEST_F(FillerTest, SkipSubreleaseDemandPeak) {
  // Tests that HugePageFiller can cap filler's short-term long-term
  // skip-subrelease mechanism using the demand measured by subrelease
  // intervals.

  const Length N = kPagesPerHugePage;

  // We trigger the demand such that short-term + long-term demand exceeds the
  // peak demand. We should be able to sub-release memory from the HugeFiller
  // up to the peak demand measured in the previous intervals.

  // min_demand = 0.75N, max_demand = 2.5N
  std::vector<PAlloc> peak1a = AllocateVector(3 * N / 4);
  ASSERT_TRUE(!peak1a.empty());
  std::vector<PAlloc> peak1b = AllocateVectorWithSpanAllocInfo(
      3 * N / 4, peak1a.front().span_alloc_info);
  std::vector<PAlloc> half1a =
      AllocateVectorWithSpanAllocInfo(N / 2, peak1a.front().span_alloc_info);
  std::vector<PAlloc> half1b =
      AllocateVectorWithSpanAllocInfo(N / 2, peak1a.front().span_alloc_info);
  EXPECT_EQ(filler_.used_pages(), 2 * N + N / 2);
  FakeClock::Advance(absl::Minutes(1));

  // min_demand = 2N, max_demand = 2.5N
  DeleteVector(half1b);
  std::vector<PAlloc> half1c =
      AllocateVectorWithSpanAllocInfo(N / 2, peak1a.front().span_alloc_info);
  EXPECT_EQ(filler_.used_pages(), 2 * N + N / 2);
  EXPECT_EQ(filler_.free_pages(), N / 2);
  FakeClock::Advance(absl::Minutes(1));

  // At this point, short-term fluctuation, which is the maximum of the
  // difference between max_demand and min_demand in the previous two
  // intervals, is equal to 1.75N. Long-term demand, which is the maximum of
  // min_demand in the previous two intervals, is 2N. As peak demand of 2.5N
  // is lower than 3.75N, we should be able to subrelease 0.5N pages.
  EXPECT_EQ(Length(N / 2),
            ReleasePages(10 * N, SkipSubreleaseIntervals{
                                     .short_interval = absl::Minutes(2),
                                     .long_interval = absl::Minutes(2)}));
  DeleteVector(peak1a);
  DeleteVector(peak1b);
  DeleteVector(half1a);
  DeleteVector(half1c);
}

TEST_F(FillerTest, ReportSkipSubreleases) {
  // Tests that HugePageFiller reports skipped subreleases using demand
  // requirement that is the smaller of two (recent peak and its
  // current capacity). This fix makes evaluating skip subrelease more
  // accurate, which is useful for cross-comparing performance of different
  // skip-subrelease intervals.

  // This test is sensitive to the number of pages per hugepage, as we are
  // printing raw stats.
  if (kPagesPerHugePage != Length(256)) {
    GTEST_SKIP();
  }
  const Length N = kPagesPerHugePage;
  const AccessDensityPrediction density = absl::Bernoulli(gen_, 0.5)
                                              ? AccessDensityPrediction::kSparse
                                              : AccessDensityPrediction::kDense;
  SCOPED_TRACE(absl::StrCat("AccessDensityPrediction: ", density));
  size_t n_objects = density == AccessDensityPrediction::kSparse
                         ? 1
                         : kPagesPerHugePage.raw_num();
  SpanAllocInfo info = {n_objects, density};
  // Reports skip subrelease using the recent demand peak (2.5N): it is
  // smaller than the total number of pages (3N) when 0.25N free pages are
  // skipped.  The skipping is correct as the future demand is 2.5N.
  std::vector<PAlloc> peak1a = AllocateVectorWithSpanAllocInfo(3 * N / 4, info);
  std::vector<PAlloc> peak1b = AllocateVectorWithSpanAllocInfo(N / 4, info);
  std::vector<PAlloc> peak2a = AllocateVectorWithSpanAllocInfo(3 * N / 4, info);
  std::vector<PAlloc> peak2b = AllocateVectorWithSpanAllocInfo(N / 4, info);
  std::vector<PAlloc> half1 = AllocateVectorWithSpanAllocInfo(N / 2, info);
  FakeClock::Advance(absl::Minutes(2));
  DeleteVector(half1);
  DeleteVector(peak1b);
  DeleteVector(peak2b);
  std::vector<PAlloc> peak3a = AllocateVectorWithSpanAllocInfo(3 * N / 4, info);
  EXPECT_EQ(filler_.free_pages(), 3 * N / 4);
  // For sparse allocations, subreleases 0.5N free pages and skips 0.25N free
  // pages. For dense allocations, although the skip subrelease requests to skip
  // 0.25N pages, the mechanism subrelease all free pages on that huge page
  // anyhow due to eager subrelease.
  auto expected_subrelease =
      density == AccessDensityPrediction::kSparse ? (N / 2) : (3 * N / 4);
  EXPECT_EQ(ReleasePages(10 * N, SkipSubreleaseIntervals{.peak_interval =
                                                             absl::Minutes(3)}),
            expected_subrelease);
  FakeClock::Advance(absl::Minutes(3));
  std::vector<PAlloc> tiny1 = AllocateVectorWithSpanAllocInfo(N / 4, info);
  // Uses a token allocation to trigger tracker update (hence correctness
  // evaluation).
  FakeClock::Advance(absl::Seconds(1));
  std::vector<PAlloc> small = AllocateVectorWithSpanAllocInfo(Length(1), info);
  DeleteVector(small);
  EXPECT_EQ(filler_.used_pages(), 2 * N + N / 2);
  EXPECT_EQ(filler_.unmapped_pages(), N / 2 - Length(1));
  EXPECT_EQ(filler_.free_pages(), Length(1));
  DeleteVector(peak1a);
  DeleteVector(peak2a);
  DeleteVector(peak3a);
  DeleteVector(tiny1);
  EXPECT_EQ(filler_.used_pages(), Length(0));
  EXPECT_EQ(filler_.unmapped_pages(), Length(0));
  EXPECT_EQ(filler_.free_pages(), Length(0));
  // Accounts for pages that are eagerly unmapped (unmapping_unaccounted_). The
  // value is different for sparse and dense allocations due to fragemenations
  // in their huge pages.
  expected_subrelease = density == AccessDensityPrediction::kSparse
                            ? (N + N / 2 + Length(1))
                            : (N / 2 + Length(1));
  EXPECT_EQ(ReleasePages(10 * N), expected_subrelease);

  FakeClock::Advance(absl::Minutes(30));

  // Reports skip subrelease using HugePageFiller's capacity (N pages): it is
  // smaller than the recent peak (2N) when 0.5N pages are skipped. They are
  // correctly skipped as the future demand is N.
  std::vector<PAlloc> peak4a = AllocateVectorWithSpanAllocInfo(3 * N / 4, info);
  std::vector<PAlloc> peak4b = AllocateVectorWithSpanAllocInfo(N / 4, info);
  std::vector<PAlloc> peak5a = AllocateVectorWithSpanAllocInfo(3 * N / 4, info);
  std::vector<PAlloc> peak5b = AllocateVectorWithSpanAllocInfo(N / 4, info);
  FakeClock::Advance(absl::Minutes(2));
  DeleteVector(peak4a);
  DeleteVector(peak4b);
  DeleteVector(peak5a);
  DeleteVector(peak5b);
  std::vector<PAlloc> half2 = AllocateVectorWithSpanAllocInfo(N / 2, info);
  EXPECT_EQ(Length(0),
            ReleasePages(10 * N, SkipSubreleaseIntervals{
                                     .peak_interval = absl::Minutes(3)}));
  FakeClock::Advance(absl::Minutes(3));
  std::vector<PAlloc> half3 = AllocateVectorWithSpanAllocInfo(N / 2, info);
  DeleteVector(half2);
  DeleteVector(half3);
  //  Ensures that the tracker is updated.
  FakeClock::Advance(absl::Seconds(1));
  std::vector<PAlloc> small1 = AllocateVectorWithSpanAllocInfo(Length(1), info);
  DeleteVector(small1);
  EXPECT_EQ(filler_.used_pages(), Length(0));
  EXPECT_EQ(filler_.unmapped_pages(), Length(0));
  EXPECT_EQ(filler_.free_pages(), Length(0));
  EXPECT_EQ(Length(0), ReleasePages(10 * N));

  FakePageFlags pageflags;
  std::string buffer = PrintToString(1024 * 1024, [&](Printer& printer) {
    PageHeapSpinLockHolder l;
    filler_.Print(printer, true, pageflags);
  });

  EXPECT_THAT(buffer, testing::HasSubstr(R"(
HugePageFiller: Since the start of the execution, 2 subreleases (192 pages) were skipped due to either recent (180s) peaks, or the sum of short-term (0s) fluctuations and long-term (0s) trends.
HugePageFiller: 100.0000% of decisions confirmed correct, 0 pending (100.0000% of pages, 0 pending), as per anticipated 300s realized fragmentation.
)"));
}

std::vector<FillerTest::PAlloc> FillerTest::GenerateInterestingAllocs() {
  SpanAllocInfo info_sparsely_accessed = {1, AccessDensityPrediction::kSparse};
  SpanAllocInfo info_densely_accessed = {kMaxValidPages.raw_num(),
                                         AccessDensityPrediction::kDense};
  PAlloc a = AllocateWithSpanAllocInfo(Length(1), info_sparsely_accessed);
  EXPECT_EQ(ReleasePages(kMaxValidPages), kPagesPerHugePage - Length(1));
  Delete(a);
  // Get the report on the released page
  EXPECT_EQ(ReleasePages(kMaxValidPages), Length(1));

  // Use a maximally-suboptimal pattern to get lots of hugepages into the
  // filler.
  std::vector<PAlloc> result;
  static_assert(kPagesPerHugePage > Length(7),
                "Not enough pages per hugepage!");
  for (auto i = Length(0); i < Length(7); ++i) {
    std::vector<PAlloc> temp = AllocateVectorWithSpanAllocInfo(
        kPagesPerHugePage - i - Length(1), info_sparsely_accessed);
    result.insert(result.end(), temp.begin(), temp.end());
    temp = AllocateVectorWithSpanAllocInfo(kPagesPerHugePage - i - Length(1),
                                           info_densely_accessed);
    result.insert(result.end(), temp.begin(), temp.end());
  }

  // Get released hugepages.
  Length l = ReleasePages(Length(7));
  EXPECT_TRUE(l == Length(7) || l == Length(28));
  l = ReleasePages(Length(7));
  EXPECT_EQ(l, Length(7));
  l = ReleasePages(Length(6));
  EXPECT_EQ(l, Length(6));
  l = ReleasePages(Length(6));
  EXPECT_TRUE(l == Length(6) || l == Length(9));

  // Fill some of the remaining pages with small allocations.
  for (int i = 0; i < 9; ++i) {
    result.push_back(
        AllocateWithSpanAllocInfo(Length(1), info_sparsely_accessed));
    result.push_back(
        AllocateWithSpanAllocInfo(Length(1), info_densely_accessed));
  }

  // Finally, donate one hugepage.
  result.push_back(AllocateWithSpanAllocInfo(Length(1), info_sparsely_accessed,
                                             /*donated=*/true));
  return result;
}

// Testing subrelase stats: ensure that the cumulative number of released
// pages and broken hugepages is no less than those of the last 10 mins
TEST_F(FillerTest, CheckSubreleaseStats) {
  // Fix the object count since very specific statistics are being tested.
  static_assert(kPagesPerHugePage > Length(10),
                "Not enough pages per hugepage!");
  const AccessDensityPrediction kDensity =
      absl::Bernoulli(gen_, 0.5) ? AccessDensityPrediction::kSparse
                                 : AccessDensityPrediction::kDense;
  SCOPED_TRACE(absl::StrCat("AccessDensityPrediction: ", kDensity));
  const size_t kObjects = (1 << absl::Uniform<size_t>(gen_, 0, 8));
  const SpanAllocInfo kAllocInfo = {kObjects, kDensity};
  FakePageFlags pageflags;
  // Get lots of hugepages into the filler.
  FakeClock::Advance(absl::Minutes(1));
  std::vector<std::vector<PAlloc>> result;
  for (int i = 0; i < 10; ++i) {
    result.push_back(AllocateVectorWithSpanAllocInfo(
        kPagesPerHugePage - Length(i + 1), kAllocInfo));
  }

  if (kDensity == AccessDensityPrediction::kSparse) {
    // Breaking up 2 hugepages, releasing 19 pages due to reaching limit.
    EXPECT_EQ(HardReleasePages(Length(10)), Length(10));
    EXPECT_EQ(HardReleasePages(Length(9)), Length(9));
  } else {
    // Breaking 1 hugepage, releasing all its free pages due to reaching limit.
    EXPECT_EQ(HardReleasePages(Length(10)), Length(55));
    EXPECT_EQ(HardReleasePages(Length(9)), Length(0));
  }

  FakeClock::Advance(absl::Minutes(1));
  SubreleaseStats subrelease = filler_.subrelease_stats();
  EXPECT_EQ(subrelease.total_pages_subreleased, Length(0));
  EXPECT_EQ(subrelease.total_partial_alloc_pages_subreleased, Length(0));
  EXPECT_EQ(subrelease.total_hugepages_broken, NHugePages(0));
  if (kDensity == AccessDensityPrediction::kSparse) {
    EXPECT_EQ(subrelease.num_pages_subreleased, Length(19));
    EXPECT_EQ(subrelease.num_hugepages_broken, NHugePages(2));
    EXPECT_EQ(subrelease.total_pages_subreleased_due_to_limit, Length(19));
    EXPECT_EQ(subrelease.total_hugepages_broken_due_to_limit, NHugePages(2));
  } else {
    EXPECT_EQ(subrelease.num_pages_subreleased, Length(55));
    EXPECT_EQ(subrelease.num_hugepages_broken, NHugePages(1));
    EXPECT_EQ(subrelease.total_pages_subreleased_due_to_limit, Length(55));
    EXPECT_EQ(subrelease.total_hugepages_broken_due_to_limit, NHugePages(1));
  }

  // Do some work so that the timeseries updates its stats
  for (int i = 0; i < 5; ++i) {
    result.push_back(AllocateVectorWithSpanAllocInfo(Length(1), kAllocInfo));
  }
  subrelease = filler_.subrelease_stats();
  if (kDensity == AccessDensityPrediction::kSparse) {
    EXPECT_EQ(subrelease.total_pages_subreleased, Length(19));
    EXPECT_EQ(subrelease.total_hugepages_broken, NHugePages(2));
    EXPECT_EQ(subrelease.total_pages_subreleased_due_to_limit, Length(19));
    EXPECT_EQ(subrelease.total_hugepages_broken_due_to_limit, NHugePages(2));
  } else {
    EXPECT_EQ(subrelease.total_pages_subreleased, Length(55));
    EXPECT_EQ(subrelease.total_hugepages_broken, NHugePages(1));
    EXPECT_EQ(subrelease.total_pages_subreleased_due_to_limit, Length(55));
    EXPECT_EQ(subrelease.total_hugepages_broken_due_to_limit, NHugePages(1));
  }
  EXPECT_EQ(subrelease.total_partial_alloc_pages_subreleased, Length(0));
  EXPECT_EQ(subrelease.num_pages_subreleased, Length(0));
  EXPECT_EQ(subrelease.num_hugepages_broken, NHugePages(0));

  if (kDensity == AccessDensityPrediction::kSparse) {
    // Breaking up 3 hugepages, releasing 21 pages (background thread)
    EXPECT_EQ(ReleasePages(Length(8)), Length(8));
    EXPECT_EQ(ReleasePages(Length(7)), Length(7));
    EXPECT_EQ(ReleasePages(Length(6)), Length(6));
  } else {
    // No release as we were over-released before.
    EXPECT_EQ(ReleasePages(Length(8)), Length(0));
    EXPECT_EQ(ReleasePages(Length(7)), Length(0));
    EXPECT_EQ(ReleasePages(Length(6)), Length(0));
  }

  subrelease = filler_.subrelease_stats();
  if (kDensity == AccessDensityPrediction::kSparse) {
    EXPECT_EQ(subrelease.total_pages_subreleased, Length(19));
    EXPECT_EQ(subrelease.total_partial_alloc_pages_subreleased, Length(0));
    EXPECT_EQ(subrelease.total_hugepages_broken, NHugePages(2));
    EXPECT_EQ(subrelease.num_pages_subreleased, Length(21));
    EXPECT_EQ(subrelease.num_hugepages_broken, NHugePages(3));
    EXPECT_EQ(subrelease.total_pages_subreleased_due_to_limit, Length(19));
    EXPECT_EQ(subrelease.total_hugepages_broken_due_to_limit, NHugePages(2));
  }
  // The tracker can hold record collected longer than 10 mins.
  FakeClock::Advance(absl::Minutes(10));
  // Do some work
  for (int i = 0; i < 5; ++i) {
    result.push_back(AllocateVectorWithSpanAllocInfo(Length(1), kAllocInfo));
  }
  subrelease = filler_.subrelease_stats();
  if (kDensity == AccessDensityPrediction::kSparse) {
    EXPECT_EQ(subrelease.total_pages_subreleased, Length(40));
    EXPECT_EQ(subrelease.total_partial_alloc_pages_subreleased, Length(0));
    EXPECT_EQ(subrelease.total_hugepages_broken, NHugePages(5));
    EXPECT_EQ(subrelease.num_pages_subreleased, Length(0));
    EXPECT_EQ(subrelease.num_hugepages_broken, NHugePages(0));
    EXPECT_EQ(subrelease.total_pages_subreleased_due_to_limit, Length(19));
    EXPECT_EQ(subrelease.total_hugepages_broken_due_to_limit, NHugePages(2));
  } else {
    EXPECT_EQ(subrelease.total_pages_subreleased, Length(55));
    EXPECT_EQ(subrelease.total_partial_alloc_pages_subreleased, Length(0));
    EXPECT_EQ(subrelease.total_hugepages_broken, NHugePages(1));
    EXPECT_EQ(subrelease.num_pages_subreleased, Length(0));
    EXPECT_EQ(subrelease.num_hugepages_broken, NHugePages(0));
    EXPECT_EQ(subrelease.total_pages_subreleased_due_to_limit, Length(55));
    EXPECT_EQ(subrelease.total_hugepages_broken_due_to_limit, NHugePages(1));
  }

  std::string buffer = PrintToString(1024 * 1024, [&](Printer& printer) {
    PageHeapSpinLockHolder l;
    filler_.Print(printer, /*everything=*/true, pageflags);
  });

  if (kDensity == AccessDensityPrediction::kSparse) {
    ASSERT_THAT(buffer,
                testing::HasSubstr(
                    "HugePageFiller: Since startup, 40 pages subreleased, 5 "
                    "hugepages "
                    "broken, (19 pages, 2 hugepages due to reaching tcmalloc "
                    "limit)"));
    ASSERT_THAT(
        buffer,
        testing::EndsWith("HugePageFiller: Subrelease stats last 10 min: total "
                          "21 pages subreleased.\n"));
  } else {
    ASSERT_THAT(buffer,
                testing::HasSubstr(
                    "HugePageFiller: Since startup, 55 pages subreleased, 1 "
                    "hugepages "
                    "broken, (55 pages, 1 hugepages due to reaching tcmalloc "
                    "limit)"));
    ASSERT_THAT(
        buffer,
        testing::EndsWith("HugePageFiller: Subrelease stats last 10 min: total "
                          "0 pages subreleased.\n"));
  }

  for (const auto& alloc : result) {
    DeleteVector(alloc);
  }
}

TEST_F(FillerTest, ConstantBrokenHugePages) {
  // Get and Fill up many huge pages
  const HugeLength kHugePages = NHugePages(10 * kPagesPerHugePage.raw_num());

  absl::BitGen rng;
  std::vector<PAlloc> alloc;
  alloc.reserve(kHugePages.raw_num());
  std::vector<PAlloc> dead;
  dead.reserve(kHugePages.raw_num());
  std::vector<PAlloc> alloc_small;
  alloc_small.reserve(kHugePages.raw_num() + 2);

  for (HugeLength i; i < kHugePages; ++i) {
    auto size =
        Length(absl::Uniform<size_t>(rng, 2, kPagesPerHugePage.raw_num() - 1));
    alloc_small.push_back(Allocate(Length(1)));
    SpanAllocInfo info = alloc_small.back().span_alloc_info;
    std::vector<PAlloc> temp =
        AllocateVectorWithSpanAllocInfo(size - Length(1), info);
    alloc.insert(alloc.end(), temp.begin(), temp.end());
    temp = AllocateVectorWithSpanAllocInfo(kPagesPerHugePage - size, info);
    dead.insert(dead.end(), temp.begin(), temp.end());
  }
  ASSERT_EQ(filler_.size(), kHugePages);

  FakePageFlags pageflags;
  for (int i = 0; i < 2; ++i) {
    for (auto& a : dead) {
      Delete(a);
    }
    ReleasePages(filler_.free_pages());
    ASSERT_EQ(filler_.free_pages(), Length(0));
    alloc_small.push_back(
        Allocate(Length(1)));  // To force subrelease stats to update

    std::string buffer = PrintToString(1024 * 1024, [&](Printer& printer) {
      PageHeapSpinLockHolder l;
      filler_.Print(printer, /*everything=*/false, pageflags);
    });

    ASSERT_THAT(buffer, testing::HasSubstr(
                            absl::StrCat(kHugePages, " hugepages broken")));
    if (i == 1) {
      // Number of pages in alloc_small
      ASSERT_THAT(buffer, testing::HasSubstr(absl::StrCat(
                              kHugePages + NHugePages(2),
                              " used pages in subreleased hugepages")));
      // Sum of pages in alloc and dead
      ASSERT_THAT(buffer,
                  testing::HasSubstr(absl::StrCat(
                      kHugePages.in_pages() - Length(kHugePages.raw_num()),
                      " pages subreleased")));
    }

    dead.swap(alloc);
    alloc.clear();
  }

  // Clean up
  for (auto& a : alloc_small) {
    Delete(a);
  }
}

// Confirms that a timeseries that contains every epoch does not exceed the
// expected buffer capacity of 1 MiB.
TEST_F(FillerTest, CheckBufferSize) {
  const int kEpochs = 600;
  const absl::Duration kEpochLength = absl::Seconds(1);
  std::vector<PAlloc> big = AllocateVector(kPagesPerHugePage - Length(4));

  for (int i = 0; i < kEpochs; i += 2) {
    auto tiny = AllocateVector(Length(2));
    FakeClock::Advance(kEpochLength);
    DeleteVector(tiny);
    FakeClock::Advance(kEpochLength);
  }

  DeleteVector(big);

  FakePageFlags pageflags;
  std::string buffer = PrintToString(1024 * 1024, [&](PbtxtRegion& region) {
    PageHeapSpinLockHolder l;
    filler_.PrintInPbtxt(region, pageflags);
  });

  // We assume a maximum buffer size of 1 MiB. When increasing this size,
  // ensure that all places processing mallocz protos get updated as well.
  size_t buffer_size = buffer.size();
  EXPECT_LE(buffer_size, 1024 * 1024);
}

TEST_F(FillerTest, ReleasePriority) {
  // Fill up many huge pages (>> kPagesPerHugePage).  This relies on an
  // implementation detail of ReleasePages buffering up at most
  // kPagesPerHugePage as potential release candidates.
  const HugeLength kHugePages = NHugePages(10 * kPagesPerHugePage.raw_num());

  // We will ensure that we fill full huge pages, then deallocate some parts
  // of those to provide space for subrelease.
  absl::BitGen rng;
  std::vector<std::vector<PAlloc>> alloc;
  alloc.reserve(kHugePages.raw_num());
  std::vector<std::vector<PAlloc>> dead;
  dead.reserve(kHugePages.raw_num());

  absl::flat_hash_set<PageTracker*> unique_pages;
  unique_pages.reserve(kHugePages.raw_num());

  for (HugeLength i; i < kHugePages; ++i) {
    Length size(absl::Uniform<size_t>(rng, 1, kPagesPerHugePage.raw_num() - 1));

    std::vector<PAlloc> a = AllocateVector(size);
    ASSERT_TRUE(!a.empty());
    for (const auto& pa : a) unique_pages.insert(pa.pt);
    alloc.push_back(a);
    dead.push_back(AllocateVectorWithSpanAllocInfo(kPagesPerHugePage - size,
                                                   a.front().span_alloc_info));
  }

  ASSERT_EQ(filler_.size(), kHugePages);

  for (auto& a : dead) {
    DeleteVector(a);
  }

  // As of 5/2020, our release priority is to subrelease huge pages with the
  // fewest used pages.  Bucket unique_pages by that used_pages().
  std::vector<std::vector<PageTracker*>> ordered(kPagesPerHugePage.raw_num());
  for (auto* pt : unique_pages) {
    // None of these should be released yet.
    EXPECT_FALSE(pt->released());
    ordered[pt->used_pages().raw_num()].push_back(pt);
  }

  // Iteratively release random amounts of free memory--until all free pages
  // become unmapped pages--and validate that we followed the expected release
  // priority.
  Length free_pages;
  while ((free_pages = filler_.free_pages()) > Length(0)) {
    Length to_release(absl::LogUniform<size_t>(rng, 1, free_pages.raw_num()));
    Length released = ReleasePages(to_release);
    ASSERT_LE(released, free_pages);

    // Iterate through each element of ordered.  If any trackers are released,
    // all previous trackers must be released.
    bool previous_all_released = true;
    for (auto l = Length(0); l < kPagesPerHugePage; ++l) {
      bool any_released = false;
      bool all_released = true;

      for (auto* pt : ordered[l.raw_num()]) {
        bool released = pt->released();

        any_released |= released;
        all_released &= released;
      }

      if (any_released) {
        EXPECT_TRUE(previous_all_released) << [&]() {
          // On mismatch, print the bitmap of released states on l-1/l.
          std::vector<bool> before;
          if (l > Length(0)) {
            before.reserve(ordered[l.raw_num() - 1].size());
            for (auto* pt : ordered[l.raw_num() - 1]) {
              before.push_back(pt->released());
            }
          }

          std::vector<bool> after;
          after.reserve(ordered[l.raw_num()].size());
          for (auto* pt : ordered[l.raw_num()]) {
            after.push_back(pt->released());
          }

          return absl::StrCat("before = {", absl::StrJoin(before, ";"),
                              "}\nafter  = {", absl::StrJoin(after, ";"), "}");
        }();
      }

      previous_all_released = all_released;
    }
  }

  // All huge pages should be released.
  for (auto* pt : unique_pages) {
    EXPECT_TRUE(pt->released());
  }

  for (auto& a : alloc) {
    DeleteVector(a);
  }
}

// A candidate whose unback fails keeps its hugepage intact, so it must not be
// counted among the hugepages broken by the release.
TEST_F(FillerTest, FailedUnbackDoesNotBreakHugepage) {
  randomize_density_ = false;
  PAlloc a = Allocate(Length(1));
  ASSERT_TRUE(a.pt->unbroken());

  blocking_unback_.success_ = false;
  EXPECT_EQ(HardReleasePages(kPagesPerHugePage), Length(0));
  EXPECT_TRUE(a.pt->unbroken());
  EXPECT_FALSE(a.pt->released());
  SubreleaseStats subrelease = filler_.subrelease_stats();
  EXPECT_EQ(subrelease.num_pages_subreleased, Length(0));
  EXPECT_EQ(subrelease.num_hugepages_broken, NHugePages(0));
  EXPECT_EQ(subrelease.total_pages_subreleased_due_to_limit, Length(0));
  EXPECT_EQ(subrelease.total_hugepages_broken_due_to_limit, NHugePages(0));

  blocking_unback_.success_ = true;
  EXPECT_EQ(HardReleasePages(kPagesPerHugePage), kPagesPerHugePage - Length(1));
  EXPECT_FALSE(a.pt->unbroken());
  subrelease = filler_.subrelease_stats();
  EXPECT_EQ(subrelease.num_hugepages_broken, NHugePages(1));
  EXPECT_EQ(subrelease.total_hugepages_broken_due_to_limit, NHugePages(1));
  Delete(a);
}

TEST_F(FillerTest, b258965495) {
  // 1 huge page:  2 pages allocated, kPagesPerHugePage-2 free, 0 released
  auto a1 = AllocateVector(Length(2));
  ASSERT_TRUE(!a1.empty());
  EXPECT_EQ(filler_.size(), NHugePages(1));

  ASSERT_TRUE(blocking_unback_.success_);
  // 1 huge page:  2 pages allocated, 0 free, kPagesPerHugePage-2 released
  EXPECT_EQ(HardReleasePages(kPagesPerHugePage), kPagesPerHugePage - Length(2));

  blocking_unback_.success_ = false;
  // 1 huge page:  3 pages allocated, 0 free, kPagesPerHugePage-3 released
  auto a2 = AllocateWithSpanAllocInfo(Length(1), a1.front().span_alloc_info);
  EXPECT_EQ(filler_.size(), NHugePages(1));
  // Even if PartialRerelease::Return, returning a2 fails, so a2's pages stay
  // freed rather than released.
  //
  // 1 huge page:  2 pages allocated, 1 free, kPagesPerHugePage-3 released
  Delete(a2);

  blocking_unback_.success_ = true;
  // During the deallocation of a1 under PartialRerelease::Return, but before
  // we mark the pages as free (PageTracker::MaybeRelease), we have:
  //
  // 1 huge page:  2 pages allocated, 1 free, kPagesPerHugePage-1 released
  //
  // The page appears fully (free_pages() <= released_pages()), rather than
  // partially released, so we look for it on the wrong list.
  DeleteVector(a1);
}

TEST_F(FillerTest, CheckFillerStats) {
  if (kPagesPerHugePage != Length(256)) {
    // The output is hardcoded on this assumption, and dynamically calculating
    // it would be way too much of a pain.
    return;
  }
  // We prevent randomly choosing the number of objects per span since this
  // test has hardcoded output which will change if the objects per span are
  // chosen at random.
  randomize_density_ = false;
  auto allocs = GenerateInterestingAllocs();

  const HugePageFillerStats stats = filler_.GetStats();
  for (int i = 0; i < AccessDensityPrediction::kPredictionCounts; ++i) {
    EXPECT_GE(stats.n_fully_released[i], NHugePages(0));
  }
  // Check sparsely-accessed filler stats.
  EXPECT_EQ(stats.n_fully_released[AccessDensityPrediction::kSparse],
            NHugePages(4));
  EXPECT_EQ(stats.n_released[AccessDensityPrediction::kSparse], NHugePages(4));
  EXPECT_EQ(stats.n_partial_released[AccessDensityPrediction::kSparse],
            NHugePages(0));
  EXPECT_EQ(stats.n_total[AccessDensityPrediction::kSparse], NHugePages(8));
  EXPECT_EQ(stats.n_full[AccessDensityPrediction::kSparse], NHugePages(3));
  EXPECT_EQ(stats.n_partial[AccessDensityPrediction::kSparse], NHugePages(1));

  // Check densely-accessed filler stats.
  EXPECT_EQ(stats.n_fully_released[AccessDensityPrediction::kDense],
            NHugePages(1));
  EXPECT_EQ(stats.n_released[AccessDensityPrediction::kDense], NHugePages(1));
  EXPECT_EQ(stats.n_partial_released[AccessDensityPrediction::kDense],
            NHugePages(0));
  EXPECT_EQ(stats.n_total[AccessDensityPrediction::kDense], NHugePages(7));
  EXPECT_EQ(stats.n_full[AccessDensityPrediction::kDense], NHugePages(6));
  EXPECT_EQ(stats.n_partial[AccessDensityPrediction::kDense], NHugePages(0));

  // Check total filler stats.
  EXPECT_EQ(stats.n_fully_released[AccessDensityPrediction::kPredictionCounts],
            NHugePages(5));
  EXPECT_EQ(stats.n_released[AccessDensityPrediction::kPredictionCounts],
            NHugePages(5));
  EXPECT_EQ(
      stats.n_partial_released[AccessDensityPrediction::kPredictionCounts],
      NHugePages(0));
  EXPECT_EQ(stats.n_total[AccessDensityPrediction::kPredictionCounts],
            NHugePages(15));
  EXPECT_EQ(stats.n_full[AccessDensityPrediction::kPredictionCounts],
            NHugePages(9));
  EXPECT_EQ(stats.n_partial[AccessDensityPrediction::kPredictionCounts],
            NHugePages(1));

  for (const auto& alloc : allocs) {
    Delete(alloc);
  }
}

TEST_F(FillerTest, CheckFillerStats_SpansAllocated) {
  if (kPagesPerHugePage != Length(256)) {
    // The output is hardcoded on this assumption, and dynamically calculating
    // it would be way too much of a pain.
    return;
  }
  // We prevent randomly choosing the number of objects per span since this
  // test has hardcoded output which will change if the objects per span are
  // chosen at random.
  randomize_density_ = false;
  auto allocs = GenerateInterestingAllocs();

  const HugePageFillerStats stats = filler_.GetStats();
  for (int i = 0; i < AccessDensityPrediction::kPredictionCounts; ++i) {
    EXPECT_GE(stats.n_fully_released[i], NHugePages(0));
  }
  // Check sparsely-accessed filler stats.
  EXPECT_EQ(stats.n_fully_released[AccessDensityPrediction::kSparse],
            NHugePages(4));
  EXPECT_EQ(stats.n_released[AccessDensityPrediction::kSparse], NHugePages(4));
  EXPECT_EQ(stats.n_partial_released[AccessDensityPrediction::kSparse],
            NHugePages(0));
  EXPECT_EQ(stats.n_total[AccessDensityPrediction::kSparse], NHugePages(8));
  EXPECT_EQ(stats.n_full[AccessDensityPrediction::kSparse], NHugePages(3));
  EXPECT_EQ(stats.n_partial[AccessDensityPrediction::kSparse], NHugePages(1));

  // Check densely-accessed filler stats.
  EXPECT_EQ(stats.n_fully_released[AccessDensityPrediction::kDense],
            NHugePages(1));
  EXPECT_EQ(stats.n_released[AccessDensityPrediction::kDense], NHugePages(1));
  EXPECT_EQ(stats.n_partial_released[AccessDensityPrediction::kDense],
            NHugePages(0));
  EXPECT_EQ(stats.n_total[AccessDensityPrediction::kDense], NHugePages(7));
  EXPECT_EQ(stats.n_full[AccessDensityPrediction::kDense], NHugePages(6));
  EXPECT_EQ(stats.n_partial[AccessDensityPrediction::kDense], NHugePages(0));

  // Check total filler stats.
  EXPECT_EQ(stats.n_fully_released[AccessDensityPrediction::kPredictionCounts],
            NHugePages(5));
  EXPECT_EQ(stats.n_released[AccessDensityPrediction::kPredictionCounts],
            NHugePages(5));
  EXPECT_EQ(
      stats.n_partial_released[AccessDensityPrediction::kPredictionCounts],
      NHugePages(0));
  EXPECT_EQ(stats.n_total[AccessDensityPrediction::kPredictionCounts],
            NHugePages(15));
  EXPECT_EQ(stats.n_full[AccessDensityPrediction::kPredictionCounts],
            NHugePages(9));
  EXPECT_EQ(stats.n_partial[AccessDensityPrediction::kPredictionCounts],
            NHugePages(1));

  for (const auto& alloc : allocs) {
    Delete(alloc);
  }
}

TEST_F(FillerTest, ResidencyTelemetry) {
  if (kPagesPerHugePage != Length(256)) {
    // The output is hardcoded on this assumption, and dynamically calculating
    // it would be way too much of a pain.
    return;
  }

  const Length kAlloc = kPagesPerHugePage / 2;

  SpanAllocInfo sparsely_accessed_info = {1, AccessDensityPrediction::kSparse};
  std::vector<PAlloc> p1 = AllocateVectorWithSpanAllocInfo(
      kAlloc + Length(1), sparsely_accessed_info);
  std::vector<PAlloc> p2 = AllocateVectorWithSpanAllocInfo(
      kAlloc + Length(2), sparsely_accessed_info);
  ASSERT_TRUE(!p1.empty());
  ASSERT_TRUE(!p2.empty());

  FakePageFlags pageflags;
  FakeResidency residency;
  for (const auto& pa : p1) {
    pageflags.MarkHugePageBacked(pa.p.start_addr(),
                                 /*is_hugepage_backed=*/false);
    EXPECT_FALSE(pageflags.IsHugepageBacked(pa.p.start_addr()).value());

    Bitmap<kMaxResidencyBits> unbacked, swapped, stale;
    unbacked.SetRange(/*index=*/kMaxResidencyBits / 4, kMaxResidencyBits / 2);
    swapped.SetRange(/*index=*/kMaxResidencyBits / 4, kMaxResidencyBits / 2);
    residency.SetUnbackedAndSwappedBitmaps(pa.p.start_addr(), unbacked,
                                           swapped);
    stale.SetBit(0);
    pageflags.SetStaleBitmap(pa.p.start_addr(), stale);
  }

  for (const auto& pa : p2) {
    pageflags.MarkHugePageBacked(pa.p.start_addr(),
                                 /*is_hugepage_backed=*/true);
    EXPECT_TRUE(pageflags.IsHugepageBacked(pa.p.start_addr()).value());
  }

  ASSERT_EQ(filler_.size(), NHugePages(2));
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  for (const auto& pa : p1) {
    EXPECT_FALSE(collapse_.TriedCollapse(pa.p.start_addr()));
  }

  std::string buffer_text = PrintToString(1024 * 1024, [&](Printer& printer) {
    PageHeapSpinLockHolder l;
    filler_.Print(printer, /*everything=*/true, pageflags);
  });

  // We see released hugepages and release histograms populated here
  // because TreatHugepageTrackers unconditionally attempts subrelease.
  EXPECT_THAT(buffer_text, testing::HasSubstr(R"(
HugePageFiller: # of sparsely-accessed released hps with a <= # of swapped < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     1 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0
)"));

  EXPECT_THAT(buffer_text, testing::HasSubstr(R"(
HugePageFiller: # of sparsely-accessed released hps with a <= # of unbacked < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     1 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0
)"));

  EXPECT_THAT(buffer_text, testing::HasSubstr(R"(
HugePageFiller: # of sparsely-accessed released hps with a <= # of free AND unbacked < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     1
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0
)"));

  EXPECT_THAT(buffer_text, testing::HasSubstr(R"(
HugePageFiller: # of sparsely-accessed released hps with a <= # of free AND swapped < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     1
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0
)"));

  EXPECT_THAT(buffer_text, testing::HasSubstr(R"(
HugePageFiller: 1 of sparsely-accessed released pages treated out of 1.
HugePageFiller: 1 of sparsely-accessed released pages skipped collapse out of 1.
HugePageFiller: 0 of sparsely-accessed released pages skipped collapse due to backoff out of 1.
)"));

  EXPECT_THAT(buffer_text, testing::HasSubstr(R"(
HugePageFiller: 1 of sparsely-accessed regular pages treated out of 1.
HugePageFiller: 0 of sparsely-accessed regular pages skipped collapse out of 1.
HugePageFiller: 0 of sparsely-accessed regular pages skipped collapse due to backoff out of 1.
)"));

  EXPECT_THAT(buffer_text, testing::HasSubstr(R"(
HugePageFiller: 1 of sparsely-accessed regular pages hugepage backed out of 1.
)"));
  EXPECT_THAT(buffer_text, testing::HasSubstr(R"(
HugePageFiller: Of the non-hugepage backed pages of type sparsely-accessed released, 0 tcmalloc pages are free, 129 tcmalloc pages are used.
)"));
  EXPECT_THAT(buffer_text, testing::HasSubstr(R"(
HugePageFiller: Of the hugepage backed pages of type sparsely-accessed regular, 126 tcmalloc pages are free, 130 tcmalloc pages are used.
)"));

  EXPECT_THAT(buffer_text, testing::HasSubstr(R"(
HugePageFiller: 126 of sparsely-accessed released free native pages are swapped.
)"));
  EXPECT_THAT(buffer_text, testing::HasSubstr(R"(
HugePageFiller: 130 of sparsely-accessed released used native pages are swapped.
)"));

  EXPECT_THAT(buffer_text, testing::HasSubstr(R"(
HugePageFiller: 126 of sparsely-accessed released free native pages are unbacked.
)"));
  EXPECT_THAT(buffer_text, testing::HasSubstr(R"(
HugePageFiller: 130 of sparsely-accessed released used native pages are unbacked.
)"));

  std::string buffer_pbtxt =
      PrintToString(1024 * 1024, [&](PbtxtRegion& region) {
        PageHeapSpinLockHolder l;
        filler_.PrintInPbtxt(region, pageflags);
      });

  EXPECT_THAT(
      buffer_pbtxt,
      testing::HasSubstr(
          "unbacked_histogram { lower_bound: 232 upper_bound: 263 value: 1}"));
  EXPECT_THAT(
      buffer_pbtxt,
      testing::HasSubstr(
          "swapped_histogram { lower_bound: 232 upper_bound: 263 value: 1}"));
  EXPECT_THAT(buffer_pbtxt,
              testing::HasSubstr("free_unbacked_histogram { lower_bound: 104 "
                                 "upper_bound: 135 value: 1}"));
  EXPECT_THAT(buffer_pbtxt,
              testing::HasSubstr("free_swapped_histogram { lower_bound: 104 "
                                 "upper_bound: 135 value: 1}"));
  EXPECT_THAT(buffer_pbtxt,
              testing::HasSubstr(
                  "stale_histogram { lower_bound: 2 upper_bound: 2 value: 1}"));
  EXPECT_THAT(
      buffer_pbtxt,
      testing::HasSubstr(
          "free_stale_histogram { lower_bound: 0 upper_bound: 0 value: 1}"));
  EXPECT_THAT(buffer_pbtxt,
              testing::HasSubstr("num_free_pages_non_hugepage_backed: 0"));
  EXPECT_THAT(buffer_pbtxt,
              testing::HasSubstr("num_used_pages_non_hugepage_backed: 129"));
  EXPECT_THAT(buffer_pbtxt,
              testing::HasSubstr("num_free_pages_hugepage_backed: 126"));
  EXPECT_THAT(buffer_pbtxt,
              testing::HasSubstr("num_used_pages_hugepage_backed: 130"));
  EXPECT_THAT(buffer_pbtxt, testing::HasSubstr("num_pages_free_swapped: 126"));
  EXPECT_THAT(buffer_pbtxt, testing::HasSubstr("num_pages_used_swapped: 130"));
  EXPECT_THAT(buffer_pbtxt, testing::HasSubstr("num_pages_free_unbacked: 126"));
  EXPECT_THAT(buffer_pbtxt, testing::HasSubstr("num_pages_used_unbacked: 130"));
  EXPECT_THAT(buffer_pbtxt, testing::HasSubstr("num_pages_free_stale: 0"));
  EXPECT_THAT(buffer_pbtxt, testing::HasSubstr("num_pages_used_stale: 2"));
  EXPECT_THAT(buffer_pbtxt, testing::HasSubstr("num_pages_treated: 1"));
  DeleteVector(p1);
  DeleteVector(p2);
}

TEST_F(FillerTest, CollapseSkippedTelemetry) {
  if (kPagesPerHugePage != Length(256)) {
    return;
  }

  const Length kAlloc = kPagesPerHugePage / 2;

  SpanAllocInfo sparsely_accessed_info = {1, AccessDensityPrediction::kSparse};
  std::vector<PAlloc> p1 = AllocateVectorWithSpanAllocInfo(
      kAlloc + Length(3), sparsely_accessed_info);
  std::vector<PAlloc> p2 = AllocateVectorWithSpanAllocInfo(
      kAlloc + Length(2), sparsely_accessed_info);
  std::vector<PAlloc> p3 = AllocateVectorWithSpanAllocInfo(
      kAlloc + Length(1), sparsely_accessed_info);
  ASSERT_TRUE(!p1.empty());
  ASSERT_TRUE(!p2.empty());
  ASSERT_TRUE(!p3.empty());

  FakePageFlags pageflags;
  FakeResidency residency;

  // For p1, set swapped and unbacked pages above thresholds (kMaxResidencyBits
  // / 2). This tracker will be skipped due to threshold constraints.
  for (const auto& pa : p1) {
    pageflags.MarkHugePageBacked(pa.p.start_addr(),
                                 /*is_hugepage_backed=*/false);
    Bitmap<kMaxResidencyBits> unbacked, swapped;
    unbacked.SetRange(0, kMaxResidencyBits / 2);
    swapped.SetRange(0, kMaxResidencyBits / 2);
    residency.SetUnbackedAndSwappedBitmaps(pa.p.start_addr(), unbacked,
                                           swapped);
    pageflags.SetStaleBitmap(pa.p.start_addr(), {});
  }

  // For p2, set swapped and unbacked pages below thresholds.
  // This tracker will be attempted for collapse.
  for (const auto& pa : p2) {
    pageflags.MarkHugePageBacked(pa.p.start_addr(),
                                 /*is_hugepage_backed=*/false);
    Bitmap<kMaxResidencyBits> unbacked, swapped;
    unbacked.SetRange(0, kMaxResidencyBits / 16);
    swapped.SetRange(0, kMaxResidencyBits / 16);
    residency.SetUnbackedAndSwappedBitmaps(pa.p.start_addr(), unbacked,
                                           swapped);
    pageflags.SetStaleBitmap(pa.p.start_addr(), {});
  }

  // For p3, set swapped and unbacked pages below thresholds.
  // This tracker will be skipped due to backoff (triggered by p2).
  for (const auto& pa : p3) {
    pageflags.MarkHugePageBacked(pa.p.start_addr(),
                                 /*is_hugepage_backed=*/false);
    Bitmap<kMaxResidencyBits> unbacked, swapped;
    unbacked.SetRange(0, kMaxResidencyBits / 16);
    swapped.SetRange(0, kMaxResidencyBits / 16);
    residency.SetUnbackedAndSwappedBitmaps(pa.p.start_addr(), unbacked,
                                           swapped);
    pageflags.SetStaleBitmap(pa.p.start_addr(), {});
  }

  // Set mock collapse latency to 50ms (exceeds 30ms threshold).
  collapse_.SetLatency(absl::Milliseconds(50));

  ASSERT_EQ(filler_.size(), NHugePages(3));
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);

  std::string buffer_text = PrintToString(1024 * 1024, [&](Printer& printer) {
    PageHeapSpinLockHolder l;
    filler_.Print(printer, /*everything=*/true, pageflags);
  });

  EXPECT_THAT(buffer_text, testing::HasSubstr(R"(
HugePageFiller: 2 of sparsely-accessed released pages treated out of 2.
HugePageFiller: 2 of sparsely-accessed released pages skipped collapse out of 2.
HugePageFiller: 1 of sparsely-accessed released pages skipped collapse due to backoff out of 2.
)"));

  EXPECT_THAT(buffer_text, testing::HasSubstr(R"(
HugePageFiller: 1 of sparsely-accessed regular pages treated out of 1.
HugePageFiller: 0 of sparsely-accessed regular pages skipped collapse out of 1.
HugePageFiller: 0 of sparsely-accessed regular pages skipped collapse due to backoff out of 1.
)"));

  std::string buffer_pbtxt =
      PrintToString(1024 * 1024, [&](PbtxtRegion& region) {
        PageHeapSpinLockHolder l;
        filler_.PrintInPbtxt(region, pageflags);
      });

  EXPECT_THAT(buffer_pbtxt, testing::HasSubstr("num_pages_treated: 2"));
  EXPECT_THAT(buffer_pbtxt,
              testing::HasSubstr("num_pages_collapse_skipped: 2"));
  EXPECT_THAT(
      buffer_pbtxt,
      testing::HasSubstr("num_pages_collapse_skipped_due_to_backoff: 1"));

  collapse_.SetLatency(absl::ZeroDuration());
  DeleteVector(p1);
  DeleteVector(p2);
  DeleteVector(p3);
}

TEST_F(FillerTest, ResidencyTelemetryPartiallyReleased) {
  if (kPagesPerHugePage != Length(256)) {
    return;
  }

  const Length kAlloc = kPagesPerHugePage / 2;

  SpanAllocInfo sparsely_accessed_info = {1, AccessDensityPrediction::kSparse};

  // Step 1: Allocate three spans sequentially from the same tracker (pt1).
  // Total allocations (129) will fit in one sparsely-accessed regular hugepage.
  std::vector<PAlloc> p1_a =
      AllocateVectorWithSpanAllocInfo(Length(10), sparsely_accessed_info);
  std::vector<PAlloc> p1_b =
      AllocateVectorWithSpanAllocInfo(Length(10), sparsely_accessed_info);
  std::vector<PAlloc> p1_c = AllocateVectorWithSpanAllocInfo(
      kAlloc + Length(1) - Length(20), sparsely_accessed_info);

  // Allocate p2 on a second hugepage (which will be hugepage backed).
  std::vector<PAlloc> p2 = AllocateVectorWithSpanAllocInfo(
      kAlloc + Length(2), sparsely_accessed_info);

  ASSERT_TRUE(!p1_a.empty());
  ASSERT_TRUE(!p1_b.empty());
  ASSERT_TRUE(!p1_c.empty());
  ASSERT_TRUE(!p2.empty());

  // Verify that p1 allocations are in the same page tracker (same hugepage).
  PageTracker* pt1 = p1_a.front().pt;
  ASSERT_EQ(p1_b.front().pt, pt1);
  ASSERT_EQ(p1_c.front().pt, pt1);

  FakePageFlags pageflags;
  FakeResidency residency;

  // Mark pt1's hugepage as non-hugepage backed.
  pageflags.MarkHugePageBacked(pt1->location().start_addr(),
                               /*is_hugepage_backed=*/false);
  EXPECT_FALSE(
      pageflags.IsHugepageBacked(pt1->location().start_addr()).value());

  // Mock OS residency unbacked/swapped range [128, 384) native pages (TCMalloc
  // pages [64, 192)).
  Bitmap<kMaxResidencyBits> unbacked, swapped;
  unbacked.SetRange(/*index=*/kMaxResidencyBits / 4, kMaxResidencyBits / 2);
  residency.SetUnbackedAndSwappedBitmaps(pt1->location().start_addr(), unbacked,
                                         swapped);
  pageflags.SetStaleBitmap(pt1->location().start_addr(), {});

  // Mark pt2's hugepage as hugepage backed.
  for (const auto& pa : p2) {
    pageflags.MarkHugePageBacked(pa.p.start_addr(),
                                 /*is_hugepage_backed=*/true);
    EXPECT_TRUE(pageflags.IsHugepageBacked(pa.p.start_addr()).value());
  }

  ASSERT_EQ(filler_.size(), NHugePages(2));

  // Step 2: Treat hugepage trackers while pt1 is REGULAR to collect its
  // residency state in TCMalloc telemetry records.
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);

  // Step 3: Free p1_a (10 pages) and subrelease it to the OS.
  // This marks these 10 pages as released (unmapped).
  // The tracker now has: 119 pages used, 10 pages free (all 10 released).
  DeleteVector(p1_a);
  ReleasePages(Length(10));

  // Step 4: Free p1_b (10 pages) WITHOUT subreleasing.
  // The tracker now has: 109 pages used, 20 pages free (10 released, 10 backed
  // free). Since it has both released pages and backed free pages, it is now
  // PARTIALLY RELEASED.
  DeleteVector(p1_b);

  std::string buffer_text = PrintToString(1024 * 1024, [&](Printer& printer) {
    PageHeapSpinLockHolder l;
    filler_.Print(printer, /*everything=*/true, pageflags);
  });

  // Step 5: Verify residency telemetry stats in text format.
  // pt1 stats are now printed under "sparsely-accessed partial released".
  // pt2 (which is regular and hugepage backed) stats should be under
  // "sparsely-accessed regular".
  EXPECT_THAT(buffer_text, testing::HasSubstr(R"(
HugePageFiller: Of the non-hugepage backed pages of type sparsely-accessed partial released, 10 tcmalloc pages are free, 109 tcmalloc pages are used.
)"));

  EXPECT_THAT(buffer_text, testing::HasSubstr(R"(
HugePageFiller: Of the non-hugepage backed pages of type sparsely-accessed regular, 0 tcmalloc pages are free, 0 tcmalloc pages are used.
)"));

  // Step 6: Verify residency telemetry stats in Pbtxt format.
  std::string buffer_pbtxt =
      PrintToString(1024 * 1024, [&](PbtxtRegion& region) {
        PageHeapSpinLockHolder l;
        filler_.PrintInPbtxt(region, pageflags);
      });

  EXPECT_THAT(buffer_pbtxt,
              testing::HasSubstr("num_free_pages_non_hugepage_backed: 10"));
  EXPECT_THAT(buffer_pbtxt,
              testing::HasSubstr("num_used_pages_non_hugepage_backed: 109"));

  // Step 7: Cleanup remaining allocations.
  DeleteVector(p1_c);
  DeleteVector(p2);
}

TEST_F(FillerTest, PrintHugepageBackedStats) {
  const Length kAlloc = kPagesPerHugePage / 2;
  randomize_density_ = false;
  SpanAllocInfo sparsely_accessed_info = {1, AccessDensityPrediction::kSparse};
  std::vector<PAlloc> p1 = AllocateVectorWithSpanAllocInfo(
      kAlloc - Length(1), sparsely_accessed_info);
  std::vector<PAlloc> p2 = AllocateVectorWithSpanAllocInfo(
      kAlloc + Length(1), sparsely_accessed_info);
  std::vector<PAlloc> p3 = AllocateVectorWithSpanAllocInfo(
      kAlloc - Length(1), sparsely_accessed_info);
  ASSERT_TRUE(!p1.empty());
  ASSERT_TRUE(!p2.empty());
  ASSERT_TRUE(!p3.empty());
  ASSERT_EQ(filler_.size(), NHugePages(2));

  FakePageFlags pageflags;
  for (const auto& pa : p1) {
    pageflags.MarkHugePageBacked(pa.p.start_addr(),
                                 /*is_hugepage_backed=*/true);
    EXPECT_TRUE(pageflags.IsHugepageBacked(pa.p.start_addr()).value());
  }

  std::string buffer = PrintToString(1024 * 1024, [&](Printer& printer) {
    PageHeapSpinLockHolder l;
    filler_.Print(printer, /*everything=*/true, pageflags);
  });
  EXPECT_THAT(buffer, testing::HasSubstr(R"(
HugePageFiller: 1 of sparsely-accessed regular pages hugepage backed out of 2.
)"));
  EXPECT_THAT(buffer, testing::HasSubstr(R"(
HugePageFiller: 0 of densely-accessed regular pages hugepage backed out of 0.
)"));
  EXPECT_THAT(buffer, testing::HasSubstr(R"(
HugePageFiller: 0 of donated pages hugepage backed out of 0.
)"));
  EXPECT_THAT(buffer, testing::HasSubstr(R"(
HugePageFiller: 0 of sparsely-accessed partial released pages hugepage backed out of 0.
)"));
  EXPECT_THAT(buffer, testing::HasSubstr(R"(
HugePageFiller: 0 of densely-accessed partial released pages hugepage backed out of 0.
)"));
  EXPECT_THAT(buffer, testing::HasSubstr(R"(
HugePageFiller: 0 of sparsely-accessed released pages hugepage backed out of 0.
)"));
  EXPECT_THAT(buffer, testing::HasSubstr(R"(
HugePageFiller: 0 of densely-accessed released pages hugepage backed out of 0.
)"));
  DeleteVector(p1);
  DeleteVector(p2);
  DeleteVector(p3);
}

// Test the output of Print(). This is something of a change-detector test,
// but that's not all bad in this case.
TEST_F(FillerTest, Print) {
  if (kPagesPerHugePage != Length(256)) {
    // The output is hardcoded on this assumption, and dynamically calculating
    // it would be way too much of a pain.
    return;
  }
  // We prevent randomly choosing the number of objects per span since this
  // test has hardcoded output which will change if the objects per span are
  // chosen at random.
  randomize_density_ = false;
  auto allocs = GenerateInterestingAllocs();

  FakePageFlags pageflags;
  std::string buffer = PrintToString(1024 * 1024, [&](Printer& printer) {
    PageHeapSpinLockHolder l;
    filler_.Print(printer, /*everything=*/true, pageflags);
  });

  EXPECT_THAT(
      buffer,
      StrEq(R"(HugePageFiller: densely pack small requests into hugepages
HugePageFiller: Overall, 15 total, 9 full, 1 partial, 5 released (0 partially), 0 quarantined
HugePageFiller: those with sparsely-accessed spans, 8 total, 3 full, 1 partial, 4 released (0 partially), 0 quarantined
HugePageFiller: those with densely-accessed spans, 7 total, 6 full, 0 partial, 1 released (0 partially), 0 quarantined
HugePageFiller: 255 pages free in 15 hugepages, 0.0664 free
HugePageFiller: among non-fulls, 0.9961 free
HugePageFiller: 1242 used pages in subreleased hugepages (0 of them in partially released)
HugePageFiller: 5 hugepages partially released, 0.0297 released
HugePageFiller: 0.6498 of used pages hugepageable
HugePageFiller: Since startup, 306 pages subreleased, 6 hugepages broken, (0 pages, 0 hugepages due to reaching tcmalloc limit)
HugePageFiller: Out of 0 eligible hugepages, 0 were attempted, and 0 were collapsed (0 donated).
HugePageFiller: Of the failed collapse operations, number of operations that failed per error type, ETYPE_NOMEM: 0, ETYPE_BUSY: 0, ETYPE_INVAL: 0, ETYPE_AGAIN: 0, ETYPE_INTR: 0, ETYPE_ACCES: 0, ETYPE_FAULT: 0, ETYPE_REJECTED: 0, ETYPE_OTHER: 0
HugePageFiller: Latency of collapse operations: 0.000000 ms (total), 0.000000 us (maximum)
HugePageFiller: Backoff delay for collapse currently is 1 interval(s), number of intervals skipped due to backoff is 0
HugePageFiller: In the previous treatment interval, subreleased 0 pages.
HugePageFiller: In the previous treatment interval, subreleased 0 stale pages.
HugePageFiller: In the previous treatment interval, marked 0 unbacked pages as subreleased. Since startup, 0.

HugePageFiller: fullness histograms

HugePageFiller: # of sparsely-accessed regular hps with a<= # of free pages <b
HugePageFiller: <  0<=     3 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 16<=     0 < 32<=     0 < 48<=     0
HugePageFiller: < 64<=     0 < 80<=     0 < 96<=     0 <112<=     0 <128<=     0 <144<=     0
HugePageFiller: <160<=     0 <176<=     0 <192<=     0 <208<=     0 <224<=     0 <240<=     0
HugePageFiller: <248<=     0 <249<=     0 <250<=     0 <251<=     0 <252<=     0 <253<=     0
HugePageFiller: <254<=     0 <255<=     0

HugePageFiller: # of sparsely-accessed regular hps with a<= longest free range <b
HugePageFiller: <  0<=     3 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 16<=     0 < 32<=     0 < 48<=     0
HugePageFiller: < 64<=     0 < 80<=     0 < 96<=     0 <112<=     0 <128<=     0 <144<=     0
HugePageFiller: <160<=     0 <176<=     0 <192<=     0 <208<=     0 <224<=     0 <240<=     0
HugePageFiller: <248<=     0 <249<=     0 <250<=     0 <251<=     0 <252<=     0 <253<=     0
HugePageFiller: <254<=     0 <255<=     0

HugePageFiller: # of sparsely-accessed regular hps with a<= # of allocations <b
HugePageFiller: <  1<=     0 <  2<=     1 <  3<=     1 <  4<=     1 <  5<=     0 <  6<=     0
HugePageFiller: <  7<=     0 <  8<=     0 <  9<=     0 < 17<=     0 < 33<=     0 < 49<=     0
HugePageFiller: < 65<=     0 < 81<=     0 < 97<=     0 <113<=     0 <129<=     0 <145<=     0
HugePageFiller: <161<=     0 <177<=     0 <193<=     0 <209<=     0 <225<=     0 <241<=     0
HugePageFiller: <249<=     0 <250<=     0 <251<=     0 <252<=     0 <253<=     0 <254<=     0
HugePageFiller: <255<=     0 <256<=     0

HugePageFiller: # of sparsely-accessed regular hps with live lifetime a <= # hps < b
HugePageFiller: <   0 ms <=      3 <   1 ms <=      0 <  10 ms <=      0 < 100 ms <=      0 < 1000 ms <=      0 < 10000 ms <=      0
HugePageFiller: < 100000 ms <=      0 < 1000000 ms <=      0

HugePageFiller: # of hps with >= 224 free pages, with different lifetimes.
HugePageFiller: # of sparsely-accessed regular hps with lifetime a <= # hps < b
HugePageFiller: <   0 ms <=      0 <   1 ms <=      0 <  10 ms <=      0 < 100 ms <=      0 < 1000 ms <=      0 < 10000 ms <=      0
HugePageFiller: < 100000 ms <=      0 < 1000000 ms <=      0

HugePageFiller: # of hps with lifetime >= 100000 ms.
HugePageFiller: # of sparsely-accessed regular hps with a <= # of allocations < b
HugePageFiller: <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0 <  6<=     0
HugePageFiller: <  7<=     0 <  8<=     0 <  9<=     0 < 17<=     0 < 33<=     0 < 49<=     0
HugePageFiller: < 65<=     0 < 81<=     0 < 97<=     0 <113<=     0 <129<=     0 <145<=     0
HugePageFiller: <161<=     0 <177<=     0 <193<=     0 <209<=     0 <225<=     0 <241<=     0
HugePageFiller: <249<=     0 <250<=     0 <251<=     0 <252<=     0 <253<=     0 <254<=     0
HugePageFiller: <255<=     0 <256<=     0

HugePageFiller: # of sparsely-accessed regular hps with a <= # of unbacked < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0

HugePageFiller: # of sparsely-accessed regular hps with a <= # of swapped < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0

HugePageFiller: # of sparsely-accessed regular hps with a <= # of stale < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0

HugePageFiller: # of sparsely-accessed regular hps with a <= # of free AND unbacked < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0

HugePageFiller: # of sparsely-accessed regular hps with a <= # of free AND swapped < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0

HugePageFiller: # of sparsely-accessed regular hps with a <= # of free AND stale < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0

HugePageFiller: 0 of sparsely-accessed regular free native pages are swapped.
HugePageFiller: 0 of sparsely-accessed regular used native pages are swapped.
HugePageFiller: 0 of sparsely-accessed regular free native pages are unbacked.
HugePageFiller: 0 of sparsely-accessed regular used native pages are unbacked.
HugePageFiller: 0 of sparsely-accessed regular free native pages are stale.
HugePageFiller: 0 of sparsely-accessed regular used native pages are stale.
HugePageFiller: 0 of sparsely-accessed regular pages hugepage backed out of 3.
HugePageFiller: Of the non-hugepage backed pages of type sparsely-accessed regular, 0 tcmalloc pages are free, 0 tcmalloc pages are used.
HugePageFiller: Of the hugepage backed pages of type sparsely-accessed regular, 0 tcmalloc pages are free, 0 tcmalloc pages are used.
HugePageFiller: 0 of sparsely-accessed regular pages treated out of 3.
HugePageFiller: 0 of sparsely-accessed regular pages skipped collapse out of 3.
HugePageFiller: 0 of sparsely-accessed regular pages skipped collapse due to backoff out of 3.

HugePageFiller: Sampled Trackers for sparsely-accessed regular pages:

HugePageFiller: # of densely-accessed regular hps with a<= # of free pages <b
HugePageFiller: <  0<=     6 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 16<=     0 < 32<=     0 < 48<=     0
HugePageFiller: < 64<=     0 < 80<=     0 < 96<=     0 <112<=     0 <128<=     0 <144<=     0
HugePageFiller: <160<=     0 <176<=     0 <192<=     0 <208<=     0 <224<=     0 <240<=     0
HugePageFiller: <248<=     0 <249<=     0 <250<=     0 <251<=     0 <252<=     0 <253<=     0
HugePageFiller: <254<=     0 <255<=     0

HugePageFiller: # of densely-accessed regular hps with a<= longest free range <b
HugePageFiller: <  0<=     6 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 16<=     0 < 32<=     0 < 48<=     0
HugePageFiller: < 64<=     0 < 80<=     0 < 96<=     0 <112<=     0 <128<=     0 <144<=     0
HugePageFiller: <160<=     0 <176<=     0 <192<=     0 <208<=     0 <224<=     0 <240<=     0
HugePageFiller: <248<=     0 <249<=     0 <250<=     0 <251<=     0 <252<=     0 <253<=     0
HugePageFiller: <254<=     0 <255<=     0

HugePageFiller: # of densely-accessed regular hps with a<= # of allocations <b
HugePageFiller: <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0 <  6<=     0
HugePageFiller: <  7<=     0 <  8<=     0 <  9<=     0 < 17<=     0 < 33<=     0 < 49<=     0
HugePageFiller: < 65<=     0 < 81<=     0 < 97<=     0 <113<=     0 <129<=     0 <145<=     0
HugePageFiller: <161<=     0 <177<=     0 <193<=     0 <209<=     0 <225<=     0 <241<=     0
HugePageFiller: <249<=     0 <250<=     0 <251<=     0 <252<=     0 <253<=     0 <254<=     0
HugePageFiller: <255<=     0 <256<=     6

HugePageFiller: # of densely-accessed regular hps with live lifetime a <= # hps < b
HugePageFiller: <   0 ms <=      6 <   1 ms <=      0 <  10 ms <=      0 < 100 ms <=      0 < 1000 ms <=      0 < 10000 ms <=      0
HugePageFiller: < 100000 ms <=      0 < 1000000 ms <=      0

HugePageFiller: # of hps with >= 224 free pages, with different lifetimes.
HugePageFiller: # of densely-accessed regular hps with lifetime a <= # hps < b
HugePageFiller: <   0 ms <=      0 <   1 ms <=      0 <  10 ms <=      0 < 100 ms <=      0 < 1000 ms <=      0 < 10000 ms <=      0
HugePageFiller: < 100000 ms <=      0 < 1000000 ms <=      0

HugePageFiller: # of hps with lifetime >= 100000 ms.
HugePageFiller: # of densely-accessed regular hps with a <= # of allocations < b
HugePageFiller: <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0 <  6<=     0
HugePageFiller: <  7<=     0 <  8<=     0 <  9<=     0 < 17<=     0 < 33<=     0 < 49<=     0
HugePageFiller: < 65<=     0 < 81<=     0 < 97<=     0 <113<=     0 <129<=     0 <145<=     0
HugePageFiller: <161<=     0 <177<=     0 <193<=     0 <209<=     0 <225<=     0 <241<=     0
HugePageFiller: <249<=     0 <250<=     0 <251<=     0 <252<=     0 <253<=     0 <254<=     0
HugePageFiller: <255<=     0 <256<=     0

HugePageFiller: # of densely-accessed regular hps with a <= # of unbacked < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0

HugePageFiller: # of densely-accessed regular hps with a <= # of swapped < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0

HugePageFiller: # of densely-accessed regular hps with a <= # of stale < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0

HugePageFiller: # of densely-accessed regular hps with a <= # of free AND unbacked < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0

HugePageFiller: # of densely-accessed regular hps with a <= # of free AND swapped < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0

HugePageFiller: # of densely-accessed regular hps with a <= # of free AND stale < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0

HugePageFiller: 0 of densely-accessed regular free native pages are swapped.
HugePageFiller: 0 of densely-accessed regular used native pages are swapped.
HugePageFiller: 0 of densely-accessed regular free native pages are unbacked.
HugePageFiller: 0 of densely-accessed regular used native pages are unbacked.
HugePageFiller: 0 of densely-accessed regular free native pages are stale.
HugePageFiller: 0 of densely-accessed regular used native pages are stale.
HugePageFiller: 0 of densely-accessed regular pages hugepage backed out of 6.
HugePageFiller: Of the non-hugepage backed pages of type densely-accessed regular, 0 tcmalloc pages are free, 0 tcmalloc pages are used.
HugePageFiller: Of the hugepage backed pages of type densely-accessed regular, 0 tcmalloc pages are free, 0 tcmalloc pages are used.
HugePageFiller: 0 of densely-accessed regular pages treated out of 6.
HugePageFiller: 0 of densely-accessed regular pages skipped collapse out of 6.
HugePageFiller: 0 of densely-accessed regular pages skipped collapse due to backoff out of 6.

HugePageFiller: Sampled Trackers for densely-accessed regular pages:

HugePageFiller: # of donated hps with a<= # of free pages <b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 16<=     0 < 32<=     0 < 48<=     0
HugePageFiller: < 64<=     0 < 80<=     0 < 96<=     0 <112<=     0 <128<=     0 <144<=     0
HugePageFiller: <160<=     0 <176<=     0 <192<=     0 <208<=     0 <224<=     0 <240<=     0
HugePageFiller: <248<=     0 <249<=     0 <250<=     0 <251<=     0 <252<=     0 <253<=     0
HugePageFiller: <254<=     0 <255<=     1

HugePageFiller: # of donated hps with live lifetime a <= # hps < b
HugePageFiller: <   0 ms <=      1 <   1 ms <=      0 <  10 ms <=      0 < 100 ms <=      0 < 1000 ms <=      0 < 10000 ms <=      0
HugePageFiller: < 100000 ms <=      0 < 1000000 ms <=      0

HugePageFiller: # of hps with >= 224 free pages, with different lifetimes.
HugePageFiller: # of donated hps with lifetime a <= # hps < b
HugePageFiller: <   0 ms <=      1 <   1 ms <=      0 <  10 ms <=      0 < 100 ms <=      0 < 1000 ms <=      0 < 10000 ms <=      0
HugePageFiller: < 100000 ms <=      0 < 1000000 ms <=      0

HugePageFiller: # of hps with lifetime >= 100000 ms.
HugePageFiller: # of donated hps with a <= # of allocations < b
HugePageFiller: <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0 <  6<=     0
HugePageFiller: <  7<=     0 <  8<=     0 <  9<=     0 < 17<=     0 < 33<=     0 < 49<=     0
HugePageFiller: < 65<=     0 < 81<=     0 < 97<=     0 <113<=     0 <129<=     0 <145<=     0
HugePageFiller: <161<=     0 <177<=     0 <193<=     0 <209<=     0 <225<=     0 <241<=     0
HugePageFiller: <249<=     0 <250<=     0 <251<=     0 <252<=     0 <253<=     0 <254<=     0
HugePageFiller: <255<=     0 <256<=     0

HugePageFiller: # of donated hps with a <= # of unbacked < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0

HugePageFiller: # of donated hps with a <= # of swapped < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0

HugePageFiller: # of donated hps with a <= # of stale < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0

HugePageFiller: # of donated hps with a <= # of free AND unbacked < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0

HugePageFiller: # of donated hps with a <= # of free AND swapped < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0

HugePageFiller: # of donated hps with a <= # of free AND stale < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0

HugePageFiller: 0 of donated free native pages are swapped.
HugePageFiller: 0 of donated used native pages are swapped.
HugePageFiller: 0 of donated free native pages are unbacked.
HugePageFiller: 0 of donated used native pages are unbacked.
HugePageFiller: 0 of donated free native pages are stale.
HugePageFiller: 0 of donated used native pages are stale.
HugePageFiller: 0 of donated pages hugepage backed out of 1.
HugePageFiller: Of the non-hugepage backed pages of type donated, 0 tcmalloc pages are free, 0 tcmalloc pages are used.
HugePageFiller: Of the hugepage backed pages of type donated, 0 tcmalloc pages are free, 0 tcmalloc pages are used.
HugePageFiller: 0 of donated pages treated out of 1.
HugePageFiller: 0 of donated pages skipped collapse out of 1.
HugePageFiller: 0 of donated pages skipped collapse due to backoff out of 1.

HugePageFiller: Sampled Trackers for donated pages:

HugePageFiller: # of sparsely-accessed partial released hps with a<= # of free pages <b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 16<=     0 < 32<=     0 < 48<=     0
HugePageFiller: < 64<=     0 < 80<=     0 < 96<=     0 <112<=     0 <128<=     0 <144<=     0
HugePageFiller: <160<=     0 <176<=     0 <192<=     0 <208<=     0 <224<=     0 <240<=     0
HugePageFiller: <248<=     0 <249<=     0 <250<=     0 <251<=     0 <252<=     0 <253<=     0
HugePageFiller: <254<=     0 <255<=     0

HugePageFiller: # of sparsely-accessed partial released hps with a<= longest free range <b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 16<=     0 < 32<=     0 < 48<=     0
HugePageFiller: < 64<=     0 < 80<=     0 < 96<=     0 <112<=     0 <128<=     0 <144<=     0
HugePageFiller: <160<=     0 <176<=     0 <192<=     0 <208<=     0 <224<=     0 <240<=     0
HugePageFiller: <248<=     0 <249<=     0 <250<=     0 <251<=     0 <252<=     0 <253<=     0
HugePageFiller: <254<=     0 <255<=     0

HugePageFiller: # of sparsely-accessed partial released hps with a<= # of allocations <b
HugePageFiller: <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0 <  6<=     0
HugePageFiller: <  7<=     0 <  8<=     0 <  9<=     0 < 17<=     0 < 33<=     0 < 49<=     0
HugePageFiller: < 65<=     0 < 81<=     0 < 97<=     0 <113<=     0 <129<=     0 <145<=     0
HugePageFiller: <161<=     0 <177<=     0 <193<=     0 <209<=     0 <225<=     0 <241<=     0
HugePageFiller: <249<=     0 <250<=     0 <251<=     0 <252<=     0 <253<=     0 <254<=     0
HugePageFiller: <255<=     0 <256<=     0

HugePageFiller: # of sparsely-accessed partial released hps with live lifetime a <= # hps < b
HugePageFiller: <   0 ms <=      0 <   1 ms <=      0 <  10 ms <=      0 < 100 ms <=      0 < 1000 ms <=      0 < 10000 ms <=      0
HugePageFiller: < 100000 ms <=      0 < 1000000 ms <=      0

HugePageFiller: # of hps with >= 224 free pages, with different lifetimes.
HugePageFiller: # of sparsely-accessed partial released hps with lifetime a <= # hps < b
HugePageFiller: <   0 ms <=      0 <   1 ms <=      0 <  10 ms <=      0 < 100 ms <=      0 < 1000 ms <=      0 < 10000 ms <=      0
HugePageFiller: < 100000 ms <=      0 < 1000000 ms <=      0

HugePageFiller: # of hps with lifetime >= 100000 ms.
HugePageFiller: # of sparsely-accessed partial released hps with a <= # of allocations < b
HugePageFiller: <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0 <  6<=     0
HugePageFiller: <  7<=     0 <  8<=     0 <  9<=     0 < 17<=     0 < 33<=     0 < 49<=     0
HugePageFiller: < 65<=     0 < 81<=     0 < 97<=     0 <113<=     0 <129<=     0 <145<=     0
HugePageFiller: <161<=     0 <177<=     0 <193<=     0 <209<=     0 <225<=     0 <241<=     0
HugePageFiller: <249<=     0 <250<=     0 <251<=     0 <252<=     0 <253<=     0 <254<=     0
HugePageFiller: <255<=     0 <256<=     0

HugePageFiller: # of sparsely-accessed partial released hps with a <= # of unbacked < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0

HugePageFiller: # of sparsely-accessed partial released hps with a <= # of swapped < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0

HugePageFiller: # of sparsely-accessed partial released hps with a <= # of stale < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0

HugePageFiller: # of sparsely-accessed partial released hps with a <= # of free AND unbacked < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0

HugePageFiller: # of sparsely-accessed partial released hps with a <= # of free AND swapped < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0

HugePageFiller: # of sparsely-accessed partial released hps with a <= # of free AND stale < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0

HugePageFiller: 0 of sparsely-accessed partial released free native pages are swapped.
HugePageFiller: 0 of sparsely-accessed partial released used native pages are swapped.
HugePageFiller: 0 of sparsely-accessed partial released free native pages are unbacked.
HugePageFiller: 0 of sparsely-accessed partial released used native pages are unbacked.
HugePageFiller: 0 of sparsely-accessed partial released free native pages are stale.
HugePageFiller: 0 of sparsely-accessed partial released used native pages are stale.
HugePageFiller: 0 of sparsely-accessed partial released pages hugepage backed out of 0.
HugePageFiller: Of the non-hugepage backed pages of type sparsely-accessed partial released, 0 tcmalloc pages are free, 0 tcmalloc pages are used.
HugePageFiller: Of the hugepage backed pages of type sparsely-accessed partial released, 0 tcmalloc pages are free, 0 tcmalloc pages are used.
HugePageFiller: 0 of sparsely-accessed partial released pages treated out of 0.
HugePageFiller: 0 of sparsely-accessed partial released pages skipped collapse out of 0.
HugePageFiller: 0 of sparsely-accessed partial released pages skipped collapse due to backoff out of 0.

HugePageFiller: Sampled Trackers for sparsely-accessed partial released pages:

HugePageFiller: # of densely-accessed partial released hps with a<= # of free pages <b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 16<=     0 < 32<=     0 < 48<=     0
HugePageFiller: < 64<=     0 < 80<=     0 < 96<=     0 <112<=     0 <128<=     0 <144<=     0
HugePageFiller: <160<=     0 <176<=     0 <192<=     0 <208<=     0 <224<=     0 <240<=     0
HugePageFiller: <248<=     0 <249<=     0 <250<=     0 <251<=     0 <252<=     0 <253<=     0
HugePageFiller: <254<=     0 <255<=     0

HugePageFiller: # of densely-accessed partial released hps with a<= longest free range <b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 16<=     0 < 32<=     0 < 48<=     0
HugePageFiller: < 64<=     0 < 80<=     0 < 96<=     0 <112<=     0 <128<=     0 <144<=     0
HugePageFiller: <160<=     0 <176<=     0 <192<=     0 <208<=     0 <224<=     0 <240<=     0
HugePageFiller: <248<=     0 <249<=     0 <250<=     0 <251<=     0 <252<=     0 <253<=     0
HugePageFiller: <254<=     0 <255<=     0

HugePageFiller: # of densely-accessed partial released hps with a<= # of allocations <b
HugePageFiller: <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0 <  6<=     0
HugePageFiller: <  7<=     0 <  8<=     0 <  9<=     0 < 17<=     0 < 33<=     0 < 49<=     0
HugePageFiller: < 65<=     0 < 81<=     0 < 97<=     0 <113<=     0 <129<=     0 <145<=     0
HugePageFiller: <161<=     0 <177<=     0 <193<=     0 <209<=     0 <225<=     0 <241<=     0
HugePageFiller: <249<=     0 <250<=     0 <251<=     0 <252<=     0 <253<=     0 <254<=     0
HugePageFiller: <255<=     0 <256<=     0

HugePageFiller: # of densely-accessed partial released hps with live lifetime a <= # hps < b
HugePageFiller: <   0 ms <=      0 <   1 ms <=      0 <  10 ms <=      0 < 100 ms <=      0 < 1000 ms <=      0 < 10000 ms <=      0
HugePageFiller: < 100000 ms <=      0 < 1000000 ms <=      0

HugePageFiller: # of hps with >= 224 free pages, with different lifetimes.
HugePageFiller: # of densely-accessed partial released hps with lifetime a <= # hps < b
HugePageFiller: <   0 ms <=      0 <   1 ms <=      0 <  10 ms <=      0 < 100 ms <=      0 < 1000 ms <=      0 < 10000 ms <=      0
HugePageFiller: < 100000 ms <=      0 < 1000000 ms <=      0

HugePageFiller: # of hps with lifetime >= 100000 ms.
HugePageFiller: # of densely-accessed partial released hps with a <= # of allocations < b
HugePageFiller: <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0 <  6<=     0
HugePageFiller: <  7<=     0 <  8<=     0 <  9<=     0 < 17<=     0 < 33<=     0 < 49<=     0
HugePageFiller: < 65<=     0 < 81<=     0 < 97<=     0 <113<=     0 <129<=     0 <145<=     0
HugePageFiller: <161<=     0 <177<=     0 <193<=     0 <209<=     0 <225<=     0 <241<=     0
HugePageFiller: <249<=     0 <250<=     0 <251<=     0 <252<=     0 <253<=     0 <254<=     0
HugePageFiller: <255<=     0 <256<=     0

HugePageFiller: # of densely-accessed partial released hps with a <= # of unbacked < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0

HugePageFiller: # of densely-accessed partial released hps with a <= # of swapped < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0

HugePageFiller: # of densely-accessed partial released hps with a <= # of stale < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0

HugePageFiller: # of densely-accessed partial released hps with a <= # of free AND unbacked < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0

HugePageFiller: # of densely-accessed partial released hps with a <= # of free AND swapped < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0

HugePageFiller: # of densely-accessed partial released hps with a <= # of free AND stale < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0

HugePageFiller: 0 of densely-accessed partial released free native pages are swapped.
HugePageFiller: 0 of densely-accessed partial released used native pages are swapped.
HugePageFiller: 0 of densely-accessed partial released free native pages are unbacked.
HugePageFiller: 0 of densely-accessed partial released used native pages are unbacked.
HugePageFiller: 0 of densely-accessed partial released free native pages are stale.
HugePageFiller: 0 of densely-accessed partial released used native pages are stale.
HugePageFiller: 0 of densely-accessed partial released pages hugepage backed out of 0.
HugePageFiller: Of the non-hugepage backed pages of type densely-accessed partial released, 0 tcmalloc pages are free, 0 tcmalloc pages are used.
HugePageFiller: Of the hugepage backed pages of type densely-accessed partial released, 0 tcmalloc pages are free, 0 tcmalloc pages are used.
HugePageFiller: 0 of densely-accessed partial released pages treated out of 0.
HugePageFiller: 0 of densely-accessed partial released pages skipped collapse out of 0.
HugePageFiller: 0 of densely-accessed partial released pages skipped collapse due to backoff out of 0.

HugePageFiller: Sampled Trackers for densely-accessed partial released pages:

HugePageFiller: # of sparsely-accessed released hps with a<= # of free pages <b
HugePageFiller: <  0<=     0 <  1<=     1 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     1
HugePageFiller: <  6<=     1 <  7<=     1 <  8<=     0 < 16<=     0 < 32<=     0 < 48<=     0
HugePageFiller: < 64<=     0 < 80<=     0 < 96<=     0 <112<=     0 <128<=     0 <144<=     0
HugePageFiller: <160<=     0 <176<=     0 <192<=     0 <208<=     0 <224<=     0 <240<=     0
HugePageFiller: <248<=     0 <249<=     0 <250<=     0 <251<=     0 <252<=     0 <253<=     0
HugePageFiller: <254<=     0 <255<=     0

HugePageFiller: # of sparsely-accessed released hps with a<= longest free range <b
HugePageFiller: <  0<=     0 <  1<=     1 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     1
HugePageFiller: <  6<=     1 <  7<=     1 <  8<=     0 < 16<=     0 < 32<=     0 < 48<=     0
HugePageFiller: < 64<=     0 < 80<=     0 < 96<=     0 <112<=     0 <128<=     0 <144<=     0
HugePageFiller: <160<=     0 <176<=     0 <192<=     0 <208<=     0 <224<=     0 <240<=     0
HugePageFiller: <248<=     0 <249<=     0 <250<=     0 <251<=     0 <252<=     0 <253<=     0
HugePageFiller: <254<=     0 <255<=     0

HugePageFiller: # of sparsely-accessed released hps with a<= # of allocations <b
HugePageFiller: <  1<=     3 <  2<=     0 <  3<=     0 <  4<=     1 <  5<=     0 <  6<=     0
HugePageFiller: <  7<=     0 <  8<=     0 <  9<=     0 < 17<=     0 < 33<=     0 < 49<=     0
HugePageFiller: < 65<=     0 < 81<=     0 < 97<=     0 <113<=     0 <129<=     0 <145<=     0
HugePageFiller: <161<=     0 <177<=     0 <193<=     0 <209<=     0 <225<=     0 <241<=     0
HugePageFiller: <249<=     0 <250<=     0 <251<=     0 <252<=     0 <253<=     0 <254<=     0
HugePageFiller: <255<=     0 <256<=     0

HugePageFiller: # of sparsely-accessed released hps with live lifetime a <= # hps < b
HugePageFiller: <   0 ms <=      4 <   1 ms <=      0 <  10 ms <=      0 < 100 ms <=      0 < 1000 ms <=      0 < 10000 ms <=      0
HugePageFiller: < 100000 ms <=      0 < 1000000 ms <=      0

HugePageFiller: # of hps with >= 224 free pages, with different lifetimes.
HugePageFiller: # of sparsely-accessed released hps with lifetime a <= # hps < b
HugePageFiller: <   0 ms <=      0 <   1 ms <=      0 <  10 ms <=      0 < 100 ms <=      0 < 1000 ms <=      0 < 10000 ms <=      0
HugePageFiller: < 100000 ms <=      0 < 1000000 ms <=      0

HugePageFiller: # of hps with lifetime >= 100000 ms.
HugePageFiller: # of sparsely-accessed released hps with a <= # of allocations < b
HugePageFiller: <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0 <  6<=     0
HugePageFiller: <  7<=     0 <  8<=     0 <  9<=     0 < 17<=     0 < 33<=     0 < 49<=     0
HugePageFiller: < 65<=     0 < 81<=     0 < 97<=     0 <113<=     0 <129<=     0 <145<=     0
HugePageFiller: <161<=     0 <177<=     0 <193<=     0 <209<=     0 <225<=     0 <241<=     0
HugePageFiller: <249<=     0 <250<=     0 <251<=     0 <252<=     0 <253<=     0 <254<=     0
HugePageFiller: <255<=     0 <256<=     0

HugePageFiller: # of sparsely-accessed released hps with a <= # of unbacked < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0

HugePageFiller: # of sparsely-accessed released hps with a <= # of swapped < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0

HugePageFiller: # of sparsely-accessed released hps with a <= # of stale < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0

HugePageFiller: # of sparsely-accessed released hps with a <= # of free AND unbacked < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0

HugePageFiller: # of sparsely-accessed released hps with a <= # of free AND swapped < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0

HugePageFiller: # of sparsely-accessed released hps with a <= # of free AND stale < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0

HugePageFiller: 0 of sparsely-accessed released free native pages are swapped.
HugePageFiller: 0 of sparsely-accessed released used native pages are swapped.
HugePageFiller: 0 of sparsely-accessed released free native pages are unbacked.
HugePageFiller: 0 of sparsely-accessed released used native pages are unbacked.
HugePageFiller: 0 of sparsely-accessed released free native pages are stale.
HugePageFiller: 0 of sparsely-accessed released used native pages are stale.
HugePageFiller: 0 of sparsely-accessed released pages hugepage backed out of 4.
HugePageFiller: Of the non-hugepage backed pages of type sparsely-accessed released, 0 tcmalloc pages are free, 0 tcmalloc pages are used.
HugePageFiller: Of the hugepage backed pages of type sparsely-accessed released, 0 tcmalloc pages are free, 0 tcmalloc pages are used.
HugePageFiller: 0 of sparsely-accessed released pages treated out of 4.
HugePageFiller: 0 of sparsely-accessed released pages skipped collapse out of 4.
HugePageFiller: 0 of sparsely-accessed released pages skipped collapse due to backoff out of 4.

HugePageFiller: Sampled Trackers for sparsely-accessed released pages:

HugePageFiller: # of densely-accessed released hps with a<= # of free pages <b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 16<=     1 < 32<=     0 < 48<=     0
HugePageFiller: < 64<=     0 < 80<=     0 < 96<=     0 <112<=     0 <128<=     0 <144<=     0
HugePageFiller: <160<=     0 <176<=     0 <192<=     0 <208<=     0 <224<=     0 <240<=     0
HugePageFiller: <248<=     0 <249<=     0 <250<=     0 <251<=     0 <252<=     0 <253<=     0
HugePageFiller: <254<=     0 <255<=     0

HugePageFiller: # of densely-accessed released hps with a<= longest free range <b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 16<=     1 < 32<=     0 < 48<=     0
HugePageFiller: < 64<=     0 < 80<=     0 < 96<=     0 <112<=     0 <128<=     0 <144<=     0
HugePageFiller: <160<=     0 <176<=     0 <192<=     0 <208<=     0 <224<=     0 <240<=     0
HugePageFiller: <248<=     0 <249<=     0 <250<=     0 <251<=     0 <252<=     0 <253<=     0
HugePageFiller: <254<=     0 <255<=     0

HugePageFiller: # of densely-accessed released hps with a<= # of allocations <b
HugePageFiller: <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0 <  6<=     0
HugePageFiller: <  7<=     0 <  8<=     0 <  9<=     0 < 17<=     0 < 33<=     0 < 49<=     0
HugePageFiller: < 65<=     0 < 81<=     0 < 97<=     0 <113<=     0 <129<=     0 <145<=     0
HugePageFiller: <161<=     0 <177<=     0 <193<=     0 <209<=     0 <225<=     1 <241<=     0
HugePageFiller: <249<=     0 <250<=     0 <251<=     0 <252<=     0 <253<=     0 <254<=     0
HugePageFiller: <255<=     0 <256<=     0

HugePageFiller: # of densely-accessed released hps with live lifetime a <= # hps < b
HugePageFiller: <   0 ms <=      1 <   1 ms <=      0 <  10 ms <=      0 < 100 ms <=      0 < 1000 ms <=      0 < 10000 ms <=      0
HugePageFiller: < 100000 ms <=      0 < 1000000 ms <=      0

HugePageFiller: # of hps with >= 224 free pages, with different lifetimes.
HugePageFiller: # of densely-accessed released hps with lifetime a <= # hps < b
HugePageFiller: <   0 ms <=      0 <   1 ms <=      0 <  10 ms <=      0 < 100 ms <=      0 < 1000 ms <=      0 < 10000 ms <=      0
HugePageFiller: < 100000 ms <=      0 < 1000000 ms <=      0

HugePageFiller: # of hps with lifetime >= 100000 ms.
HugePageFiller: # of densely-accessed released hps with a <= # of allocations < b
HugePageFiller: <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0 <  6<=     0
HugePageFiller: <  7<=     0 <  8<=     0 <  9<=     0 < 17<=     0 < 33<=     0 < 49<=     0
HugePageFiller: < 65<=     0 < 81<=     0 < 97<=     0 <113<=     0 <129<=     0 <145<=     0
HugePageFiller: <161<=     0 <177<=     0 <193<=     0 <209<=     0 <225<=     0 <241<=     0
HugePageFiller: <249<=     0 <250<=     0 <251<=     0 <252<=     0 <253<=     0 <254<=     0
HugePageFiller: <255<=     0 <256<=     0

HugePageFiller: # of densely-accessed released hps with a <= # of unbacked < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0

HugePageFiller: # of densely-accessed released hps with a <= # of swapped < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0

HugePageFiller: # of densely-accessed released hps with a <= # of stale < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0

HugePageFiller: # of densely-accessed released hps with a <= # of free AND unbacked < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0

HugePageFiller: # of densely-accessed released hps with a <= # of free AND swapped < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0

HugePageFiller: # of densely-accessed released hps with a <= # of free AND stale < b
HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     0 <  5<=     0
HugePageFiller: <  6<=     0 <  7<=     0 <  8<=     0 < 40<=     0 < 72<=     0 <104<=     0
HugePageFiller: <136<=     0 <168<=     0 <200<=     0 <232<=     0 <264<=     0 <296<=     0
HugePageFiller: <328<=     0 <360<=     0 <392<=     0 <424<=     0 <456<=     0 <488<=     0
HugePageFiller: <504<=     0 <505<=     0 <506<=     0 <507<=     0 <508<=     0 <509<=     0
HugePageFiller: <510<=     0 <511<=     0

HugePageFiller: 0 of densely-accessed released free native pages are swapped.
HugePageFiller: 0 of densely-accessed released used native pages are swapped.
HugePageFiller: 0 of densely-accessed released free native pages are unbacked.
HugePageFiller: 0 of densely-accessed released used native pages are unbacked.
HugePageFiller: 0 of densely-accessed released free native pages are stale.
HugePageFiller: 0 of densely-accessed released used native pages are stale.
HugePageFiller: 0 of densely-accessed released pages hugepage backed out of 1.
HugePageFiller: Of the non-hugepage backed pages of type densely-accessed released, 0 tcmalloc pages are free, 0 tcmalloc pages are used.
HugePageFiller: Of the hugepage backed pages of type densely-accessed released, 0 tcmalloc pages are free, 0 tcmalloc pages are used.
HugePageFiller: 0 of densely-accessed released pages treated out of 1.
HugePageFiller: 0 of densely-accessed released pages skipped collapse out of 1.
HugePageFiller: 0 of densely-accessed released pages skipped collapse due to backoff out of 1.

HugePageFiller: Sampled Trackers for densely-accessed released pages:

HugePageFiller: 0 hugepages became full after being previously released, out of which 0 pages are hugepage backed.

HugePageFiller: # of densely-accessed hps with completed lifetime a <= # hps < b
HugePageFiller: <   0 ms <=      0 <   1 ms <=      0 <  10 ms <=      0 < 100 ms <=      0 < 1000 ms <=      0 < 10000 ms <=      0
HugePageFiller: < 100000 ms <=      0 < 1000000 ms <=      0

HugePageFiller: # of sparsely-accessed hps with completed lifetime a <= # hps < b
HugePageFiller: <   0 ms <=      1 <   1 ms <=      0 <  10 ms <=      0 < 100 ms <=      0 < 1000 ms <=      0 < 10000 ms <=      0
HugePageFiller: < 100000 ms <=      0 < 1000000 ms <=      0

HugePageFiller: # of broken hps with a <= # of freed pages < b
HugePageFiller: <  1<=     0 <  2<=     0 <  3<=     0 <  4<=     1 <  5<=     1 <  6<=     1
HugePageFiller: <  7<=     1 <  8<=     0 <  9<=     0 < 17<=     1 < 33<=     0 < 49<=     0
HugePageFiller: < 65<=     0 < 81<=     0 < 97<=     0 <113<=     0 <129<=     0 <145<=     0
HugePageFiller: <161<=     0 <177<=     0 <193<=     0 <209<=     0 <225<=     0 <241<=     0
HugePageFiller: <249<=     0 <250<=     0 <251<=     0 <252<=     0 <253<=     0 <254<=     0
HugePageFiller: <255<=     1 <256<=     0

HugePageFiller: time series over 5 min interval

HugePageFiller: realized fragmentation: 0.0 MiB
HugePageFiller: minimum free pages: 0 (0 backed)
HugePageFiller: at peak demand: 3547 pages (and 255 free, 38 unmapped)

HugePageFiller: Since the start of the execution, 0 subreleases (0 pages) were skipped due to either recent (0s) peaks, or the sum of short-term (0s) fluctuations and long-term (0s) trends.
HugePageFiller: 0.0000% of decisions confirmed correct, 0 pending (0.0000% of pages, 0 pending), as per anticipated 300s realized fragmentation.
HugePageFiller: Subrelease stats last 10 min: total 306 pages subreleased.
)"));

  absl::flat_hash_set<const PageTracker*> expected_pts, actual_pts;
  for (const auto& alloc : allocs) {
    expected_pts.insert(alloc.pt);
  }
  actual_pts.reserve(expected_pts.size());

  bool dupe_seen = false;
  {
    PageHeapSpinLockHolder l;
    filler_.ForEachHugePage([&](const PageTracker& pt) {
      // We are holding the page heap lock, so refrain from allocating
      // (including using Google Test helpers).
      dupe_seen = dupe_seen || actual_pts.contains(&pt);

      if (actual_pts.size() == actual_pts.capacity()) {
        return;
      }

      TC_CHECK(actual_pts.insert(&pt).second);
    });
  }
  EXPECT_FALSE(dupe_seen);
  EXPECT_THAT(actual_pts, Eq(expected_pts));

  for (const auto& alloc : allocs) {
    Delete(alloc);
  }
}

TEST_F(FillerTest, StaleHistograms) {
  randomize_density_ = false;
  FakePageFlags pageflags;
  FakeResidency residency;

  PAlloc a = Allocate(Length(1));
  PAlloc b = Allocate(Length(200));
  PAlloc c = Allocate(Length(129));
  PAlloc d = Allocate(Length(129));

  residency.SetUnbackedAndSwappedBitmaps(a.p.start_addr(), {}, {});
  residency.SetUnbackedAndSwappedBitmaps(c.p.start_addr(), {}, {});
  residency.SetUnbackedAndSwappedBitmaps(d.p.start_addr(), {}, {});
  ResidencyBitmap stale;
  stale.SetBit(1);
  pageflags.SetStaleBitmap(a.p.start_addr(), stale);
  pageflags.SetStaleBitmap(c.p.start_addr(), stale);
  pageflags.SetStaleBitmap(d.p.start_addr(), stale);
  TreatHugepageTrackers(EnableCollapse::kDisabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);

  // Delete 'a' to make page 0 of HP1 free and stale.
  Delete(a);

  std::string buffer = PrintToString(1024 * 1024, [&](Printer& printer) {
    PageHeapSpinLockHolder l;
    filler_.Print(printer, /*everything=*/true, pageflags);
  });

  // TreatHugepageTrackers subreleased all 3 stale trackers' free pages, moving
  // them to released; deleting 'a' then moved HP1 to partial released.
  EXPECT_THAT(buffer,
              testing::HasSubstr(
                  "HugePageFiller: # of sparsely-accessed "
                  "partial released hps with a <= # of stale < b\n"
                  "HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     1"));

  EXPECT_THAT(buffer,
              testing::HasSubstr(
                  "HugePageFiller: # of sparsely-accessed partial released hps "
                  "with a <= # of free AND stale < b\n"
                  "HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     1"));

  EXPECT_THAT(buffer,
              testing::HasSubstr(
                  "HugePageFiller: # of sparsely-accessed "
                  "released hps with a <= # of stale < b\n"
                  "HugePageFiller: <  0<=     0 <  1<=     0 <  2<=     2"));

  EXPECT_THAT(buffer,
              testing::HasSubstr(
                  "HugePageFiller: # of sparsely-accessed released hps "
                  "with a <= # of free AND stale < b\n"
                  "HugePageFiller: <  0<=     2 <  1<=     0 <  2<=     0"));

  Delete(b);
  Delete(c);
  Delete(d);
}

TEST_F(FillerTest, BrokenHugePageFreedPagesTextHistogram) {
  randomize_density_ = false;
  const SpanAllocInfo sparse = {1, AccessDensityPrediction::kSparse};

  // Allocate kPagesPerHugePage - 2 pages on one hugepage so breaking it frees
  // 2 pages ([2, 2]).
  PAlloc keep =
      AllocateWithSpanAllocInfo(kPagesPerHugePage - Length(3), sparse);
  PAlloc free_later = AllocateWithSpanAllocInfo(Length(1), sparse);
  ASSERT_EQ(keep.pt, free_later.pt);

  ASSERT_EQ(ReleasePages(Length(2)), Length(2));
  EXPECT_FALSE(keep.pt->unbroken());

  // Subsequent release on an already-broken tracker must not increment bucket
  // [1, 1].
  Delete(free_later);
  ASSERT_EQ(ReleasePages(Length(1)), Length(1));

  FakePageFlags pageflags;
  std::string text = PrintToString(1024 * 1024, [&](Printer& printer) {
    PageHeapSpinLockHolder l;
    filler_.Print(printer, /*everything=*/true, pageflags);
  });
  EXPECT_THAT(
      text,
      testing::HasSubstr(
          "HugePageFiller: # of broken hps with a <= # of freed pages < b\n"
          "HugePageFiller: <  1<=     0 <  2<=     1"));

  Delete(keep);
}

// Test Get and Put operations on the filler work correctly when number of
// objects are provided.  We expect that Get requests with sparsely-accessed
// and densely-accessed spans are satisfied by their respective allocs.
TEST_F(FillerTest, GetsAndPuts) {
  randomize_density_ = false;
  absl::BitGen rng;
  std::vector<PAlloc> sparsely_accessed_allocs;
  std::vector<PAlloc> densely_accessed_allocs;
  SpanAllocInfo sparsely_accessed_info = {1, AccessDensityPrediction::kSparse};
  SpanAllocInfo densely_accessed_info = {kMaxValidPages.raw_num(),
                                         AccessDensityPrediction::kDense};
  static const HugeLength kNumHugePages = NHugePages(64);
  for (auto i = Length(0); i < kNumHugePages.in_pages(); ++i) {
    ASSERT_EQ(filler_.pages_allocated(), i);
    // Randomly select whether the next span should be sparsely-accessed or
    // densely-accessed.
    if (absl::Bernoulli(rng, 0.5)) {
      sparsely_accessed_allocs.push_back(
          AllocateWithSpanAllocInfo(Length(1), sparsely_accessed_info));
      EXPECT_EQ(filler_.pages_allocated(AccessDensityPrediction::kSparse),
                Length(sparsely_accessed_allocs.size()));
    } else {
      densely_accessed_allocs.push_back(
          AllocateWithSpanAllocInfo(Length(1), densely_accessed_info));
      EXPECT_EQ(filler_.pages_allocated(AccessDensityPrediction::kDense),
                Length(densely_accessed_allocs.size()));
    }
  }
  EXPECT_GE(filler_.size(), kNumHugePages);
  EXPECT_LE(filler_.size(), kNumHugePages + NHugePages(1));
  // clean up, check for failures
  for (auto a : densely_accessed_allocs) {
    Delete(a);
  }
  ASSERT_EQ(filler_.pages_allocated(AccessDensityPrediction::kDense),
            Length(0));
  for (auto a : sparsely_accessed_allocs) {
    Delete(a);
  }
  ASSERT_EQ(filler_.pages_allocated(AccessDensityPrediction::kSparse),
            Length(0));
  ASSERT_EQ(filler_.pages_allocated(), Length(0));
}

// Test that filler tries to release pages from the sparsely - accessed allocs
// before attempting to release pages from the densely - accessed allocs.
TEST_F(FillerTest, ReleasePrioritySparseAndDenseAllocs) {
  randomize_density_ = false;
  const Length N = kPagesPerHugePage;
  const Length kToBeReleased(4);
  SpanAllocInfo sparsely_accessed_info = {1, AccessDensityPrediction::kSparse};
  auto sparsely_accessed_alloc = AllocateVectorWithSpanAllocInfo(
      N - kToBeReleased, sparsely_accessed_info);
  ASSERT_EQ(sparsely_accessed_alloc.size(), 1);
  SpanAllocInfo densely_accessed_info = {kMaxValidPages.raw_num(),
                                         AccessDensityPrediction::kDense};
  auto densely_accessed_alloc =
      AllocateVectorWithSpanAllocInfo(N - kToBeReleased, densely_accessed_info);
  for (auto a : densely_accessed_alloc) {
    ASSERT_EQ(a.pt, densely_accessed_alloc.front().pt);
  }
  EXPECT_EQ(ReleasePages(Length(1)), kToBeReleased);
  auto get_released_pages = [&](const std::vector<PAlloc>& alloc) {
    return alloc.front().pt->released_pages();
  };
  EXPECT_EQ(get_released_pages(sparsely_accessed_alloc), kToBeReleased);
  EXPECT_EQ(get_released_pages(densely_accessed_alloc), Length(0));
  EXPECT_EQ(ReleasePages(Length(1)), kToBeReleased);
  EXPECT_EQ(get_released_pages(densely_accessed_alloc), kToBeReleased);
  EXPECT_EQ(get_released_pages(sparsely_accessed_alloc), kToBeReleased);
  DeleteVector(sparsely_accessed_alloc);
  DeleteVector(densely_accessed_alloc);
}

// Repeatedly grow from FLAG_bytes to FLAG_bytes * growth factor, then shrink
// back down by random deletion. Then release partial hugepages until
// pageheap is bounded by some fraction of usage.  Measure the blowup in VSS
// footprint.
TEST_F(FillerTest, BoundedVSS) {
  randomize_density_ = false;
  absl::BitGen rng;
  const Length baseline = LengthFromBytes(absl::GetFlag(FLAGS_bytes));
  const Length peak = baseline * absl::GetFlag(FLAGS_growth_factor);

  std::vector<PAlloc> allocs;
  while (filler_.used_pages() < baseline) {
    allocs.push_back(Allocate(Length(1)));
  }
  EXPECT_EQ(filler_.pages_allocated(), Length(allocs.size()));

  for (int i = 0; i < 10; ++i) {
    while (filler_.used_pages() < peak) {
      allocs.push_back(Allocate(Length(1)));
    }
    std::shuffle(allocs.begin(), allocs.end(), rng);
    size_t limit = allocs.size();
    while (filler_.used_pages() > baseline) {
      --limit;
      Delete(allocs[limit]);
    }
    allocs.resize(limit);
    ReleasePages(kMaxValidPages);
    // Compare the total size of the hugepages in the filler and the allocated
    // pages.
    EXPECT_LE(filler_.size().in_bytes(),
              2 * filler_.pages_allocated().in_bytes());
  }
  while (!allocs.empty()) {
    Delete(allocs.back());
    allocs.pop_back();
  }
}

// In b/265337869, we observed failures in the huge_page_filler due to mixing
// of hugepages between sparsely-accessed and densely-accessed allocs. The
// test below reproduces the buggy situation.
TEST_F(FillerTest, CounterUnderflow) {
  randomize_density_ = false;
  const Length N = kPagesPerHugePage;
  const Length kToBeReleased(kPagesPerHugePage / 2 + Length(1));
  // First allocate a densely-accessed span, then release the remaining pages
  // on the hugepage.  This would move the hugepage to
  // regular_alloc_partial_released_.
  SpanAllocInfo densely_accessed_info = {kMaxValidPages.raw_num(),
                                         AccessDensityPrediction::kDense};
  auto densely_accessed_alloc =
      AllocateVectorWithSpanAllocInfo(N - kToBeReleased, densely_accessed_info);
  EXPECT_EQ(ReleasePages(Length(kToBeReleased)), kToBeReleased);
  // Then allocate a sparsely-accessed objects span.  The previous hugepage
  // should not be used since while allocating a sparsely-accessed objects
  // span, we do not check densely-accessed alloc.
  SpanAllocInfo sparsely_accessed_info = {1, AccessDensityPrediction::kSparse};
  auto sparsely_accessed_alloc = AllocateVectorWithSpanAllocInfo(
      Length(kToBeReleased), sparsely_accessed_info);
  for (const auto& a1 : sparsely_accessed_alloc) {
    for (const auto& a2 : densely_accessed_alloc) {
      EXPECT_NE(a1.pt, a2.pt);
    }
  }
  DeleteVector(sparsely_accessed_alloc);
  DeleteVector(densely_accessed_alloc);
}

// In b/270916852, we observed that the huge_page_filler may fail to release
// memory when densely-accessed alloc is being used.  This is due to the
// presence of partially released and fully released pages in densely-accessed
// alloc.  The comparator in use does not make correct choices in presence of
// such hugepages.  The test below reproduces the buggy situation.
TEST_F(FillerTest, ReleasePagesFromDenseAlloc) {
  randomize_density_ = false;
  constexpr size_t kCandidatesForReleasingMemory =
      HugePageFiller<PageTracker>::kCandidatesForReleasingMemory;
  // Allocate all pages from kCandidate hugepages. We will eventually delete
  // kPagesPerHugepage/2 - 1 pages from them.
  const Length kToBeUsed1(kPagesPerHugePage / 2 + Length(1));
  std::vector<std::vector<PAlloc>> allocs;
  SpanAllocInfo densely_accessed_info = {kMaxValidPages.raw_num(),
                                         AccessDensityPrediction::kDense};
  for (int i = 0; i < kCandidatesForReleasingMemory; ++i) {
    std::vector<PAlloc> temp = AllocateVectorWithSpanAllocInfo(
        kPagesPerHugePage, densely_accessed_info);
    allocs.insert(allocs.end(), temp);
  }
  // Allocate all pages from kCandidate (does not really matter) more
  // hugepages. We will eventually delete kPagesPerHugepage/2 - 2 pages from
  // these. These allocations also need one fresh hugepage each and they use
  // more pages than the previously allocated hugepages.
  const Length kToBeUsed2(kPagesPerHugePage / 2 + Length(2));
  for (int i = 0; i < kCandidatesForReleasingMemory; ++i) {
    std::vector<PAlloc> temp = AllocateVectorWithSpanAllocInfo(
        kPagesPerHugePage, densely_accessed_info);
    allocs.insert(allocs.end(), temp);
  }
  // Delete the allocations that we would like to release.
  for (int i = 0; i < kCandidatesForReleasingMemory; ++i) {
    DeleteRange(allocs[i].begin() + kToBeUsed1.raw_num(), allocs[i].end());
    allocs[i].erase(allocs[i].begin() + kToBeUsed1.raw_num(), allocs[i].end());
  }
  // Release the free portion from these hugepages.
  const Length kExpectedReleased1 =
      kCandidatesForReleasingMemory * (kPagesPerHugePage - kToBeUsed1);
  EXPECT_EQ(ReleasePages(kExpectedReleased1), kExpectedReleased1);
  // Delete the allocations that we would like to release.
  for (int i = kCandidatesForReleasingMemory;
       i < 2 * kCandidatesForReleasingMemory; ++i) {
    DeleteRange(allocs[i].begin() + kToBeUsed2.raw_num(), allocs[i].end());
    allocs[i].erase(allocs[i].begin() + kToBeUsed2.raw_num(), allocs[i].end());
  }
  // Try to release more memory.  We should continue to make progress and
  // return all of the pages we tried to.
  const Length kExpectedReleased2 =
      kCandidatesForReleasingMemory * (kPagesPerHugePage - kToBeUsed2);
  EXPECT_EQ(ReleasePages(kExpectedReleased2), kExpectedReleased2);
  EXPECT_EQ(filler_.free_pages(), Length(0));

  for (auto alloc : allocs) {
    DeleteVector(alloc);
  }
}

TEST_F(FillerTest, ReleasePagesFromDenseAlloc_SpansAllocated) {
  randomize_density_ = false;
  constexpr size_t kCandidatesForReleasingMemory =
      HugePageFiller<PageTracker>::kCandidatesForReleasingMemory;
  // Make kCandidate memory allocations of length kPagesPerHugepage/2 + 1.
  // Note that a fresh hugepage will be used for each alloction.
  const Length kToBeUsed1(kPagesPerHugePage / 2 + Length(1));
  std::vector<PAlloc> allocs;
  std::vector<PAlloc> allocs_to_be_released;
  SpanAllocInfo densely_accessed_info = {kMaxValidPages.raw_num(),
                                         AccessDensityPrediction::kDense};
  for (int i = 0; i < kCandidatesForReleasingMemory; ++i) {
    std::vector<PAlloc> temp =
        AllocateVectorWithSpanAllocInfo(kToBeUsed1, densely_accessed_info);
    allocs.insert(allocs.end(), temp.begin(), temp.end());
    temp = AllocateVectorWithSpanAllocInfo(kPagesPerHugePage - kToBeUsed1,
                                           densely_accessed_info);
    allocs_to_be_released.insert(allocs_to_be_released.end(), temp.begin(),
                                 temp.end());
  }
  // Release the allocs that were made so that the actual we care about are on
  // fresh hugepages.
  DeleteVector(allocs_to_be_released);
  allocs_to_be_released.clear();
  // Release the free portion from these hugepages.
  const Length kExpectedReleased1 =
      kCandidatesForReleasingMemory * (kPagesPerHugePage - kToBeUsed1);
  EXPECT_EQ(ReleasePages(kExpectedReleased1), kExpectedReleased1);
  // Fill up the hugepages again so that subsequent allocations are made on
  // fresh hugepages.
  for (int i = 0; i < kCandidatesForReleasingMemory; ++i) {
    std::vector<PAlloc> temp = AllocateVectorWithSpanAllocInfo(
        kPagesPerHugePage - kToBeUsed1, densely_accessed_info);
    allocs_to_be_released.insert(allocs_to_be_released.end(), temp.begin(),
                                 temp.end());
  }
  //  Allocate kCandidate (does not really matter) more hugepages with
  //  allocations of length kPagesPerHugepage/2 + 2. These allocations also
  //  need one fresh hugepage each and they use more pages than the previously
  //  allocated hugepages.
  std::vector<PAlloc> allocs_to_be_released_2;
  const Length kToBeUsed2(kPagesPerHugePage / 2 + Length(2));
  for (int i = 0; i < kCandidatesForReleasingMemory; ++i) {
    std::vector<PAlloc> temp =
        AllocateVectorWithSpanAllocInfo(kToBeUsed2, densely_accessed_info);
    allocs.insert(allocs.end(), temp.begin(), temp.end());
    temp = AllocateVectorWithSpanAllocInfo(kPagesPerHugePage - kToBeUsed2,
                                           densely_accessed_info);
    allocs_to_be_released_2.insert(allocs_to_be_released_2.end(), temp.begin(),
                                   temp.end());
  }
  // Release the allocs that were made so that the actual we care about are on
  // fresh hugepages.
  DeleteVector(allocs_to_be_released_2);
  allocs_to_be_released_2.clear();
  // Try to release more memory.  We should continue to make progress and
  // return all of the pages we tried to.
  const Length kExpectedReleased2 =
      kCandidatesForReleasingMemory * (kPagesPerHugePage - kToBeUsed2);
  EXPECT_EQ(ReleasePages(kExpectedReleased2), kExpectedReleased2);
  EXPECT_EQ(filler_.free_pages(), Length(0));

  for (auto alloc : allocs) {
    Delete(alloc);
  }
  DeleteVector(allocs_to_be_released);
}

TEST_F(FillerTest, ReleasedPagesStatistics) {
  constexpr Length N = kPagesPerHugePage / 4;

  std::vector<PAlloc> a1 = AllocateVector(N);
  ASSERT_TRUE(!a1.empty());

  const Length released = ReleasePages(kPagesPerHugePage);
  // We should have released some memory.
  EXPECT_NE(released, Length(0));
  // Since we have only a single allocation, its pages should all be used on
  // released pages.
  EXPECT_EQ(filler_.size(), NHugePages(1));
  EXPECT_EQ(filler_.used_pages(), N);
  EXPECT_EQ(filler_.free_pages(), Length(0));
  EXPECT_EQ(filler_.used_pages_in_released(), N);
  EXPECT_EQ(filler_.used_pages_in_any_subreleased(), N);

  // Now differentiate fully released from partially released.  Make an
  // allocation and return it.
  std::vector<PAlloc> a2 =
      AllocateVectorWithSpanAllocInfo(N, a1.front().span_alloc_info);

  // We now have N pages for a1, N pages for a2, and 2N pages
  // released.
  EXPECT_EQ(filler_.size(), NHugePages(1));
  EXPECT_EQ(filler_.used_pages(), 2 * N);
  EXPECT_EQ(filler_.free_pages(), Length(0));
  EXPECT_EQ(filler_.used_pages_in_released(), 2 * N);
  EXPECT_EQ(filler_.used_pages_in_any_subreleased(), 2 * N);

  DeleteVector(a2);

  // We now have N pages for a1, N pages free (but mapped), and 2N pages
  // released.
  EXPECT_EQ(filler_.used_pages(), N);
  EXPECT_EQ(filler_.free_pages(), N);
  EXPECT_EQ(filler_.used_pages_in_released(), Length(0));
  EXPECT_EQ(filler_.used_pages_in_any_subreleased(), N);

  DeleteVector(a1);
}

TEST_F(FillerTest, ConcurrentTreatmentInterferenceStress) {
  std::atomic<bool> done(false);
  randomize_density_ = false;

  FakePageFlags pageflags;
  FakeResidency residency;
  SpanAllocInfo info;
  info.objects_per_span = 1;
  info.density = AccessDensityPrediction::kSparse;
  std::vector<PAlloc> allocated;
  const Length kAlloc = kPagesPerHugePage / 2 + Length(1);

  set_anon_vma_name_.SetIgnoreName(true);

  for (int i = 0; i < 1000; ++i) {
    PAlloc p1 = AllocateWithSpanAllocInfo(kAlloc, info);
    allocated.push_back(p1);
    p1.pt->SetTagState({.sampled_for_tagging = true, .record_time = 0});
    pageflags.MarkHugePageBacked(p1.p.start_addr(), false);
    Bitmap<kMaxResidencyBits> unbacked, swapped;
    unbacked.SetRange(0, 128);
    swapped.SetRange(128, 128);
    residency.SetUnbackedAndSwappedBitmaps(p1.p.start_addr(), unbacked,
                                           swapped);
    pageflags.SetStaleBitmap(p1.p.start_addr(), {});
  }

  auto collapse_function = [&]() {
    while (!done.load(std::memory_order_acquire)) {
      FakeClock::Advance(absl::Minutes(10));
      TreatHugepageTrackers(EnableCollapse::kEnabled,
                            EnableUnfilteredCollapse::kDisabled, &pageflags,
                            &residency);
    }
  };
  std::thread collapse_thread = std::thread(collapse_function);

  for (auto& p : allocated) {
    DeleteRaw(p);
  }

  done = true;
  collapse_thread.join();

  DrainFreedTrackers();
  CheckStats();
}

TEST_F(FillerTest, PreferBackedFillerPages) {
  SpanAllocInfo info = {.objects_per_span = 1,
                        .density = AccessDensityPrediction::kSparse};

  // Fill a single hugepage in the filler:
  //   sep0 (1), unbacked_hole (4), sep1 (1), backed_hole (6), tail (rest)
  PAlloc sep0 = AllocateWithSpanAllocInfo(Length(1), info);
  PAlloc unbacked_hole = AllocateWithSpanAllocInfo(Length(4), info);
  PAlloc sep1 = AllocateWithSpanAllocInfo(Length(1), info);
  PAlloc backed_hole = AllocateWithSpanAllocInfo(Length(6), info);
  PAlloc tail = AllocateWithSpanAllocInfo(kPagesPerHugePage - Length(12), info);
  ASSERT_EQ(filler_.size(), NHugePages(1));

  // Subrelease unbacked_hole (4 pages) first so [1, 5) is unbacked.
  DeleteRaw(unbacked_hole);
  EXPECT_EQ(HardReleasePages(Length(4)), Length(4));
  EXPECT_EQ(filler_.unmapped_pages(), Length(4));

  // Now free backed_hole (6 pages) so [6, 12) remains backed on the same
  // PARTIAL tracker.
  DeleteRaw(backed_hole);
  EXPECT_EQ(filler_.unmapped_pages(), Length(4));

  // TryGet(Length(2), info, PreferBackedPages::kEnabled) uses the 6-page
  // backed hole [6, 12) rather than the smaller 4-page unbacked hole [1, 5),
  // keeping unmapped_pages() == 4 and leaving [8, 12) (4 backed pages) free.
  PageTracker* pt1 = nullptr;
  PageId page1;
  {
    PageHeapSpinLockHolder l;
    auto res = filler_.TryGet(Length(2), info, PreferBackedPages::kEnabled,
                              PreferReleasedOverDonated::kDisabled);
    pt1 = res.pt;
    page1 = res.page;
    total_allocated_ += Length(2);
  }
  ASSERT_NE(pt1, nullptr);
  EXPECT_EQ(page1, backed_hole.p);
  EXPECT_EQ(filler_.unmapped_pages(), Length(4));

  // Flip to PreferBackedPages::kDisabled while live allocations remain on the
  // tracker: TryGet(Length(2), info, PreferBackedPages::kDisabled) picks the
  // 4-page unbacked hole [1, 5) over the 4-page backed remainder [8, 12)
  // (lower page offset tie-break), dropping unmapped_pages() to 2 and leaving
  // [3, 5) (2 unbacked pages) free.
  PageTracker* pt2 = nullptr;
  PageId page2;
  {
    PageHeapSpinLockHolder l;
    auto res = filler_.TryGet(Length(2), info, PreferBackedPages::kDisabled,
                              PreferReleasedOverDonated::kDisabled);
    pt2 = res.pt;
    page2 = res.page;
    total_allocated_ += Length(2);
  }
  ASSERT_NE(pt2, nullptr);
  EXPECT_EQ(page2, unbacked_hole.p);
  EXPECT_EQ(filler_.unmapped_pages(), Length(2));

  // Flip back to PreferBackedPages::kEnabled: TryGet(Length(2), info,
  // PreferBackedPages::kEnabled) picks the 4-page backed hole [8, 12) over the
  // exact-fit 2-page unbacked hole [3, 5), keeping unmapped_pages() == 2.
  PageTracker* pt3 = nullptr;
  PageId page3;
  {
    PageHeapSpinLockHolder l;
    auto res = filler_.TryGet(Length(2), info, PreferBackedPages::kEnabled,
                              PreferReleasedOverDonated::kDisabled);
    pt3 = res.pt;
    page3 = res.page;
    total_allocated_ += Length(2);
  }
  ASSERT_NE(pt3, nullptr);
  EXPECT_EQ(page3, backed_hole.p + Length(2));
  EXPECT_EQ(filler_.unmapped_pages(), Length(2));

  // Clean up remaining allocations.
  PAlloc partial_backed1{
      .pt = pt1, .p = page1, .n = Length(2), .span_alloc_info = info};
  PAlloc partial_unbacked{
      .pt = pt2, .p = page2, .n = Length(2), .span_alloc_info = info};
  PAlloc partial_backed2{
      .pt = pt3, .p = page3, .n = Length(2), .span_alloc_info = info};
  DeleteRaw(partial_backed1);
  DeleteRaw(partial_unbacked);
  DeleteRaw(partial_backed2);
  DeleteRaw(sep0);
  DeleteRaw(sep1);
  DeleteRaw(tail);
}

TEST_F(FillerTest, ContributeSamplesAcrossModuloFourResidues) {
  randomize_density_ = false;
  set_anon_vma_name_.SetIgnoreName(true);

  const Length kAlloc = kPagesPerHugePage / 2 + Length(1);
  SpanAllocInfo sparse_info = {1, AccessDensityPrediction::kSparse};

  // Raw NextRandom(rng_) % 100 == 0 could only ever sample contributions with
  // index % 4 == 3 because 100 % 4 == 0 and the 48-bit LCG low 2 bits cycle
  // with period 4. Verify all four mod-4 residues are sampled.
  std::array<int, 4> residue_counts = {0, 0, 0, 0};
  for (int i = 0; i < 4000; ++i) {
    PAlloc p = AllocateWithSpanAllocInfo(kAlloc, sparse_info);
    if (p.pt->GetTagState().sampled_for_tagging) {
      ++residue_counts[i % 4];
    }
    DeleteRaw(p);
  }
  for (int r = 0; r < 4; ++r) {
    EXPECT_GT(residue_counts[r], 0) << "residue " << r;
  }
  DrainFreedTrackers();
  CheckStats();
}

TEST(SkipSubreleaseIntervalsTest, EmptyIsNotEnabled) {
  // When we have a limit hit, we pass SkipSubreleaseIntervals{} to the
  // filler. Make sure it doesn't signal that we should skip the limit.
  EXPECT_FALSE(SkipSubreleaseIntervals{}.SkipSubreleaseEnabled());
}

TEST_F(FillerTest, TryGetReturnsPerPagePreviouslyUnbackedState) {
  const SpanAllocInfo kSparseInfo = {1, AccessDensityPrediction::kSparse};
  // Allocate pages 0, 1, 2 on a single hugepage, leaving [3, kPagesPerHugePage)
  // free, and subrelease the free tail so pages [0, 2] remain backed while
  // [3, kPagesPerHugePage) become unbacked (`released_by_page_`).
  PAlloc a0 = AllocateWithSpanAllocInfo(Length(1), kSparseInfo);
  PAlloc a1 = AllocateWithSpanAllocInfo(Length(1), kSparseInfo);
  PAlloc a2 = AllocateWithSpanAllocInfo(Length(1), kSparseInfo);
  ASSERT_EQ(a0.pt, a1.pt);
  ASSERT_EQ(a1.pt, a2.pt);
  EXPECT_EQ(ReleasePages(kPagesPerHugePage - Length(3)),
            kPagesPerHugePage - Length(3));
  ASSERT_EQ(a0.pt->released_pages(), kPagesPerHugePage - Length(3));

  // Free page 0 (`a0`): page 0 is still backed (`released_by_page_[0] == 0`),
  // while pages [3, kPagesPerHugePage) are unbacked. The tracker moves to
  // `regular_alloc_partial_released_`.
  DeleteRaw(a0);
  ASSERT_EQ(a1.pt->released_pages(), kPagesPerHugePage - Length(3));

  // Re-allocating 1 page pops page 0 (`previously_unbacked == Length(0)`), so
  // `TryGet` must report `from_released == false` rather than list-level
  // `true`.
  PAlloc re_a0 = AllocateWithSpanAllocInfo(Length(1), kSparseInfo);
  EXPECT_EQ(re_a0.p, a0.p);
  EXPECT_FALSE(re_a0.from_released);

  // The next 1-page allocation pops page 3 (`previously_unbacked ==
  // Length(1)`), which was unbacked and must report `from_released == true`.
  PAlloc a3 = AllocateWithSpanAllocInfo(Length(1), kSparseInfo);
  EXPECT_TRUE(a3.from_released);

  DeleteRaw(re_a0);
  DeleteRaw(a1);
  DeleteRaw(a2);
  DeleteRaw(a3);
}

TEST_F(FillerTestWithSubreleaseUnbacked,
       OnCollapseSuccessCountsDonatedTracker) {
  randomize_density_ = false;
  const Length kDonatedAlloc = kPagesPerHugePage - Length(10);
  PAlloc regular = Allocate(Length(2), /*donated=*/false);
  PAlloc donated = Allocate(kDonatedAlloc, /*donated=*/true);
  ASSERT_TRUE(donated.pt->donated());
  ASSERT_FALSE(regular.pt->donated());

  donated.pt->set_unbroken(/*status=*/false);
  ASSERT_FALSE(donated.pt->unbroken());
  EXPECT_EQ(GetHugePageTreatmentStats().collapse_donated_succeeded,
            NHugePages(0));

  FakePageFlags pageflags;
  FakeResidency residency;
  pageflags.MarkHugePageBacked(regular.p.start_addr(),
                               /*is_hugepage_backed=*/true);
  pageflags.MarkHugePageBacked(donated.p.start_addr(),
                               /*is_hugepage_backed=*/false);
  residency.SetUnbackedAndSwappedBitmaps(donated.p.start_addr(), {}, {});
  pageflags.SetStaleBitmap(donated.p.start_addr(), {});

  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);

  EXPECT_EQ(GetHugePageTreatmentStats().collapse_succeeded, NHugePages(1));
  EXPECT_EQ(GetHugePageTreatmentStats().collapse_donated_succeeded,
            NHugePages(1));
  EXPECT_TRUE(donated.pt->unbroken());
  EXPECT_FALSE(donated.pt->donated());

  EXPECT_TRUE(Delete(donated));
  EXPECT_TRUE(Delete(regular));
}

TEST_F(FillerTestWithSubreleaseUnbacked,
       OnCollapseSuccessPreservesDonatedTracker) {
  randomize_density_ = false;
  preserve_donated_on_collapse_ = PreserveDonatedOnCollapse::kEnabled;
  // Contribute a regular hugepage with 254 free pages first, then contribute
  // tail slack from a live multi-hugepage allocation (`donated=true`, 10 slack
  // pages) onto `donated_alloc_`.
  const Length kDonatedAlloc = kPagesPerHugePage - Length(10);
  PAlloc regular = Allocate(Length(2), /*donated=*/false);
  PAlloc donated = Allocate(kDonatedAlloc, /*donated=*/true);
  ASSERT_TRUE(donated.pt->donated());
  ASSERT_FALSE(regular.pt->donated());

  // Model a donated tracker originating from a reused broken hugepage
  // (`!unbroken()`) that is collapsed by userspace collapse treatment.
  donated.pt->set_unbroken(/*status=*/false);
  ASSERT_FALSE(donated.pt->unbroken());

  FakePageFlags pageflags;
  FakeResidency residency;
  pageflags.MarkHugePageBacked(regular.p.start_addr(),
                               /*is_hugepage_backed=*/true);
  pageflags.MarkHugePageBacked(donated.p.start_addr(),
                               /*is_hugepage_backed=*/false);
  residency.SetUnbackedAndSwappedBitmaps(donated.p.start_addr(), {}, {});
  pageflags.SetStaleBitmap(donated.p.start_addr(), {});

  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);

  EXPECT_EQ(GetHugePageTreatmentStats().collapse_succeeded, NHugePages(1));
  EXPECT_EQ(GetHugePageTreatmentStats().collapse_donated_succeeded,
            NHugePages(1));
  EXPECT_TRUE(donated.pt->unbroken());
  // When `PreserveDonatedOnCollapse::kEnabled` is set, `OnCollapseSuccess`
  // re-inserts a donated tracker via `DonateToFillerList` so it remains on
  // `donated_alloc_` (`donated() == true`) rather than moving to
  // `regular_alloc_`, where its shorter free range (10 pages vs. 254 on
  // `regular`) would cause small allocations to prefer it and abandon the tail
  // when `donated` is freed.
  EXPECT_TRUE(donated.pt->donated());

  PAlloc small = Allocate(Length(1), /*donated=*/false);
  EXPECT_EQ(small.pt, regular.pt);
  EXPECT_TRUE(donated.pt->donated());

  EXPECT_TRUE(Delete(donated));
  Delete(small);
  EXPECT_TRUE(Delete(regular));
}

TEST_F(FillerTestWithSubreleaseUnbacked,
       OnCollapseSuccessTogglesPreserveDonatedTracker) {
  randomize_density_ = false;
  const Length kDonatedAlloc = kPagesPerHugePage - Length(10);
  PAlloc regular = Allocate(Length(2), /*donated=*/false);
  ASSERT_FALSE(regular.pt->donated());

  FakePageFlags pageflags;
  FakeResidency residency;
  pageflags.MarkHugePageBacked(regular.p.start_addr(),
                               /*is_hugepage_backed=*/true);

  auto collapse_broken_donated_tracker =
      [&](PreserveDonatedOnCollapse mode) -> PAlloc {
    preserve_donated_on_collapse_ = mode;
    PAlloc donated = Allocate(kDonatedAlloc, /*donated=*/true);
    EXPECT_TRUE(donated.pt->donated());
    donated.pt->set_unbroken(/*status=*/false);
    EXPECT_FALSE(donated.pt->unbroken());
    pageflags.MarkHugePageBacked(donated.p.start_addr(),
                                 /*is_hugepage_backed=*/false);
    residency.SetUnbackedAndSwappedBitmaps(donated.p.start_addr(), {}, {});
    pageflags.SetStaleBitmap(donated.p.start_addr(), {});
    TreatHugepageTrackers(EnableCollapse::kEnabled,
                          EnableUnfilteredCollapse::kDisabled, &pageflags,
                          &residency);
    pageflags.MarkHugePageBacked(donated.p.start_addr(),
                                 /*is_hugepage_backed=*/true);
    return donated;
  };

  auto expect_backed_hugepages = [&](HugeLength expected_regular,
                                     HugeLength expected_donated) {
    std::string buffer_text = PrintToString(1024 * 1024, [&](Printer& printer) {
      PageHeapSpinLockHolder l;
      filler_.Print(printer, /*everything=*/true, pageflags);
    });
    EXPECT_THAT(
        buffer_text,
        testing::HasSubstr(absl::StrFormat(
            "HugePageFiller: %v of sparsely-accessed regular pages hugepage "
            "backed out of %v.",
            expected_regular, expected_regular)));
    EXPECT_THAT(buffer_text,
                testing::HasSubstr(absl::StrFormat(
                    "HugePageFiller: %v of donated pages hugepage backed out "
                    "of %v.",
                    expected_donated, expected_donated)));
  };

  // 1. With `PreserveDonatedOnCollapse::kDisabled`, collapsing `d1` moves it
  // from `donated_alloc_` to `regular_alloc_.sparse`.
  PAlloc d1 =
      collapse_broken_donated_tracker(PreserveDonatedOnCollapse::kDisabled);
  EXPECT_TRUE(d1.pt->unbroken());
  EXPECT_FALSE(d1.pt->donated());
  EXPECT_EQ(GetHugePageTreatmentStats().collapse_succeeded, NHugePages(1));
  EXPECT_EQ(GetHugePageTreatmentStats().collapse_donated_succeeded,
            NHugePages(1));
  expect_backed_hugepages(/*expected_regular=*/NHugePages(2),
                          /*expected_donated=*/NHugePages(0));

  // 2. Toggle to `PreserveDonatedOnCollapse::kEnabled` while `d1` is still
  // live: collapsing `d2` preserves `d2` on `donated_alloc_` while `d1` stays
  // accounted on `regular_alloc_.sparse`.
  PAlloc d2 =
      collapse_broken_donated_tracker(PreserveDonatedOnCollapse::kEnabled);
  EXPECT_TRUE(d2.pt->unbroken());
  EXPECT_TRUE(d2.pt->donated());
  EXPECT_FALSE(d1.pt->donated());
  EXPECT_EQ(GetHugePageTreatmentStats().collapse_succeeded, NHugePages(2));
  EXPECT_EQ(GetHugePageTreatmentStats().collapse_donated_succeeded,
            NHugePages(2));
  expect_backed_hugepages(/*expected_regular=*/NHugePages(2),
                          /*expected_donated=*/NHugePages(1));

  // 3. Toggle back to `PreserveDonatedOnCollapse::kDisabled` while `d1` and
  // `d2` remain live: collapsing `d3` moves `d3` to `regular_alloc_.sparse`,
  // while `d2` remains preserved on `donated_alloc_`.
  PAlloc d3 =
      collapse_broken_donated_tracker(PreserveDonatedOnCollapse::kDisabled);
  EXPECT_TRUE(d3.pt->unbroken());
  EXPECT_FALSE(d3.pt->donated());
  EXPECT_TRUE(d2.pt->donated());
  EXPECT_FALSE(d1.pt->donated());
  EXPECT_EQ(GetHugePageTreatmentStats().collapse_succeeded, NHugePages(3));
  EXPECT_EQ(GetHugePageTreatmentStats().collapse_donated_succeeded,
            NHugePages(3));
  expect_backed_hugepages(/*expected_regular=*/NHugePages(3),
                          /*expected_donated=*/NHugePages(1));

  // Freeing `d1` and `d3` removes them from `regular_alloc_.sparse`, leaving
  // `regular` on `regular_alloc_.sparse` and `d2` on `donated_alloc_`.
  EXPECT_TRUE(Delete(d1));
  EXPECT_TRUE(Delete(d3));
  expect_backed_hugepages(/*expected_regular=*/NHugePages(1),
                          /*expected_donated=*/NHugePages(1));

  PAlloc small = Allocate(Length(1), /*donated=*/false);
  EXPECT_EQ(small.pt, regular.pt);
  EXPECT_TRUE(d2.pt->donated());

  EXPECT_TRUE(Delete(d2));
  Delete(small);
  EXPECT_TRUE(Delete(regular));
}

TEST_F(FillerTest, MinFreePagesToBreakHugepage) {
  if (kPagesPerHugePage < Length(32)) {
    GTEST_SKIP() << "Requires at least 32 pages per hugepage.";
  }
  randomize_density_ = false;
  constexpr SpanAllocInfo kDenseInfo = {
      .objects_per_span = 1,
      .density = AccessDensityPrediction::kDense,
  };
  constexpr SpanAllocInfo kSparseInfo = {
      .objects_per_span = 1,
      .density = AccessDensityPrediction::kSparse,
  };
  constexpr MinFreePagesToBreak kAsymmetricFloors = {
      .dense = Length(16),
      .sparse = Length(8),
  };

  // Tracker 1: dense regular hugepage that will have 12 free pages (< 16 dense
  // floor, >= 8 sparse floor). Keep dense_free allocated while populating
  // Trackers 2 and 3 so Tracker 1 stays 100% full during setup.
  std::vector<PAlloc> dense_keep = AllocateVectorWithSpanAllocInfo(
      kPagesPerHugePage - Length(12), kDenseInfo);
  std::vector<PAlloc> dense_free =
      AllocateVectorWithSpanAllocInfo(Length(12), kDenseInfo);
  ASSERT_EQ(dense_keep.front().pt, dense_free.back().pt);
  ASSERT_TRUE(dense_keep.front().pt->HasDenseSpans());
  ASSERT_EQ(dense_keep.front().pt->free_pages(), Length(0));

  // Tracker 2: unbroken donated hugepage with 7 free pages (< 8 sparse floor).
  PAlloc p2_donated = Allocate(kPagesPerHugePage - Length(7), /*donated=*/true);
  ASSERT_EQ(p2_donated.pt->free_pages(), Length(7));
  ASSERT_TRUE(p2_donated.pt->unbroken());

  // Tracker 3: sparse regular hugepage that will have 10 free pages (>= 8
  // sparse floor, < 16 dense floor).
  std::vector<PAlloc> sparse_keep1 = AllocateVectorWithSpanAllocInfo(
      kPagesPerHugePage - Length(12), kSparseInfo);
  std::vector<PAlloc> sparse_keep2 =
      AllocateVectorWithSpanAllocInfo(Length(2), kSparseInfo);
  std::vector<PAlloc> sparse_free =
      AllocateVectorWithSpanAllocInfo(Length(10), kSparseInfo);
  ASSERT_EQ(sparse_keep1.front().pt, sparse_keep2.front().pt);
  ASSERT_EQ(sparse_keep1.front().pt, sparse_free.front().pt);
  ASSERT_FALSE(sparse_keep1.front().pt->HasDenseSpans());
  ASSERT_EQ(sparse_keep1.front().pt->free_pages(), Length(0));

  // Free 12 pages on dense Tracker 1 (< 16) and 10 pages on sparse Tracker 3
  // (>= 8). Even though CompareForSubrelease ranks Tracker 1 (12 free pages)
  // ahead of Tracker 3 (10 free pages), the asymmetric floors skip Tracker 1
  // and Tracker 2 (7 < 8) and break only Tracker 3.
  EXPECT_FALSE(DeleteVector(dense_free));
  EXPECT_FALSE(DeleteVector(sparse_free));
  ASSERT_EQ(dense_keep.front().pt->free_pages(), Length(12));
  ASSERT_EQ(sparse_keep1.front().pt->free_pages(), Length(10));

  EXPECT_EQ(
      ReleasePages(Length(32), SkipSubreleaseIntervals{}, kAsymmetricFloors),
      Length(10));
  EXPECT_TRUE(dense_keep.front().pt->unbroken());
  EXPECT_TRUE(p2_donated.pt->unbroken());
  EXPECT_FALSE(sparse_keep1.front().pt->unbroken());
  EXPECT_EQ(filler_.unmapped_pages(), Length(10));
  EXPECT_EQ(filler_.subrelease_stats().num_hugepages_broken, NHugePages(1));

  // Freeing 2 more pages on already-broken sparse Tracker 3 (< 8) still allows
  // Pass 1 partial-alloc subrelease to unmap those 2 pages.
  EXPECT_FALSE(DeleteVector(sparse_keep2));
  ASSERT_EQ(sparse_keep1.front().pt->free_pages() -
                sparse_keep1.front().pt->released_pages(),
            Length(2));
  EXPECT_EQ(ReleasePartialPages(Length(2), SkipSubreleaseIntervals{},
                                kAsymmetricFloors),
            Length(2));
  EXPECT_EQ(sparse_keep1.front().pt->released_pages(), Length(12));

  // Lowering the dense floor dynamically at runtime to 8 pages (while raising
  // the sparse floor to 16) allows live dense Tracker 1 (12 >= 8) to break,
  // while donated Tracker 2 (7 < 16) remains unbroken.
  constexpr MinFreePagesToBreak kSwappedFloors = {
      .dense = Length(8),
      .sparse = Length(16),
  };
  EXPECT_EQ(ReleasePages(Length(16), SkipSubreleaseIntervals{}, kSwappedFloors),
            Length(12));
  EXPECT_FALSE(dense_keep.front().pt->unbroken());
  EXPECT_TRUE(p2_donated.pt->unbroken());
  EXPECT_EQ(filler_.subrelease_stats().num_hugepages_broken, NHugePages(1));

  // Hard-limit release (hit_limit = true) bypasses both floors and breaks
  // donated Tracker 2 to satisfy the limit.
  EXPECT_EQ(HardReleasePages(Length(7), kSwappedFloors), Length(7));
  EXPECT_FALSE(p2_donated.pt->unbroken());
  EXPECT_EQ(filler_.subrelease_stats().num_hugepages_broken, NHugePages(2));
  EXPECT_EQ(filler_.subrelease_stats().total_hugepages_broken_due_to_limit,
            NHugePages(1));

  EXPECT_TRUE(DeleteVector(sparse_keep1));
  EXPECT_TRUE(Delete(p2_donated));
  EXPECT_TRUE(DeleteVector(dense_keep));
}

TEST_F(FillerTest, MaxFreePagesToCollapseDense) {
  randomize_density_ = false;
  collapse_released_ = CollapseReleasedHugePages::kEnabled;
  constexpr SpanAllocInfo kDenseInfo = {
      .objects_per_span = 1,
      .density = AccessDensityPrediction::kDense,
  };

  std::vector<PAlloc> keep = AllocateVectorWithSpanAllocInfo(
      kPagesPerHugePage - Length(4), kDenseInfo);
  PageTracker* pt = keep.front().pt;
  ASSERT_TRUE(pt->HasDenseSpans());
  ASSERT_EQ(pt->free_pages(), Length(4));
  ASSERT_EQ(ReleasePages(Length(4)), Length(4));
  ASSERT_TRUE(pt->released());
  ASSERT_EQ(pt->released_pages(), Length(4));

  FakePageFlags pageflags;
  FakeResidency residency;
  MarkNonHugePageBackedInResidency(*pt, pageflags, residency,
                                   /*unbacked_bits=*/0);
  void* addr = pt->location().start_addr();

  // Dense ceiling 3 (< 4 free pages) skips released tracker even when sparse is
  // unlimited.
  max_free_pages_to_collapse_ = {.dense = Length(3),
                                 .sparse = kPagesPerHugePage};
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  EXPECT_FALSE(collapse_.TriedCollapse(addr));
  EXPECT_EQ(GetHugePageTreatmentStats().collapse_attempted, NHugePages(0));
  EXPECT_TRUE(GetResidencyState(pt).collapse_skipped);

  // Raising dense ceiling to 4 (== free pages) collapses even with sparse == 0.
  FakeClock::Advance(kRecordInterval + absl::Minutes(1));
  max_free_pages_to_collapse_ = {.dense = Length(4), .sparse = Length(0)};
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  EXPECT_TRUE(collapse_.TriedCollapse(addr));
  EXPECT_EQ(GetHugePageTreatmentStats().collapse_succeeded, NHugePages(1));
  EXPECT_FALSE(GetResidencyState(pt).collapse_skipped);
  EXPECT_FALSE(pt->released());

  EXPECT_TRUE(DeleteVector(keep));
}

TEST_F(FillerTest, MaxFreePagesToCollapseSparse) {
  randomize_density_ = false;
  collapse_released_ = CollapseReleasedHugePages::kEnabled;
  constexpr SpanAllocInfo kSparseInfo = {
      .objects_per_span = 1,
      .density = AccessDensityPrediction::kSparse,
  };

  PAlloc keep =
      AllocateWithSpanAllocInfo(kPagesPerHugePage - Length(4), kSparseInfo);
  PageTracker* pt = keep.pt;
  ASSERT_FALSE(pt->HasDenseSpans());
  ASSERT_EQ(pt->free_pages(), Length(4));
  ASSERT_EQ(ReleasePages(Length(4)), Length(4));
  ASSERT_TRUE(pt->released());
  ASSERT_EQ(pt->released_pages(), Length(4));

  FakePageFlags pageflags;
  FakeResidency residency;
  MarkNonHugePageBackedInResidency(*pt, pageflags, residency,
                                   /*unbacked_bits=*/0);
  void* addr = pt->location().start_addr();

  // Sparse ceiling 3 (< 4 free pages) skips released tracker even when dense is
  // unlimited.
  max_free_pages_to_collapse_ = {.dense = kPagesPerHugePage,
                                 .sparse = Length(3)};
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  EXPECT_FALSE(collapse_.TriedCollapse(addr));
  EXPECT_EQ(GetHugePageTreatmentStats().collapse_attempted, NHugePages(0));
  EXPECT_TRUE(GetResidencyState(pt).collapse_skipped);

  // Raising sparse ceiling to 4 (== free pages) collapses even with dense == 0.
  FakeClock::Advance(kRecordInterval + absl::Minutes(1));
  max_free_pages_to_collapse_ = {.dense = Length(0), .sparse = Length(4)};
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  EXPECT_TRUE(collapse_.TriedCollapse(addr));
  EXPECT_EQ(GetHugePageTreatmentStats().collapse_succeeded, NHugePages(1));
  EXPECT_FALSE(GetResidencyState(pt).collapse_skipped);
  EXPECT_FALSE(pt->released());

  EXPECT_TRUE(Delete(keep));
}

TEST_F(FillerTest, MaxFreePagesToCollapseReleasedPartialCountsAllFreePages) {
  randomize_density_ = false;
  collapse_released_ = CollapseReleasedHugePages::kEnabled;
  constexpr SpanAllocInfo kSparseInfo = {
      .objects_per_span = 1,
      .density = AccessDensityPrediction::kSparse,
  };

  // Release 2 pages, then free 2 more backed pages so the tracker has
  // released_pages() == 2 and free_pages() == 4.
  PAlloc keep =
      AllocateWithSpanAllocInfo(kPagesPerHugePage - Length(4), kSparseInfo);
  PAlloc backed_free = AllocateWithSpanAllocInfo(Length(2), kSparseInfo);
  PageTracker* pt = keep.pt;
  ASSERT_EQ(backed_free.pt, pt);
  ASSERT_EQ(ReleasePages(Length(2)), Length(2));
  EXPECT_FALSE(Delete(backed_free));
  ASSERT_TRUE(pt->released());
  ASSERT_EQ(pt->released_pages(), Length(2));
  ASSERT_EQ(pt->free_pages(), Length(4));

  FakePageFlags pageflags;
  FakeResidency residency;
  MarkNonHugePageBackedInResidency(*pt, pageflags, residency,
                                   /*unbacked_bits=*/0);
  void* addr = pt->location().start_addr();

  // Ceiling 3 (>= released_pages 2, < free_pages 4) skips because total free
  // pages exceed the limit.
  max_free_pages_to_collapse_ = {.dense = kPagesPerHugePage,
                                 .sparse = Length(3)};
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  EXPECT_FALSE(collapse_.TriedCollapse(addr));
  EXPECT_EQ(GetHugePageTreatmentStats().collapse_attempted, NHugePages(0));
  EXPECT_TRUE(GetResidencyState(pt).collapse_skipped);

  // Raising ceiling to 4 (== free_pages) collapses.
  FakeClock::Advance(kRecordInterval + absl::Minutes(1));
  max_free_pages_to_collapse_ = {.dense = Length(0), .sparse = Length(4)};
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  EXPECT_TRUE(collapse_.TriedCollapse(addr));
  EXPECT_EQ(GetHugePageTreatmentStats().collapse_succeeded, NHugePages(1));
  EXPECT_FALSE(GetResidencyState(pt).collapse_skipped);

  EXPECT_TRUE(Delete(keep));
}

TEST_F(FillerTest, MaxFreePagesToCollapseIgnoresUnreleasedTrackers) {
  randomize_density_ = false;
  collapse_released_ = CollapseReleasedHugePages::kEnabled;
  constexpr SpanAllocInfo kDenseInfo = {
      .objects_per_span = 1,
      .density = AccessDensityPrediction::kDense,
  };
  constexpr SpanAllocInfo kSparseInfo = {
      .objects_per_span = 1,
      .density = AccessDensityPrediction::kSparse,
  };

  std::vector<PAlloc> dense_keep = AllocateVectorWithSpanAllocInfo(
      kPagesPerHugePage - Length(4), kDenseInfo);
  PAlloc sparse_keep =
      AllocateWithSpanAllocInfo(kPagesPerHugePage - Length(4), kSparseInfo);
  PageTracker* pt_dense = dense_keep.front().pt;
  PageTracker* pt_sparse = sparse_keep.pt;
  ASSERT_FALSE(pt_dense->released());
  ASSERT_FALSE(pt_sparse->released());
  ASSERT_EQ(pt_dense->free_pages(), Length(4));
  ASSERT_EQ(pt_sparse->free_pages(), Length(4));

  FakePageFlags pageflags;
  FakeResidency residency;
  MarkNonHugePageBackedInResidency(*pt_dense, pageflags, residency,
                                   /*unbacked_bits=*/0);
  MarkNonHugePageBackedInResidency(*pt_sparse, pageflags, residency,
                                   /*unbacked_bits=*/0);

  // Even with zero ceilings, unreleased dense and sparse trackers collapse.
  max_free_pages_to_collapse_ = {.dense = Length(0), .sparse = Length(0)};
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  EXPECT_TRUE(collapse_.TriedCollapse(pt_dense->location().start_addr()));
  EXPECT_TRUE(collapse_.TriedCollapse(pt_sparse->location().start_addr()));
  EXPECT_EQ(GetHugePageTreatmentStats().collapse_succeeded, NHugePages(2));
  EXPECT_FALSE(GetResidencyState(pt_dense).collapse_skipped);
  EXPECT_FALSE(GetResidencyState(pt_sparse).collapse_skipped);

  EXPECT_TRUE(Delete(sparse_keep));
  EXPECT_TRUE(DeleteVector(dense_keep));
}

TEST_F(FillerTest, MaxFreePagesToCollapseZeroLimit) {
  randomize_density_ = false;
  collapse_released_ = CollapseReleasedHugePages::kEnabled;
  constexpr SpanAllocInfo kSparseInfo = {
      .objects_per_span = 1,
      .density = AccessDensityPrediction::kSparse,
  };

  PAlloc released_one =
      AllocateWithSpanAllocInfo(kPagesPerHugePage - Length(1), kSparseInfo);
  ASSERT_EQ(released_one.pt->free_pages(), Length(1));
  ASSERT_EQ(ReleasePages(Length(1)), Length(1));
  ASSERT_TRUE(released_one.pt->released());

  PAlloc unreleased_one =
      AllocateWithSpanAllocInfo(kPagesPerHugePage - Length(1), kSparseInfo);
  ASSERT_NE(released_one.pt, unreleased_one.pt);
  ASSERT_EQ(unreleased_one.pt->free_pages(), Length(1));
  ASSERT_FALSE(unreleased_one.pt->released());

  FakePageFlags pageflags;
  FakeResidency residency;
  MarkNonHugePageBackedInResidency(*released_one.pt, pageflags, residency,
                                   /*unbacked_bits=*/0);
  MarkNonHugePageBackedInResidency(*unreleased_one.pt, pageflags, residency,
                                   /*unbacked_bits=*/0);

  // Zero limit skips all released trackers (since released() implies >= 1 free
  // page), while unreleased trackers still collapse.
  max_free_pages_to_collapse_ = {.dense = Length(0), .sparse = Length(0)};
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  EXPECT_TRUE(
      collapse_.TriedCollapse(unreleased_one.pt->location().start_addr()));
  EXPECT_FALSE(
      collapse_.TriedCollapse(released_one.pt->location().start_addr()));
  EXPECT_FALSE(GetResidencyState(unreleased_one.pt).collapse_skipped);
  EXPECT_TRUE(GetResidencyState(released_one.pt).collapse_skipped);

  EXPECT_TRUE(Delete(unreleased_one));
  EXPECT_TRUE(Delete(released_one));
}

TEST_F(FillerTest, MaxFreePagesToCollapseIndependentOfUnfilteredCollapse) {
  randomize_density_ = false;
  collapse_released_ = CollapseReleasedHugePages::kEnabled;
  constexpr SpanAllocInfo kSparseInfo = {
      .objects_per_span = 1,
      .density = AccessDensityPrediction::kSparse,
  };

  PAlloc keep =
      AllocateWithSpanAllocInfo(kPagesPerHugePage - Length(4), kSparseInfo);
  PageTracker* pt = keep.pt;
  ASSERT_EQ(pt->free_pages(), Length(4));
  ASSERT_EQ(ReleasePages(Length(4)), Length(4));
  ASSERT_TRUE(pt->released());

  FakePageFlags pageflags;
  FakeResidency residency;
  MarkNonHugePageBackedInResidency(*pt, pageflags, residency,
                                   /*unbacked_bits=*/128);
  void* addr = pt->location().start_addr();

  // Ceiling 3 (< 4 free pages) still skips released tracker when unfiltered
  // collapse is enabled.
  max_free_pages_to_collapse_ = {.dense = Length(3), .sparse = Length(3)};
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kEnabled, &pageflags,
                        &residency);
  EXPECT_FALSE(collapse_.TriedCollapse(addr));
  EXPECT_EQ(GetHugePageTreatmentStats().collapse_attempted, NHugePages(0));

  // Raising ceiling to 4 allows unfiltered collapse to proceed despite >= 64
  // unbacked pages.
  FakeClock::Advance(kRecordInterval + absl::Minutes(1));
  max_free_pages_to_collapse_ = {.dense = Length(4), .sparse = Length(4)};
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kEnabled, &pageflags,
                        &residency);
  EXPECT_TRUE(collapse_.TriedCollapse(addr));
  EXPECT_EQ(GetHugePageTreatmentStats().collapse_succeeded, NHugePages(1));

  EXPECT_TRUE(Delete(keep));
}

TEST_F(FillerTest, ConcurrentPutExceedsMaxFreePagesBeforeCollapse) {
  randomize_density_ = false;
  collapse_released_ = CollapseReleasedHugePages::kEnabled;
  constexpr SpanAllocInfo kSparseInfo = {
      .objects_per_span = 1,
      .density = AccessDensityPrediction::kSparse,
  };

  // Start with 4 released free pages and ceiling == 4 so FinishSelection()
  // permits collapse, then free 1 more page while pageheap_lock is dropped
  // during Observe() so free_pages() reaches 5 > 4 before Collapse() re-checks
  // under pageheap_lock.
  PAlloc keep =
      AllocateWithSpanAllocInfo(kPagesPerHugePage - Length(5), kSparseInfo);
  PAlloc race_span = AllocateWithSpanAllocInfo(Length(1), kSparseInfo);
  PageTracker* pt = keep.pt;
  ASSERT_EQ(race_span.pt, pt);
  ASSERT_EQ(pt->free_pages(), Length(4));
  ASSERT_EQ(ReleasePages(Length(4)), Length(4));
  ASSERT_TRUE(pt->released());

  FakePageFlags pageflags;
  FakeResidency residency;
  MarkNonHugePageBackedInResidency(*pt, pageflags, residency,
                                   /*unbacked_bits=*/0);
  void* addr = pt->location().start_addr();

  int hook_calls = 0;
  pageflags.unlocked_hook_ = [&](const void* observed_addr) {
    ++hook_calls;
    EXPECT_EQ(observed_addr, addr);
    EXPECT_FALSE(DeleteRaw(race_span));
    EXPECT_EQ(pt->free_pages(), Length(5));
  };

  max_free_pages_to_collapse_ = {.dense = Length(4), .sparse = Length(4)};
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  pageflags.unlocked_hook_ = nullptr;

  EXPECT_EQ(hook_calls, 1);
  EXPECT_FALSE(collapse_.TriedCollapse(addr));
  EXPECT_EQ(GetHugePageTreatmentStats().collapse_attempted, NHugePages(1));
  EXPECT_EQ(GetHugePageTreatmentStats().collapse_succeeded, NHugePages(0));
  EXPECT_FALSE(GetResidencyState(pt).maybe_hugepage_backed);

  EXPECT_TRUE(Delete(keep));
}

TEST_F(FillerTest, ConcurrentReleaseExceedsMaxFreePagesBeforeCollapse) {
  randomize_density_ = false;
  collapse_released_ = CollapseReleasedHugePages::kEnabled;
  constexpr SpanAllocInfo kSparseInfo = {
      .objects_per_span = 1,
      .density = AccessDensityPrediction::kSparse,
  };

  // Start unreleased with 4 free pages and ceiling == 3 so FinishSelection()
  // does not skip, then subrelease the 4 free pages while pageheap_lock is
  // dropped during Observe() so pt->released() becomes true with
  // free_pages() == 4 > 3 before Collapse() re-checks under pageheap_lock.
  PAlloc keep =
      AllocateWithSpanAllocInfo(kPagesPerHugePage - Length(4), kSparseInfo);
  PageTracker* pt = keep.pt;
  ASSERT_FALSE(pt->released());
  ASSERT_EQ(pt->free_pages(), Length(4));

  FakePageFlags pageflags;
  FakeResidency residency;
  MarkNonHugePageBackedInResidency(*pt, pageflags, residency,
                                   /*unbacked_bits=*/0);
  void* addr = pt->location().start_addr();

  int hook_calls = 0;
  pageflags.unlocked_hook_ = [&](const void* observed_addr) {
    ++hook_calls;
    EXPECT_EQ(observed_addr, addr);
    EXPECT_EQ(ReleasePages(Length(4)), Length(4));
    EXPECT_TRUE(pt->released());
  };

  max_free_pages_to_collapse_ = {.dense = Length(3), .sparse = Length(3)};
  TreatHugepageTrackers(EnableCollapse::kEnabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  pageflags.unlocked_hook_ = nullptr;

  EXPECT_EQ(hook_calls, 1);
  EXPECT_FALSE(collapse_.TriedCollapse(addr));
  EXPECT_EQ(GetHugePageTreatmentStats().collapse_attempted, NHugePages(1));
  EXPECT_EQ(GetHugePageTreatmentStats().collapse_succeeded, NHugePages(0));
  EXPECT_FALSE(GetResidencyState(pt).maybe_hugepage_backed);

  EXPECT_TRUE(Delete(keep));
}

TEST_F(FillerTest, PutLastSpanDuringCollapseUnbacksCollapsedHugepage) {
  randomize_density_ = false;
  collapse_released_ = CollapseReleasedHugePages::kEnabled;
  const SpanAllocInfo kSparseInfo = {1, AccessDensityPrediction::kSparse};

  for (bool collapse_succeeds : {true, false}) {
    collapse_.SetSuccess(collapse_succeeds);
    // Allocate two spans on one hugepage and subrelease the rest so the tracker
    // is partially released.
    PAlloc a0 = AllocateWithSpanAllocInfo(Length(1), kSparseInfo);
    PAlloc a1 = AllocateWithSpanAllocInfo(Length(1), kSparseInfo);
    ASSERT_EQ(a0.pt, a1.pt);
    PageTracker* pt = a0.pt;
    EXPECT_EQ(ReleasePages(kPagesPerHugePage - Length(2)),
              kPagesPerHugePage - Length(2));
    ASSERT_TRUE(pt->released());
    ASSERT_FALSE(pt->unbroken());
    ASSERT_EQ(filler_.unmapped_pages(), kPagesPerHugePage - Length(2));

    // Free one span and mark the hugepage eligible for collapse.
    DeleteRaw(a0);

    FakePageFlags pageflags;
    FakeResidency residency;
    pageflags.MarkHugePageBacked(pt->location().start_addr(),
                                 /*is_hugepage_backed=*/false);
    residency.SetUnbackedAndSwappedBitmaps(pt->location().start_addr(), {}, {});
    pageflags.SetStaleBitmap(pt->location().start_addr(), {});

    int unback_calls = 0;
    blocking_unback_without_lock_.unlocked_hook_ = [&](Range r) {
      ++unback_calls;
    };
    collapse_.unlocked_hook_ = [&](Range r) {
      // Free the last span while Collapse holds BeingCollapsed with
      // pageheap_lock dropped.
      PageTracker* ret;
      {
        PageHeapSpinLockHolder l;
        ret = filler_.Put(a1.pt, Range(a1.p, a1.n), a1.span_alloc_info);
      }
      total_allocated_ -= a1.n;
      // Put parks the pinned tracker and defers unbacking until Collapse ends.
      EXPECT_EQ(ret, nullptr);
      EXPECT_EQ(unback_calls, 0);
    };

    TreatHugepageTrackers(EnableCollapse::kEnabled,
                          EnableUnfilteredCollapse::kDisabled, &pageflags,
                          &residency);
    collapse_.unlocked_hook_ = nullptr;
    blocking_unback_without_lock_.unlocked_hook_ = nullptr;

    // Retiring the tracker clears its prior subreleased-page accounting.
    EXPECT_EQ(filler_.unmapped_pages(), Length(0));
    EXPECT_EQ(filler_.stats().unmapped_bytes, 0);
    if (collapse_succeeds) {
      // Successful collapse re-backed the hugepage; no deferred unback runs and
      // draining the retired tracker adds no newly unbacked pages.
      EXPECT_EQ(unback_calls, 0);
      EXPECT_FALSE(pt->released());
      EXPECT_TRUE(pt->unbroken());
      EXPECT_EQ(DrainFreedTrackers(), 1);
      EXPECT_EQ(ReleasePages(Length(2)), Length(0));
    } else {
      // Failed collapse runs the deferred unback for the remaining 2 pages.
      EXPECT_EQ(unback_calls, 1);
      EXPECT_TRUE(pt->released());
      EXPECT_FALSE(pt->unbroken());
      EXPECT_EQ(DrainFreedTrackers(), 1);
      EXPECT_EQ(ReleasePages(Length(2)), Length(2));
    }
  }
}

TEST_F(FillerTest, SampledDonatedTrackerReceivesAnonVmaName) {
  randomize_density_ = false;
  FakePageFlags pageflags;
  FakeResidency residency;

  PAlloc donated = Allocate(Length(1), /*donated=*/true);
  ASSERT_TRUE(donated.pt->donated());
  donated.pt->SetTagState({.sampled_for_tagging = true});
  pageflags.MarkHugePageBacked(donated.pt->location().start_addr(),
                               /*is_hugepage_backed=*/true);

  const std::string expected_name = absl::StrFormat(
      "tcmalloc_region_NORMAL_pg_%zu_lfr_%zu_na_0_no_1_d_0_r_0_a_1", kPageSize,
      RoundDown((kPagesPerHugePage - Length(1)).raw_num(), /*align=*/16));
  set_anon_vma_name_.SetExpectedName(expected_name);

  FakeClock::Advance(absl::Minutes(10));
  TreatHugepageTrackers(EnableCollapse::kDisabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  EXPECT_EQ(set_anon_vma_name_.TimesCalled(), 1);
  EXPECT_TRUE(set_anon_vma_name_.LastCallNamed());

  set_anon_vma_name_.SetExpectedName("tcmalloc_region_NORMAL");
  Delete(donated);
  EXPECT_EQ(set_anon_vma_name_.TimesCalled(), 2);
}

TEST_F(FillerTest, SampledOrColdMemorySkipsIsHugepageBacked) {
  const SpanAllocInfo kSparse = {.objects_per_span = 1,
                                 .density = AccessDensityPrediction::kSparse};
  FakePageFlags pageflags;
  FakeResidency residency;

  int pageflags_hp_checks = 0;
  int residency_scans = 0;
  pageflags.unlocked_hook_ = [&](const void*) { ++pageflags_hp_checks; };
  residency.unlocked_hook_ = [&](const void*) { ++residency_scans; };

  for (MemoryTag tag :
       {MemoryTag::kSampledOrCold, MemoryTag::kSampledOrColdP1}) {
    HugePageFiller<PageTracker> cold_filler(
        Clock{.now = FakeClock::now, .freq = FakeClock::freq}, tag,
        blocking_unback_without_lock_, collapse_, set_anon_vma_name_,
        SubreleaseUnbackedMode::kDisabled);

    PageTracker pt(GetBacking(), /*was_donated=*/false, FakeClock::now());
    PageId p;
    {
      PageHeapSpinLockHolder l;
      p = pt.Get(Length(1), kSparse, PreferBackedPages::kDisabled).page;
      cold_filler.Contribute(&pt, /*donated=*/false, kSparse);
    }

    pageflags.MarkHugePageBacked(pt.location().start_addr(),
                                 /*is_hugepage_backed=*/false);
    residency.SetUnbackedAndSwappedBitmaps(pt.location().start_addr(), {}, {});
    pageflags.SetStaleBitmap(pt.location().start_addr(), {});

    pageheap_lock.lock();
    cold_filler.TreatHugepageTrackers(
        EnableCollapse::kDisabled, EnableUnfilteredCollapse::kDisabled,
        PreserveDonatedOnCollapse::kDisabled,
        CollapseReleasedHugePages::kEnabled, ReobserveHugepageBacked::kDisabled,
        MaxFreePagesToCollapse{}, &pageflags, &residency);
    pageheap_lock.unlock();

    PageTracker* ret = nullptr;
    {
      PageHeapSpinLockHolder l;
      ret = cold_filler.Put(&pt, Range(p, Length(1)), kSparse);
    }
    EXPECT_EQ(ret, &pt);
  }

  EXPECT_EQ(pageflags_hp_checks, 0);
  EXPECT_EQ(residency_scans, 2);

  // Normal partition still queries IsHugepageBacked.
  PAlloc normal_alloc = AllocateWithSpanAllocInfo(Length(1), kSparse);
  pageflags.MarkHugePageBacked(normal_alloc.pt->location().start_addr(),
                               /*is_hugepage_backed=*/false);
  residency.SetUnbackedAndSwappedBitmaps(
      normal_alloc.pt->location().start_addr(), {}, {});
  pageflags.SetStaleBitmap(normal_alloc.pt->location().start_addr(), {});

  TreatHugepageTrackers(EnableCollapse::kDisabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  EXPECT_EQ(pageflags_hp_checks, 1);
  EXPECT_EQ(residency_scans, 3);

  pageflags.unlocked_hook_ = nullptr;
  residency.unlocked_hook_ = nullptr;
  Delete(normal_alloc);
}

TEST_F(FillerTest, SetAnonVmaNameResetDropsPageHeapLock) {
  randomize_density_ = false;
  SpanAllocInfo info = {1, AccessDensityPrediction::kSparse};
  FakePageFlags pageflags;
  FakeResidency residency;

  int resets_unlocked = 0;
  set_anon_vma_name_.SetIgnoreName(true);
  set_anon_vma_name_.unlocked_hook_ = [&](Range r,
                                          std::optional<absl::string_view> n) {
    // Acquire and immediately release pageheap_lock to verify this thread
    // dropped it (unlike !pageheap_lock.IsHeld(), which can race with
    // background threads) without holding it across the rest of the hook.
    {
      PageHeapSpinLockHolder l;
    }
    if (!n.has_value()) {
      ++resets_unlocked;
    }
  };

  // Case 1: Direct retirement in HandleFullyFreedTracker.
  PAlloc direct = AllocateWithSpanAllocInfo(Length(1), info);
  direct.pt->SetTagState({.sampled_for_tagging = true});
  pageflags.MarkHugePageBacked(direct.p.start_addr(),
                               /*is_hugepage_backed=*/true);
  FakeClock::Advance(absl::Minutes(6));
  TreatHugepageTrackers(EnableCollapse::kDisabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  Delete(direct);
  EXPECT_EQ(resets_unlocked, 1);

  // Case 2: Parked retirement drained via FetchFullyFreedTracker.
  PAlloc parked = AllocateWithSpanAllocInfo(Length(1), info);
  parked.pt->SetTagState({.sampled_for_tagging = true});
  pageflags.MarkHugePageBacked(parked.p.start_addr(),
                               /*is_hugepage_backed=*/true);
  FakeClock::Advance(absl::Minutes(6));
  TreatHugepageTrackers(EnableCollapse::kDisabled,
                        EnableUnfilteredCollapse::kDisabled, &pageflags,
                        &residency);
  parked.pt->SetDontFreeTracker(HugePageTreatmentType::kCollapse);
  EXPECT_FALSE(DeleteRaw(parked));
  EXPECT_EQ(resets_unlocked, 1);
  parked.pt->ClearDontFreeTracker(HugePageTreatmentType::kCollapse);
  EXPECT_EQ(DrainFreedTrackers(), 1);
  EXPECT_EQ(resets_unlocked, 2);

  set_anon_vma_name_.unlocked_hook_ = nullptr;
}

TEST_F(FillerTest, PreferReleasedOverDonated) {
  if (kPagesPerHugePage < Length(8)) {
    GTEST_SKIP() << "Requires at least 8 pages per hugepage.";
  }
  randomize_density_ = false;
  const SpanAllocInfo sparse_info = {
      .objects_per_span = 1,
      .density = AccessDensityPrediction::kSparse,
  };
  const SpanAllocInfo dense_info = {
      .objects_per_span = 1,
      .density = AccessDensityPrediction::kDense,
  };

  // Fill two regular hugepages completely so neither is on regular_alloc_.
  PAlloc partial_keep =
      AllocateWithSpanAllocInfo(kPagesPerHugePage - Length(5), sparse_info);
  PAlloc partial_unbacked = AllocateWithSpanAllocInfo(Length(1), sparse_info);
  PAlloc partial_sep = AllocateWithSpanAllocInfo(Length(1), sparse_info);
  PAlloc partial_backed = AllocateWithSpanAllocInfo(Length(3), sparse_info);
  ASSERT_EQ(partial_keep.pt, partial_unbacked.pt);
  ASSERT_EQ(partial_keep.pt, partial_sep.pt);
  ASSERT_EQ(partial_keep.pt, partial_backed.pt);

  PAlloc released_keep =
      AllocateWithSpanAllocInfo(kPagesPerHugePage - Length(3), sparse_info);
  PAlloc released_unbacked = AllocateWithSpanAllocInfo(Length(3), sparse_info);
  ASSERT_NE(released_keep.pt, partial_keep.pt);
  ASSERT_EQ(released_keep.pt, released_unbacked.pt);

  // Subrelease both holes, then free `partial_backed` so `partial_keep.pt`
  // sits on regular_alloc_partial_released_ (longest_free = 3) and
  // `released_keep.pt` sits on regular_alloc_released_ (longest_free = 3).
  DeleteRaw(partial_unbacked);
  DeleteRaw(released_unbacked);
  ASSERT_EQ(HardReleasePages(Length(4)), Length(4));
  DeleteRaw(partial_backed);

  // Add a freshly donated hugepage with 3 free backed pages on donated_alloc_.
  PAlloc donated1 = AllocateWithSpanAllocInfo(kPagesPerHugePage - Length(3),
                                              sparse_info, /*donated=*/true);
  ASSERT_TRUE(donated1.pt->donated());

  // With PreferReleasedOverDonated::kEnabled:
  // 1) Picks regular_alloc_partial_released_ first.
  PAlloc res1 = TryGetRaw(Length(2), sparse_info, PreferBackedPages::kDisabled,
                          PreferReleasedOverDonated::kEnabled);
  ASSERT_EQ(res1.pt, partial_keep.pt);
  EXPECT_TRUE(donated1.pt->donated());

  // 2) Picks regular_alloc_released_ next (partial now has longest_free == 1).
  PAlloc res2 = TryGetRaw(Length(2), sparse_info, PreferBackedPages::kDisabled,
                          PreferReleasedOverDonated::kEnabled);
  ASSERT_EQ(res2.pt, released_keep.pt);
  EXPECT_TRUE(res2.from_released);
  EXPECT_TRUE(donated1.pt->donated());

  // 3) Dense allocations never fall back to donated_alloc_.
  PAlloc dense_miss =
      TryGetRaw(Length(1), dense_info, PreferBackedPages::kDisabled,
                PreferReleasedOverDonated::kEnabled);
  EXPECT_EQ(dense_miss.pt, nullptr);
  EXPECT_TRUE(donated1.pt->donated());

  // 4) Once neither released list can satisfy Length(2), falls back to
  //    donated_alloc_.
  PAlloc res3 = TryGetRaw(Length(2), sparse_info, PreferBackedPages::kDisabled,
                          PreferReleasedOverDonated::kEnabled);
  ASSERT_EQ(res3.pt, donated1.pt);
  EXPECT_FALSE(res3.from_released);
  EXPECT_FALSE(donated1.pt->donated());

  // Free res1 so `partial_keep.pt` returns to regular_alloc_partial_released_
  // with longest_free >= 2, and contribute a second donated hugepage.
  DeleteRaw(res1);
  PAlloc donated2 = AllocateWithSpanAllocInfo(kPagesPerHugePage - Length(3),
                                              sparse_info, /*donated=*/true);
  ASSERT_TRUE(donated2.pt->donated());

  // Flip to kDisabled mid-test while live trackers remain: donated_alloc_ is
  // once again preferred ahead of regular_alloc_partial_released_.
  PAlloc res4 = TryGetRaw(Length(2), sparse_info, PreferBackedPages::kDisabled,
                          PreferReleasedOverDonated::kDisabled);
  ASSERT_EQ(res4.pt, donated2.pt);
  EXPECT_FALSE(donated2.pt->donated());

  // Flip back to kEnabled mid-test with a third donated hugepage: prefers
  // regular_alloc_partial_released_ and leaves `donated3` untouched.
  PAlloc donated3 = AllocateWithSpanAllocInfo(kPagesPerHugePage - Length(3),
                                              sparse_info, /*donated=*/true);
  ASSERT_TRUE(donated3.pt->donated());
  PAlloc res5 = TryGetRaw(Length(2), sparse_info, PreferBackedPages::kDisabled,
                          PreferReleasedOverDonated::kEnabled);
  ASSERT_EQ(res5.pt, partial_keep.pt);
  EXPECT_TRUE(donated3.pt->donated());

  // Clean up all remaining live allocations.
  DeleteRaw(res5);
  DeleteRaw(res4);
  DeleteRaw(res3);
  DeleteRaw(res2);
  DeleteRaw(donated3);
  DeleteRaw(donated2);
  DeleteRaw(donated1);
  DeleteRaw(released_keep);
  DeleteRaw(partial_sep);
  DeleteRaw(partial_keep);
}

TEST_F(FillerTest, SubreleaseOrderByAllocationTime) {
  randomize_density_ = false;
  constexpr SpanAllocInfo kSparseInfo = {
      .objects_per_span = 1,
      .density = AccessDensityPrediction::kSparse,
  };
  constexpr SpanAllocInfo kDenseInfo = {
      .objects_per_span = 1,
      .density = AccessDensityPrediction::kDense,
  };
  constexpr Length kBand = BytesToLengthCeil(kHugePageSize / 16);

  struct TrackedPage {
    std::vector<PAlloc> keep;
    std::vector<PAlloc> fill;
    PageTracker* pt = nullptr;
    Length free_pages;
  };
  auto make_tracker = [&](Length used, SpanAllocInfo info) {
    FakeClock::Advance(absl::Seconds(100));
    TrackedPage t;
    t.keep = AllocateVectorWithSpanAllocInfo(used, info);
    t.fill = AllocateVectorWithSpanAllocInfo(kPagesPerHugePage - used, info);
    t.pt = t.keep.front().pt;
    t.free_pages = kPagesPerHugePage - used;
    EXPECT_EQ(t.fill.front().pt, t.pt);
    return t;
  };

  // 1. Within the same 128 KiB occupancy band, TryGet refreshes
  //    LastAllocationTime() even when sampled_for_tagging is false, and
  //    flipping order_by_allocation_time_ back and forth alternates between
  //    oldest-first and exact-occupancy/MRU ordering.
  {
    Length b_used = kBand;
    Length c_used = kBand;
    if constexpr (kBand >= Length(4)) {
      b_used = kBand + Length(3);
      c_used = kBand + Length(2);
    }
    TrackedPage a = make_tracker(kBand, kSparseInfo);
    a.pt->SetTagState({.sampled_for_tagging = false, .record_time = 0});
    TrackedPage b = make_tracker(b_used, kSparseInfo);
    TrackedPage c = make_tracker(c_used, kSparseInfo);
    TrackedPage d = make_tracker(kBand, kSparseInfo);

    // Refresh `a` via TryGet so it becomes newer than `b`, `c`, and `d`.
    EXPECT_FALSE(DeleteVector(a.fill));
    FakeClock::Advance(absl::Seconds(100));
    PAlloc a_recent = AllocateWithSpanAllocInfo(Length(1), kSparseInfo);
    ASSERT_EQ(a_recent.pt, a.pt);
    EXPECT_GT(a.pt->LastAllocationTime(), d.pt->LastAllocationTime());
    if constexpr (kBand >= Length(4)) {
      a.keep.push_back(a_recent);
      a.free_pages -= Length(1);
    } else {
      EXPECT_FALSE(Delete(a.keep.front()));
      a.keep[0] = a_recent;
    }

    EXPECT_FALSE(DeleteVector(b.fill));
    EXPECT_FALSE(DeleteVector(c.fill));
    EXPECT_FALSE(DeleteVector(d.fill));

    order_by_allocation_time_ = SubreleaseOrderByAllocationTime::kEnabled;
    EXPECT_EQ(ReleasePages(Length(1)), b.free_pages);
    EXPECT_FALSE(b.pt->unbroken());

    order_by_allocation_time_ = SubreleaseOrderByAllocationTime::kDisabled;
    EXPECT_EQ(ReleasePages(Length(1)), d.free_pages);
    EXPECT_FALSE(d.pt->unbroken());

    order_by_allocation_time_ = SubreleaseOrderByAllocationTime::kEnabled;
    EXPECT_EQ(ReleasePages(Length(1)), c.free_pages);
    EXPECT_FALSE(c.pt->unbroken());
    EXPECT_TRUE(a.pt->unbroken());

    order_by_allocation_time_ = SubreleaseOrderByAllocationTime::kDisabled;
    EXPECT_EQ(ReleasePages(Length(1)), a.free_pages);
    EXPECT_FALSE(a.pt->unbroken());

    const Length remaining_used = (kPagesPerHugePage - a.free_pages) +
                                  (kPagesPerHugePage - b.free_pages) +
                                  (kPagesPerHugePage - c.free_pages) +
                                  (kPagesPerHugePage - d.free_pages);
    EXPECT_TRUE(DeleteVector(a.keep));
    EXPECT_TRUE(DeleteVector(b.keep));
    EXPECT_TRUE(DeleteVector(c.keep));
    EXPECT_TRUE(DeleteVector(d.keep));
    EXPECT_EQ(ReleasePages(remaining_used), remaining_used);
  }

  // 2. Emptier occupancy bands win first; within a band, sparse wins over
  //    dense regardless of single-page differences or age.
  {
    Length lower_band_used = Length(1);
    Length upper_dense_used = Length(2);
    Length upper_sparse_used = Length(2);
    if constexpr (kBand > Length(1)) {
      lower_band_used = kBand - Length(1);
      upper_dense_used = kBand + Length(1);
      upper_sparse_used = kBand + Length(2);
    }

    TrackedPage d1 = make_tracker(upper_dense_used, kDenseInfo);
    TrackedPage s1 = make_tracker(upper_sparse_used, kSparseInfo);
    TrackedPage d0 = make_tracker(lower_band_used, kDenseInfo);
    EXPECT_FALSE(DeleteVector(d1.fill));
    EXPECT_FALSE(DeleteVector(s1.fill));
    EXPECT_FALSE(DeleteVector(d0.fill));

    order_by_allocation_time_ = SubreleaseOrderByAllocationTime::kEnabled;
    EXPECT_EQ(ReleasePages(Length(1)), d0.free_pages);
    EXPECT_FALSE(d0.pt->unbroken());
    EXPECT_EQ(ReleasePages(Length(1)), s1.free_pages);
    EXPECT_FALSE(s1.pt->unbroken());
    EXPECT_TRUE(d1.pt->unbroken());

    EXPECT_TRUE(DeleteVector(d0.keep));
    EXPECT_TRUE(DeleteVector(s1.keep));
    EXPECT_TRUE(DeleteVector(d1.keep));
    EXPECT_EQ(ReleasePages(lower_band_used + upper_sparse_used),
              lower_band_used + upper_sparse_used);
  }
}
}  // namespace
}  // namespace tcmalloc_internal
}  // namespace tcmalloc

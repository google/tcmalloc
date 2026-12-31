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

#ifndef TCMALLOC_HUGE_PAGE_AWARE_ALLOCATOR_H_
#define TCMALLOC_HUGE_PAGE_AWARE_ALLOCATOR_H_

#include <errno.h>
#include <stddef.h>
#include <sys/mman.h>

#include <cstdint>
#include <optional>

#include "absl/base/attributes.h"
#include "absl/base/internal/cycleclock.h"
#include "absl/base/optimization.h"
#include "absl/base/thread_annotations.h"
#include "absl/strings/string_view.h"
#include "absl/time/time.h"
#include "tcmalloc/arena.h"
#include "tcmalloc/central_freelist.h"
#include "tcmalloc/common.h"
#include "tcmalloc/huge_allocator.h"
#include "tcmalloc/huge_cache.h"
#include "tcmalloc/huge_page_filler.h"
#include "tcmalloc/huge_page_options.h"
#include "tcmalloc/huge_page_treatment.h"
#include "tcmalloc/huge_pages.h"
#include "tcmalloc/huge_region.h"
#include "tcmalloc/internal/allocation_guard.h"
#include "tcmalloc/internal/clock.h"
#include "tcmalloc/internal/config.h"
#include "tcmalloc/internal/logging.h"
#include "tcmalloc/internal/metadata_allocator.h"
#include "tcmalloc/internal/packed_ptr.h"
#include "tcmalloc/internal/page_allocation_status.h"
#include "tcmalloc/internal/pageflags.h"
#include "tcmalloc/internal/parameter_accessors.h"
#include "tcmalloc/internal/prefetch.h"
#include "tcmalloc/internal/residency.h"
#include "tcmalloc/internal/system_allocator.h"
#include "tcmalloc/metadata_object_allocator.h"
#include "tcmalloc/page_allocator_interface.h"
#include "tcmalloc/pages.h"
#include "tcmalloc/parameters.h"
#include "tcmalloc/span.h"
#include "tcmalloc/static_forwarder.h"
#include "tcmalloc/stats.h"

GOOGLE_MALLOC_SECTION_BEGIN
namespace tcmalloc {
namespace tcmalloc_internal {

struct HugePageAllocationStatus {
  PageBitmap allocated;
  PageSuballocator suballocator = PageSuballocator::kUnknown;
};

namespace huge_page_allocator_internal {

struct HugePageAwareAllocatorOptions {
  MemoryTag tag;
  HugeRegionUsageOption use_huge_region_more_often =
      Parameters::huge_region_option();
};

// An implementation of the PageAllocator interface that is hugepage-efficient.
// Attempts to pack allocations into full hugepages wherever possible,
// and aggressively returns empty ones to the system.
//
// Some notes: locking discipline here is a bit funny, because
// we want to *not* hold the pageheap lock while backing memory.
//
// We have here a collection of slightly different allocators each
// optimized for slightly different purposes.  This file has two main purposes:
// - pick the right one for a given allocation
// - provide enough data to figure out what we picked last time!

template <typename Forwarder>
class HugePageAwareAllocator final : public PageAllocatorInterface {
 public:
  explicit HugePageAwareAllocator(const HugePageAwareAllocatorOptions& options);
  ~HugePageAwareAllocator() override = default;

  static void operator delete(void*) { __builtin_trap(); }

  // Allocate a run of at least "n" pages.  The actual allocated page count is
  // returned in `AllocationState::r.n` and must be preserved for `Delete`.
  // Returns zero if out of memory.  Caller should not pass "n == 0" -- instead,
  // n should have been rounded up already.
  [[nodiscard]] AllocationState New(Length n, SpanAllocInfo span_alloc_info)
      ABSL_LOCKS_EXCLUDED(pageheap_lock) override;

  // As New, but the returned span is aligned to a <align>-page boundary.
  // <align> must be a power of two.
  [[nodiscard]] AllocationState NewAligned(Length n, Length align,
                                           SpanAllocInfo span_alloc_info)
      ABSL_LOCKS_EXCLUDED(pageheap_lock) override;

  // Returns the number of pages that a request of `n` pages will actually
  // allocate.
  [[nodiscard]] Length AllocatedPages(Length n) const;

  // Delete the span "[p, p+n-1]".
  // REQUIRES: span was returned by earlier call to New() and
  //           has not yet been deleted.
  void Delete(AllocationState s, SpanAllocInfo span_alloc_info)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock) override;

  [[nodiscard]] BackingStats stats() const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock) override;

  void GetSmallSpanStats(SmallSpanStats* result) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock) override;

  void GetLargeSpanStats(LargeSpanStats* result) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock) override;

  // Try to release at least num_pages for reuse by the OS.  Returns
  // the actual number of pages released, which may be less than
  // num_pages if there weren't enough pages to release. The result
  // may also be larger than num_pages since page_heap might decide to
  // release one large range instead of fragmenting it into two
  // smaller released and unreleased ranges.
  [[nodiscard]] Length ReleaseAtLeastNPages(Length num_pages,
                                            PageReleaseReason reason)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock) override;

  [[nodiscard]] Length ReleaseAtLeastNPagesBreakingHugepages(
      Length n, PageReleaseReason reason)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);

  [[nodiscard]] PageReleaseStats GetReleaseStats() const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock) override;

  void TreatHugepageTrackers(EnableCollapse enable_collapse,
                             PageFlagsBase* pageflags, Residency* residency)
      ABSL_LOCKS_EXCLUDED(pageheap_lock) override;

  // Prints stats about the page heap to *out.
  void Print(Printer& out, PageFlagsBase& pageflags)
      ABSL_LOCKS_EXCLUDED(pageheap_lock) override;

  // Print stats to *out, excluding long/likely uninteresting things
  // unless <everything> is true.
  void Print(Printer& out, bool everything, PageFlagsBase& pageflags)
      ABSL_LOCKS_EXCLUDED(pageheap_lock);

  void PrintInPbtxt(PbtxtRegion& region, PageFlagsBase& pageflags)
      ABSL_LOCKS_EXCLUDED(pageheap_lock) override;

  [[nodiscard]] BackingStats FillerStats() const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock) {
    return filler_.stats();
  }

  [[nodiscard]] BackingStats RegionsStats() const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock) {
    return regions_.stats();
  }

  [[nodiscard]] BackingStats CacheStats() const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock) {
    return cache_.stats();
  }

  [[nodiscard]] HugeLength DonatedHugePages() const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock) {
    return donated_huge_pages_;
  }

  [[nodiscard]] HugeLength RegionsFreeBacked() const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock) {
    return regions_.free_backed();
  }

  // Number of pages that have been retained on huge pages by donations that did
  // not reassemble by the time the larger allocation was deallocated.
  [[nodiscard]] Length AbandonedPages() const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock) {
    return abandoned_pages_;
  }

  // Number of live hugepage trackers in the filler that have been reused and
  // whose broken state was preserved.
  [[nodiscard]] HugeLength ReusedBrokenHugePages() const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock) {
    return reused_broken_huge_pages_;
  }

  [[nodiscard]] const HugeCache* cache() const { return &cache_; }

  [[nodiscard]] const HugeRegionSet<HugeRegion>& region() const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock) {
    return regions_;
  };

  // IsValidSizeClass verifies size class parameters from the HPAA perspective.
  [[nodiscard]] static bool IsValidSizeClass(size_t size, Length pages);

  [[nodiscard]] HugePageAllocationStatus GetPageAllocationStatus(
      HugePage hp) const ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);

  [[nodiscard]] Forwarder& forwarder() { return forwarder_; }

 private:
  static constexpr Length kSmallAllocPages = kPagesPerHugePage / 2;

  class UnbackWithoutLock final : public MemoryModifyFunction {
   public:
    explicit UnbackWithoutLock(
        HugePageAwareAllocator& hpaa ABSL_ATTRIBUTE_LIFETIME_BOUND)
        : hpaa_(hpaa) {}
    ~UnbackWithoutLock() override = default;

    static void operator delete(void*) { __builtin_trap(); }

    [[nodiscard]] MemoryModifyStatus operator()(Range r) override
        ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock) {
#ifndef NDEBUG
      pageheap_lock.AssertHeld();
#endif  // NDEBUG
      pageheap_lock.unlock();
      MemoryModifyStatus ret = hpaa_.forwarder_.ReleasePages(r);
      pageheap_lock.lock();
      return ret;
    }

   public:
    HugePageAwareAllocator& hpaa_;
  };

  class Collapse final : public MemoryModifyFunction {
   public:
    explicit Collapse(
        HugePageAwareAllocator& hpaa ABSL_ATTRIBUTE_LIFETIME_BOUND)
        : hpaa_(hpaa) {}
    ~Collapse() override = default;

    static void operator delete(void*) { __builtin_trap(); }

    [[nodiscard]] MemoryModifyStatus operator()(Range r) override {
      MemoryModifyStatus ret = hpaa_.forwarder_.CollapsePages(r);
      return ret;
    }

   public:
    HugePageAwareAllocator& hpaa_;
  };

  class SetAnonVmaName final : public MemoryTagFunction {
   public:
    explicit SetAnonVmaName(
        HugePageAwareAllocator& hpaa ABSL_ATTRIBUTE_LIFETIME_BOUND)
        : hpaa_(hpaa) {}
    ~SetAnonVmaName() override = default;

    static void operator delete(void*) { __builtin_trap(); }

    void operator()(Range r, std::optional<absl::string_view> name) override {
      hpaa_.forwarder_.SetAnonVmaName(r, name);
    }

   private:
    HugePageAwareAllocator& hpaa_;
  };

  ABSL_ATTRIBUTE_NO_UNIQUE_ADDRESS Forwarder forwarder_;

  UnbackWithoutLock unback_without_lock_ ABSL_GUARDED_BY(pageheap_lock);
  Collapse collapse_;
  SetAnonVmaName set_anon_vma_name_;

  typedef HugePageFiller<PageTracker> FillerType;
  FillerType filler_ ABSL_GUARDED_BY(pageheap_lock);

  class VirtualMemoryAllocator final : public VirtualAllocator {
   public:
    explicit VirtualMemoryAllocator(
        HugePageAwareAllocator& hpaa ABSL_ATTRIBUTE_LIFETIME_BOUND)
        : hpaa_(hpaa) {}
    ~VirtualMemoryAllocator() override = default;

    static void operator delete(void*) { __builtin_trap(); }

    [[nodiscard]] AddressRange operator()(size_t bytes, size_t align) override
        ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock) {
      return hpaa_.AllocAndReport(bytes, align);
    }

   private:
    HugePageAwareAllocator& hpaa_;
  };

  class ArenaMetadataAllocator final : public MetadataAllocator {
   public:
    explicit ArenaMetadataAllocator(
        HugePageAwareAllocator& hpaa ABSL_ATTRIBUTE_LIFETIME_BOUND)
        : hpaa_(hpaa) {}
    ~ArenaMetadataAllocator() override = default;

    static void operator delete(void*) { __builtin_trap(); }

    [[nodiscard]] void* operator()(size_t bytes) override {
      return hpaa_.forwarder_.arena().Alloc(ArenaAlloc::kHugePageMetadata,
                                            bytes);
    }

   public:
    HugePageAwareAllocator& hpaa_;
  };

  HugeRegionSet<HugeRegion> regions_ ABSL_GUARDED_BY(pageheap_lock);

  MetadataObjectAllocator<FillerType::Tracker, ArenaAlloc::kFillerTracker>
      tracker_allocator_ ABSL_GUARDED_BY(pageheap_lock);
  MetadataObjectAllocator<HugeRegion, ArenaAlloc::kHugeRegion> region_allocator_
      ABSL_GUARDED_BY(pageheap_lock);

  enum class HugePageSplitState : bool {
    kUnbroken,
    kBroken,
  };

  [[nodiscard]] FillerType::Tracker* GetTracker(HugePage p) const;
  [[nodiscard]] bool IsHugepageBroken(HugePage p) const;

  void SetTracker(HugePage p, FillerType::Tracker* pt,
                  HugePageSplitState split_state);
  void ClearTracker(HugePage p, HugePageSplitState split_state);

  [[nodiscard]] AddressRange AllocAndReport(size_t bytes, size_t align)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);

  VirtualMemoryAllocator vm_allocator_ ABSL_GUARDED_BY(pageheap_lock);
  ArenaMetadataAllocator metadata_allocator_ ABSL_GUARDED_BY(pageheap_lock);
  HugeAllocator alloc_ ABSL_GUARDED_BY(pageheap_lock);
  HugeCache cache_ ABSL_GUARDED_BY(pageheap_lock);

  // donated_huge_pages_ measures the number of huge pages contributed to the
  // filler from left overs of large huge page allocations.  When the large
  // allocation is deallocated, we decrement this count *if* we were able to
  // fully reassemble the address range (that is, the partial hugepage did not
  // get stuck in the filler).
  HugeLength donated_huge_pages_ ABSL_GUARDED_BY(pageheap_lock);
  // abandoned_pages_ tracks the number of pages contributed to the filler after
  // a donating allocation is deallocated but the entire huge page has not been
  // reassembled.
  Length abandoned_pages_ ABSL_GUARDED_BY(pageheap_lock);
  // reused_broken_huge_pages_ tracks the number of live hugepage trackers in
  // the filler that were allocated from previously broken hugepages.
  HugeLength reused_broken_huge_pages_ ABSL_GUARDED_BY(pageheap_lock);

  void GetSpanStats(SmallSpanStats* small, LargeSpanStats* large) const
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);

  [[nodiscard]] PageId RefillFiller(Length n, SpanAllocInfo span_alloc_info,
                                    bool* from_released)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);

  // Allocate the first <n> from p, and contribute the rest to the filler.  If
  // "donated" is true, the contribution will be marked as coming from the
  // tail of a multi-hugepage alloc.  Returns the allocated section.
  PageId AllocAndContribute(HugePage p, Length n, SpanAllocInfo span_alloc_info,
                            bool donated, bool from_released)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);
  // How many ranges an allocation tries when the backing allocator quarantines
  // them.  Each quarantined range is retired, so every attempt sees a new one;
  // the bound limits how long an allocation can stall on an unresponsive host.
  static constexpr int kMaxQuarantineAttempts = 16;

  // Backs or synchronizes r.  Returns false if part of r is quarantined.
  [[nodiscard]] bool BackRange(Range r) ABSL_LOCKS_EXCLUDED(pageheap_lock);

  // One attempt of AllocRawHugepages().  Sets *quarantined if it failed because
  // the hugepage it got is quarantined, rather than for lack of memory.
  AllocationState TryAllocRawHugepages(Length n, SpanAllocInfo span_alloc_info,
                                       bool* from_released, bool* quarantined)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);

  // Helpers for New().

  [[nodiscard]] AllocationState LockAndAlloc(Length n,
                                             SpanAllocInfo span_alloc_info,
                                             bool* from_released);

  [[nodiscard]] AllocationState AllocSmall(Length n,
                                           SpanAllocInfo span_alloc_info,
                                           bool* from_released)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);
  [[nodiscard]] AllocationState AllocLarge(Length n,
                                           SpanAllocInfo span_alloc_info,
                                           bool* from_released)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);
  [[nodiscard]] AllocationState AllocEnormous(Length n,
                                              SpanAllocInfo span_alloc_info,
                                              bool* from_released)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);

  [[nodiscard]] AllocationState AllocRawHugepages(Length n,
                                                  SpanAllocInfo span_alloc_info,
                                                  bool* from_released)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);

  [[nodiscard]] bool AddRegion() ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);

  void ReleaseHugepage(FillerType::Tracker* pt)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);
  // Returns hugepages that the filler emptied while it did not hold
  // pageheap_lock (during ReleasePages or TreatHugepageTrackers) to the cache.
  void DrainFreedTrackers() ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);
  // Return an allocation from a single hugepage.
  void DeleteFromHugepage(FillerType::Tracker* pt, Range r, bool might_abandon,
                          SpanAllocInfo span_alloc_info)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock);

  // Finish an allocation request - give it a span and mark it in the pagemap.
  [[nodiscard]] AllocationState Finalize(Range r, bool may_have_grown);

  [[nodiscard]] bool ShouldBack(const Range& r) const;

  // Whether this HPAA should use subrelease. This delegates to the appropriate
  // parameter depending whether this is for the cold heap or another heap.
  [[nodiscard]] bool hpaa_subrelease() const;

  [[nodiscard]] MinFreePagesToBreak min_free_pages_to_break(
      bool hit_limit) const;

  [[nodiscard]] MaxFreePagesToCollapse max_free_pages_to_collapse() const;
};

template <class Forwarder>
inline HugePageAwareAllocator<Forwarder>::HugePageAwareAllocator(
    const HugePageAwareAllocatorOptions& options)
    : PageAllocatorInterface("HugePageAware", options.tag),
      unback_without_lock_(*this),
      collapse_(*this),
      set_anon_vma_name_(*this),
      filler_(forwarder_.clock(), tag_, unback_without_lock_, collapse_,
              set_anon_vma_name_, forwarder_.subrelease_unbacked_hugepages()),
      regions_(options.use_huge_region_more_often, forwarder_.clock()),
      tracker_allocator_(forwarder_.arena()),
      region_allocator_(forwarder_.arena()),
      vm_allocator_(*this),
      metadata_allocator_(*this),
      alloc_(vm_allocator_, metadata_allocator_),
      cache_(HugeCache{alloc_, metadata_allocator_, unback_without_lock_,
                       absl::Seconds(1), forwarder_.clock()}) {}

template <class Forwarder>
inline typename HugePageAwareAllocator<Forwarder>::FillerType::Tracker*
HugePageAwareAllocator<Forwarder>::GetTracker(HugePage p) const {
  FillerType::Tracker* pt = forwarder_.GetHugepage(p).Get();
  TC_ASSERT(pt == nullptr || pt->location() == p);
  return pt;
}

template <class Forwarder>
inline bool HugePageAwareAllocator<Forwarder>::IsHugepageBroken(
    HugePage p) const {
  return forwarder_.GetHugepage(p).Bits() != 0;
}

template <class Forwarder>
inline void HugePageAwareAllocator<Forwarder>::SetTracker(
    HugePage p, HugePageAwareAllocator<Forwarder>::FillerType::Tracker* pt,
    HugePageSplitState split_state) {
  forwarder_.SetHugepage(
      p, PackedPtr<FillerType::Tracker>(
             pt, split_state == HugePageSplitState::kBroken ? 1 : 0));
}

template <class Forwarder>
inline void HugePageAwareAllocator<Forwarder>::ClearTracker(
    HugePage p, HugePageSplitState split_state) {
  SetTracker(p, /*pt=*/nullptr, split_state);
}

template <class Forwarder>
inline PageId HugePageAwareAllocator<Forwarder>::AllocAndContribute(
    HugePage p, Length n, SpanAllocInfo span_alloc_info, bool donated,
    bool from_released) {
  TC_CHECK_NE(p.start_addr(), nullptr);
  if (ABSL_PREDICT_FALSE(from_released &&
                         forwarder_.NeedsSynchronizeBeforeReuse())) {
    pageheap_lock.unlock();
    const bool ok =
        forwarder_.NotifyBack(Range(p.first_page(), kPagesPerHugePage));
    pageheap_lock.lock();
    if (ABSL_PREDICT_FALSE(!ok)) {
      return PageId{0};
    }
  }
  const bool was_broken = IsHugepageBroken(p);
  FillerType::Tracker* pt =
      tracker_allocator_.New(p, donated, forwarder_.clock().now());
  if (was_broken) {
    ++reused_broken_huge_pages_;
    if (forwarder_.track_broken_hugepages() == TrackBrokenHugepages::kEnabled) {
      pt->set_unbroken(/*status=*/false);
    }
  }
  // TODO(b/572530574): When allocating from an unbacked range (*from_released),
  // mark the unallocated tail pages [n, kPagesPerHugePage) unbacked in pt.
  TC_ASSERT_GE(pt->longest_free_range(), n);
  TC_ASSERT_EQ(pt->was_donated(), donated);
  // if the page was donated, we track its size so that we can potentially
  // measure it in abandoned_count_ once this large allocation gets deallocated.
  if (pt->was_donated()) {
    pt->set_abandoned_count(n);
  }
  // A fresh hugepage is either entirely backed or entirely unbacked, so
  // preferring backed pages has no effect here.
  PageId page = pt->Get(n, span_alloc_info, PreferBackedPages::kDisabled).page;
  TC_ASSERT_EQ(page, p.first_page());
  SetTracker(
      p, pt,
      was_broken ? HugePageSplitState::kBroken : HugePageSplitState::kUnbroken);
  filler_.Contribute(pt, donated, span_alloc_info);
  TC_ASSERT_EQ(pt->was_donated(), donated);
  return page;
}

template <class Forwarder>
inline PageId HugePageAwareAllocator<Forwarder>::RefillFiller(
    Length n, SpanAllocInfo span_alloc_info, bool* from_released) {
  for (int attempt = 0; attempt < kMaxQuarantineAttempts; ++attempt) {
    HugeRange r = cache_.Get(NHugePages(1), from_released);
    if (!r.valid()) return PageId{0};
    // This is duplicate to Finalize, but if we need to break up
    // hugepages to get to our usage limit it would be very bad to break
    // up what's left of r after we allocate from there--while r is
    // mostly empty, clearly what's left in the filler is too fragmented
    // to be very useful, and we would rather release those
    // pages. Otherwise, we're nearly guaranteed to release r (if n
    // isn't very large), and the next allocation will just repeat this
    // process.
    forwarder_.ShrinkToUsageLimit(n, *from_released);
    const PageId page = AllocAndContribute(r.start(), n, span_alloc_info,
                                           /*donated=*/false, *from_released);
    if (ABSL_PREDICT_TRUE(page != PageId{0})) return page;
    // r is quarantined.  It stays out of the cache for good; try another.
  }
  return PageId{0};
}

template <class Forwarder>
inline typename HugePageAwareAllocator<Forwarder>::AllocationState
HugePageAwareAllocator<Forwarder>::Finalize(Range r, bool may_have_grown)
    ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock) {
  TC_ASSERT_NE(r.p, PageId{0});
  info_.RecordAlloc(r);
  forwarder_.ShrinkToUsageLimit(r.n, may_have_grown);
  return {r, false};
}

// For anything <= half a huge page, we will unconditionally use the filler
// to pack it into a single page.  If we need another page, that's fine.
template <class Forwarder>
inline typename HugePageAwareAllocator<Forwarder>::AllocationState
HugePageAwareAllocator<Forwarder>::AllocSmall(Length n,
                                              SpanAllocInfo span_alloc_info,
                                              bool* from_released) {
  auto [pt, page, released] = filler_.TryGet(
      n, span_alloc_info, forwarder_.prefer_backed_filler_pages(),
      forwarder_.filler_prefer_released_over_donated());
  *from_released = released;
  if (ABSL_PREDICT_TRUE(pt != nullptr)) {
    return Finalize(Range(page, n), *from_released);
  }

  page = RefillFiller(n, span_alloc_info, from_released);
  if (ABSL_PREDICT_FALSE(page == PageId{0})) {
    return {};
  }
#ifdef TCMALLOC_INTERNAL_LEGACY_LOCKING2
  return Finalize(Range(page, n), *from_released);
#else
  // RefillFiller already called ShrinkToUsageLimit(n, *from_released) before
  // contributing the new hugepage to the filler.
  return Finalize(Range(page, n), /*may_have_grown=*/false);
#endif
}

template <class Forwarder>
inline typename HugePageAwareAllocator<Forwarder>::AllocationState
HugePageAwareAllocator<Forwarder>::AllocLarge(Length n,
                                              SpanAllocInfo span_alloc_info,
                                              bool* from_released) {
  // If it's an exact page multiple, just pull it from pages directly.
  HugeLength hl = HLFromPages(n);
  if (hl.in_pages() == n) {
    return AllocRawHugepages(n, span_alloc_info, from_released);
  }

  PageId page;
  // If we fit in a single hugepage, try the Filler.p.
  if (n < kPagesPerHugePage) {
    auto [pt, page, released] = filler_.TryGet(
        n, span_alloc_info, forwarder_.prefer_backed_filler_pages(),
        forwarder_.filler_prefer_released_over_donated());
    *from_released = released;
    if (ABSL_PREDICT_TRUE(pt != nullptr)) {
      return Finalize(Range(page, n), *from_released);
    }
  }

  // If we're using regions in this binary (see below comment), is
  // there currently available space there?
  if (regions_.MaybeGet(n, &page, from_released)) {
    const bool may_have_grown = *from_released;
    // A region marks a hugepage backed as soon as its first allocation is
    // carved out, before that allocation's thread has called NotifyBack().  A
    // sibling allocation on the same hugepage would then skip NotifyBack() and
    // could have its data zeroed by the first thread.  Send every region
    // allocation through NotifyBack(), which serializes per hugepage and is
    // cheap once the hugepage is synchronized.
    if (ABSL_PREDICT_FALSE(forwarder_.NeedsSynchronizeBeforeReuse())) {
      *from_released = true;
    }
    return Finalize(Range(page, n), may_have_grown);
  }

  // We have two choices here: allocate a new region or go to
  // hugepages directly (hoping that slack will be filled by small
  // allocation.) The second strategy is preferable, as it's
  // typically faster and usually more space efficient, but it's sometimes
  // catastrophic.
  //
  // See https://github.com/google/tcmalloc/tree/master/docs/regions-are-not-optional.md
  //
  // So test directly if we're in the bad case--almost no binaries are.
  // If not, just fall back to direct allocation (and hope we do hit that case!)
  const Length slack = info_.slack();
  const Length donated =
      regions_.UseHugeRegionMoreOften() ? abandoned_pages_ + slack : slack;
  // Don't bother at all until the binary is reasonably sized.
  if (donated < HLFromBytes(64 * 1024 * 1024).in_pages()) {
    return AllocRawHugepages(n, span_alloc_info, from_released);
  }

  // In the vast majority of binaries, we have many small allocations which
  // will nicely fill slack.  (Fleetwide, the average ratio is 15:1; only
  // a handful of binaries fall below 1:1.)
  //
  // If we enable an experiment that tries to use huge regions more frequently,
  // we skip the check.
  const Length small = info_.small();
  if (slack < small && !regions_.UseHugeRegionMoreOften()) {
    return AllocRawHugepages(n, span_alloc_info, from_released);
  }

  // We couldn't allocate a new region. They're oversized, so maybe we'd get
  // lucky with a smaller request?
  if (!AddRegion()) {
    return AllocRawHugepages(n, span_alloc_info, from_released);
  }

  TC_CHECK(regions_.MaybeGet(n, &page, from_released));
  if (ABSL_PREDICT_FALSE(forwarder_.NeedsSynchronizeBeforeReuse())) {
    *from_released = true;  // See above.
  }
  return Finalize(Range(page, n), /*may_have_grown=*/true);
}

template <class Forwarder>
inline typename HugePageAwareAllocator<Forwarder>::AllocationState
HugePageAwareAllocator<Forwarder>::AllocEnormous(Length n,
                                                 SpanAllocInfo span_alloc_info,
                                                 bool* from_released) {
  return AllocRawHugepages(n, span_alloc_info, from_released);
}

template <class Forwarder>
inline typename HugePageAwareAllocator<Forwarder>::AllocationState
HugePageAwareAllocator<Forwarder>::AllocRawHugepages(
    Length n, SpanAllocInfo span_alloc_info, bool* from_released) {
  for (int attempt = 0; attempt < kMaxQuarantineAttempts; ++attempt) {
    bool quarantined = false;
    AllocationState s =
        TryAllocRawHugepages(n, span_alloc_info, from_released, &quarantined);
    if (ABSL_PREDICT_TRUE(!quarantined)) return s;
  }
  return {};
}

template <class Forwarder>
inline typename HugePageAwareAllocator<Forwarder>::AllocationState
HugePageAwareAllocator<Forwarder>::TryAllocRawHugepages(
    Length n, SpanAllocInfo span_alloc_info, bool* from_released,
    bool* quarantined) {
  HugeLength hl = HLFromPages(n);

  HugeRange r = cache_.Get(hl, from_released);
  if (!r.valid()) return {};

  // We now have a huge page range that covers our request.  There
  // might be some slack in it if n isn't a multiple of
  // kPagesPerHugePage. Add the hugepage with slack to the filler,
  // pretending the non-slack portion is a smaller allocation.
  Length total = hl.in_pages();
  Length slack = total - n;
  HugePage first = r.start();
  SetTracker(first, nullptr,
             IsHugepageBroken(first) ? HugePageSplitState::kBroken
                                     : HugePageSplitState::kUnbroken);
  HugePage last = first + r.len() - NHugePages(1);
  if (slack == Length(0)) {
    SetTracker(last, nullptr,
               IsHugepageBroken(last) ? HugePageSplitState::kBroken
                                      : HugePageSplitState::kUnbroken);
    return Finalize(Range(r.start().first_page(), total), *from_released);
  }

  ++donated_huge_pages_;

  Length here = kPagesPerHugePage - slack;
  TC_ASSERT_GT(here, Length(0));
  if (ABSL_PREDICT_FALSE(AllocAndContribute(last, here, span_alloc_info,
                                            /*donated=*/true,
                                            *from_released) == PageId{0})) {
    // Only the last hugepage is quarantined.  Return the others, which have not
    // been synchronized and so are still unbacked.
    TC_ASSERT(*from_released);
    --donated_huge_pages_;
    if (r.len() > NHugePages(1)) {
      cache_.ReleaseUnbacked({first, r.len() - NHugePages(1)});
    }
    *quarantined = true;
    return {};
  }
  auto span = Finalize(Range(r.start().first_page(), n), *from_released);
  span.donated = true;
  return span;
}

// public
template <class Forwarder>
inline Length HugePageAwareAllocator<Forwarder>::AllocatedPages(
    Length n) const {
  if (ABSL_PREDICT_FALSE(n > HugeRegion::size().in_pages() &&
                         forwarder_.round_enormous_allocs_to_hugepage() ==
                             RoundEnormousAllocsToHugepage::kEnabled)) {
    const HugeLength hl = HLFromPages(n);
    if (ABSL_PREDICT_TRUE(!hl.overflows())) {
      return hl.in_pages();
    }
  }
  return n;
}

// public
template <class Forwarder>
inline PageAllocatorInterface::AllocationState
HugePageAwareAllocator<Forwarder>::New(Length n,
                                       SpanAllocInfo span_alloc_info) {
  TC_CHECK_GT(n, Length(0));
  for (int attempt = 0; attempt < kMaxQuarantineAttempts; ++attempt) {
    bool from_released;
    AllocationState f = LockAndAlloc(n, span_alloc_info, &from_released);
    if (ABSL_PREDICT_FALSE(!f)) return {};
    Range r = f.r;
    if (ABSL_PREDICT_FALSE(from_released && !BackRange(r))) {
      // Part of r is quarantined.  Leave all of r allocated forever, so that
      // nothing can reuse it, and try elsewhere.
      continue;
    }
    // Prefetch for writing, as we anticipate using the memory soon.
    PrefetchW(r.p.start_addr());
    TC_ASSERT(GetMemoryTag(r.p.start_addr()) == tag_);
    return f;
  }
  return {};
}

template <class Forwarder>
inline bool HugePageAwareAllocator<Forwarder>::BackRange(Range r) {
  return ShouldBack(r) ? forwarder_.Back(r) : forwarder_.NotifyBack(r);
}

template <class Forwarder>
inline typename HugePageAwareAllocator<Forwarder>::AllocationState
HugePageAwareAllocator<Forwarder>::LockAndAlloc(Length n,
                                                SpanAllocInfo span_alloc_info,
                                                bool* from_released) {
  PageHeapSpinLockHolder l;
  // Our policy depends on size.  For small things, we will pack them
  // into single hugepages.
  if (ABSL_PREDICT_TRUE(n <= kSmallAllocPages)) {
    return AllocSmall(n, span_alloc_info, from_released);
  }

  // For anything too big for the filler, we use either a direct hugepage
  // allocation, or possibly the regions if we are worried about slack.
  if (n <= HugeRegion::size().in_pages()) {
    return AllocLarge(n, span_alloc_info, from_released);
  }

  // In the worst case, we just fall back to directly allocating a run
  // of hugepages.
  return AllocEnormous(AllocatedPages(n), span_alloc_info, from_released);
}

// public
template <class Forwarder>
inline PageAllocatorInterface::AllocationState
HugePageAwareAllocator<Forwarder>::NewAligned(Length n, Length align,
                                              SpanAllocInfo span_alloc_info) {
  if (align <= Length(1)) {
    return New(n, span_alloc_info);
  }

  // we can do better than this, but...
  TC_CHECK_LE(align, kPagesPerHugePage);
  for (int attempt = 0; attempt < kMaxQuarantineAttempts; ++attempt) {
    bool from_released;
    AllocationState f;
    {
      PageHeapSpinLockHolder l;
      f = AllocRawHugepages(AllocatedPages(n), span_alloc_info, &from_released);
    }
    if (!f) return {};
    Range r = f.r;
    if (from_released) {
      if (ABSL_PREDICT_FALSE(!BackRange(r))) continue;  // As in New().
      // Prefetch for writing, as we anticipate using the memory soon.
      PrefetchW(r.p.start_addr());
    }
    TC_ASSERT(GetMemoryTag(r.p.start_addr()) == tag_);
    return f;
  }
  return {};
}

template <class Forwarder>
inline bool HugePageAwareAllocator<Forwarder>::ShouldBack(
    const Range& r) const {
  // TODO(b/134694141): Experiment with the size threshold used for deciding
  // whether to back or not.
  return forwarder_.back_small_allocations() &&
         r.in_bytes() <= forwarder_.back_size_threshold_bytes();
}

template <class Forwarder>
inline void HugePageAwareAllocator<Forwarder>::DeleteFromHugepage(
    FillerType::Tracker* pt, Range r, bool might_abandon,
    SpanAllocInfo span_alloc_info) {
  if (ABSL_PREDICT_TRUE(filler_.Put(pt, r, span_alloc_info) == nullptr)) {
    // If this allocation had resulted in a donation to the filler, we record
    // these pages as abandoned.  A fully freed hugepage that the filler parked
    // because a treatment still pins it is not abandoned: nothing else is
    // allocated on it, and it is released as soon as it is drained.
    if (ABSL_PREDICT_FALSE(might_abandon) && !pt->fully_freed()) {
      TC_ASSERT(pt->was_donated());
      abandoned_pages_ += pt->abandoned_count();
      pt->set_abandoned(true);
    }
    return;
  }
  ReleaseHugepage(pt);
}

template <class Forwarder>
inline bool HugePageAwareAllocator<Forwarder>::AddRegion() {
  HugeRange r = alloc_.Get(HugeRegion::size());
  if (!r.valid()) return false;

  if (forwarder_.madvise_cold_regions_nohugepage() ==
      MadviseRegionsNoHugepage::kEnabled) {
    bool madvise_failed = false;
    do {
      madvise_failed =
          madvise(r.start_addr(), r.len().in_bytes(), MADV_NOHUGEPAGE) != 0;
    } while (madvise_failed && errno == EAGAIN);
  }

  HugeRegion* region =
      region_allocator_.New(r, unback_without_lock_, set_anon_vma_name_);
  regions_.Contribute(region);
  return true;
}

template <class Forwarder>
inline void HugePageAwareAllocator<Forwarder>::Delete(
    AllocationState s, SpanAllocInfo span_alloc_info) {
  const PageId p = s.r.p;
  const HugePage hp = HugePageContaining(p);
  const Length n = s.r.n;
  info_.RecordFree(Range(p, n));

  const bool might_abandon = s.donated;

  // The tricky part, as with so many allocators: where did we come from?
  // There are several possibilities.
  FillerType::Tracker* pt = GetTracker(hp);
  // a) We got packed by the filler onto a single hugepage - return our
  //    allocation to that hugepage in the filler.
  if (ABSL_PREDICT_TRUE(pt != nullptr)) {
    TC_ASSERT_EQ(hp, HugePageContaining(p + n - Length(1)));
    DeleteFromHugepage(pt, Range(p, n), might_abandon, span_alloc_info);
    return;
  }

  // b) We got put into a region, possibly crossing hugepages -
  //    return our allocation to the region.
  if (regions_.MaybePut(Range(p, n))) return;

  // c) we came straight from the HugeCache - return straight there.  (We
  //    might have had slack put into the filler - if so, return that virtual
  //    allocation to the filler too!)
  if (ABSL_PREDICT_FALSE(n < kPagesPerHugePage)) {
    forwarder_.ReportDoubleFree(p.start_addr());
  }
  HugeLength hl = HLFromPages(n);
  HugePage last = hp + hl - NHugePages(1);
  Length slack = hl.in_pages() - n;
  if (slack == Length(0)) {
    TC_ASSERT_EQ(GetTracker(last), nullptr);
  } else {
    // Pretend the range was shorter.  We will handle it with the filler.
    --hl;
    pt = GetTracker(last);
    if (ABSL_PREDICT_FALSE(pt == nullptr || !pt->was_donated())) {
      forwarder_.ReportDoubleFree(p.start_addr());
    }
  }

  // Release the non-slack portion of the allocation to the HugeCache.  We do
  // this before returning to the filler because filler_.Put() may release
  // pageheap_lock and we want a consistent view of our statistics.
  TC_ASSERT_GT(hl, NHugePages(0));
  cache_.Release({hp, hl});

  if (slack > Length(0)) {
    // We put the slack into the filler (see AllocEnormous.)
    // Handle this page separately as a virtual allocation
    // onto the last hugepage.
    PageId virt = last.first_page();
    Length virt_len = kPagesPerHugePage - slack;
    // We may have used the slack, which would prevent us from returning the
    // entire range now.  If filler returned a Tracker, we are fully empty.
    if (filler_.Put(pt, Range(virt, virt_len), span_alloc_info) == nullptr) {
      // Note that we abandoned virt_len pages with pt.  These can be reused for
      // other allocations, but this can contribute to excessive slack in the
      // filler.  As in DeleteFromHugepage, a parked fully freed hugepage is
      // not abandoned.
      if (!pt->fully_freed()) {
        abandoned_pages_ += pt->abandoned_count();
        pt->set_abandoned(true);
      }
    } else {
      // We were able to reclaim the donated slack.
      TC_ASSERT(!pt->abandoned());
      ReleaseHugepage(pt);
    }
  }
}

template <class Forwarder>
inline void HugePageAwareAllocator<Forwarder>::ReleaseHugepage(
    FillerType::Tracker* pt) {
  TC_ASSERT(pt != nullptr);
  TC_ASSERT_EQ(pt->used_pages(), Length(0));

  // If the tracker was previously donated/abandoned, fix the telemetry.
  if (pt->was_donated()) {
    --donated_huge_pages_;
    if (pt->abandoned()) {
      abandoned_pages_ -= pt->abandoned_count();
      pt->set_abandoned(false);
    }
  } else {
    TC_ASSERT_EQ(pt->abandoned_count(), Length(0));
  }

  if (IsHugepageBroken(pt->location())) {
    TC_ASSERT_GT(reused_broken_huge_pages_, NHugePages(0));
    --reused_broken_huge_pages_;
  }

  HugeRange r = {pt->location(), NHugePages(1)};
  ClearTracker(pt->location(), pt->unbroken() ? HugePageSplitState::kUnbroken
                                              : HugePageSplitState::kBroken);

  // TODO(b/572530574): Avoid coalescing or preferring broken hugepages ahead of
  // intact THPs in HugeCache, and evict broken cached pages first in
  // ShrinkCache.
  if (pt->released()) {
    cache_.ReleaseUnbacked(r);
  } else {
    cache_.Release(r);
  }

  tracker_allocator_.Delete(pt);
}

// public
template <class Forwarder>
inline BackingStats HugePageAwareAllocator<Forwarder>::stats() const {
  BackingStats stats = alloc_.stats();
  const auto actual_system = stats.system_bytes;
  stats += cache_.stats();
  stats += filler_.stats();
  stats += regions_.stats();
  // the "system" (total managed) byte count is wildly double counted,
  // since it all comes from HugeAllocator but is then managed by
  // cache/regions/filler. Adjust for that.
  stats.system_bytes = actual_system;
  return stats;
}

// public
template <class Forwarder>
inline void HugePageAwareAllocator<Forwarder>::GetSmallSpanStats(
    SmallSpanStats* result) const {
  GetSpanStats(result, nullptr);
}

// public
template <class Forwarder>
inline void HugePageAwareAllocator<Forwarder>::GetLargeSpanStats(
    LargeSpanStats* result) const {
  GetSpanStats(nullptr, result);
}

template <class Forwarder>
inline void HugePageAwareAllocator<Forwarder>::GetSpanStats(
    SmallSpanStats* small, LargeSpanStats* large) const {
  if (small != nullptr) {
    *small = SmallSpanStats();
  }
  if (large != nullptr) {
    *large = LargeSpanStats();
  }

  alloc_.AddSpanStats(small, large);
  filler_.AddSpanStats(small, large);
  regions_.AddSpanStats(small, large);
  cache_.AddSpanStats(small, large);
}

// public
template <class Forwarder>
inline Length HugePageAwareAllocator<Forwarder>::ReleaseAtLeastNPages(
    Length num_pages, PageReleaseReason reason) {
  Length released =
      cache_.ReleaseCachedPages(HLFromPages(num_pages)).in_pages();

  // Release all backed-but-free hugepages from HugeRegion.
  // TODO(b/199203282): We release all the free hugepages from HugeRegions when
  // the experiment is enabled. We can also explore releasing only a desired
  // number of pages.
  if (regions_.UseHugeRegionMoreOften()) {
    Length from_huge_region =
        num_pages > released ? num_pages - released : Length(0);
    released += regions_.ReleasePages(from_huge_region,
                                      forwarder_.huge_region_adaptive_release(),
                                      /*hit_limit=*/false);
  }

  // This is our long term plan but in current state will lead to insufficient
  // THP coverage. It is however very useful to have the ability to turn this on
  // for testing.
  if (hpaa_subrelease()) {
    const bool release_max =
        IsSampledOrColdMemory(tag_) ||
        (forwarder_.release_max_filler_pages() &&
         static_cast<size_t>(forwarder_.background_release_rate()) > 0);
    if (released < num_pages || release_max) {
      Length desired = release_max ? Length::max() : num_pages - released;
      const absl::Duration short_interval =
          IsSampledOrColdMemory(tag_)
              ? forwarder_.filler_skip_subrelease_cold_short_interval()
              : forwarder_.filler_skip_subrelease_short_interval();
      const absl::Duration long_interval =
          IsSampledOrColdMemory(tag_)
              ? forwarder_.filler_skip_subrelease_cold_long_interval()
              : forwarder_.filler_skip_subrelease_long_interval();
      released += filler_.ReleasePages(
          desired,
          SkipSubreleaseIntervals{.short_interval = short_interval,
                                  .long_interval = long_interval},
          forwarder_.release_partial_alloc_pages(),
          /*hit_limit=*/false, min_free_pages_to_break(/*hit_limit=*/false),
          forwarder_.subrelease_order_by_allocation_time());
      DrainFreedTrackers();
    }
  }

  info_.RecordRelease(num_pages, released, reason);
  return released;
}

template <class Forwarder>
inline void HugePageAwareAllocator<Forwarder>::DrainFreedTrackers() {
  FillerType::Tracker* pt;
  while ((pt = filler_.FetchFullyFreedTracker()) != nullptr) {
    ReleaseHugepage(pt);
  }
}

template <class Forwarder>
inline void HugePageAwareAllocator<Forwarder>::TreatHugepageTrackers(
    EnableCollapse enable_collapse, PageFlagsBase* pageflags,
    Residency* residency) {
  const EnableUnfilteredCollapse enable_unfiltered_collapse =
      forwarder_.enable_unfiltered_collapse();
  const PreserveDonatedOnCollapse preserve_donated_on_collapse =
      forwarder_.preserve_donated_on_collapse();
  const CollapseReleasedHugePages collapse_released =
      forwarder_.collapse_released_hugepages();
  const ReobserveHugepageBacked reobserve_hugepage_backed =
      forwarder_.reobserve_hugepage_backed();
  const MaxFreePagesToCollapse max_free_pages = max_free_pages_to_collapse();
  PageHeapSpinLockHolder l;
  filler_.TreatHugepageTrackers(enable_collapse, enable_unfiltered_collapse,
                                preserve_donated_on_collapse, collapse_released,
                                reobserve_hugepage_backed, max_free_pages,
                                pageflags, residency);
  DrainFreedTrackers();
}

[[nodiscard]] inline static double BytesToMiB(size_t bytes) {
  const double MiB = 1048576.0;
  return bytes / MiB;
}

inline static void BreakdownStats(Printer& out, const BackingStats& s,
                                  const char* label) {
  out.printf("%s %6.1f MiB used, %6.1f MiB free, %6.1f MiB unmapped\n", label,
             BytesToMiB(s.system_bytes - s.free_bytes - s.unmapped_bytes),
             BytesToMiB(s.free_bytes), BytesToMiB(s.unmapped_bytes));
}

inline static void BreakdownStatsInPbtxt(PbtxtRegion& hpaa,
                                         const BackingStats& s,
                                         const char* key) {
  auto usage = hpaa.CreateSubRegion(key);
  usage.PrintI64("used", s.system_bytes - s.free_bytes - s.unmapped_bytes);
  usage.PrintI64("free", s.free_bytes);
  usage.PrintI64("unmapped", s.unmapped_bytes);
}

// public
template <class Forwarder>
inline void HugePageAwareAllocator<Forwarder>::Print(Printer& out,
                                                     PageFlagsBase& pageflags) {
  Print(out, true, pageflags);
}

template <class Forwarder>
inline void HugePageAwareAllocator<Forwarder>::Print(Printer& out,
                                                     bool everything,
                                                     PageFlagsBase& pageflags) {
  SmallSpanStats small;
  LargeSpanStats large;
  BackingStats bstats;
  PageHeapSpinLockHolder l;
  bstats = stats();
  GetSpanStats(&small, &large);
  PrintStats("HugePageAware", out, bstats, small, large, everything);
  out.printf(
      "\nHuge page aware allocator components:\n"
      "------------------------------------------------\n");
  out.printf("HugePageAware: breakdown of used / free / unmapped space:\n");

  auto fstats = filler_.stats();
  BreakdownStats(out, fstats, "HugePageAware: filler  ");

  auto rstats = regions_.stats();
  BreakdownStats(out, rstats, "HugePageAware: region  ");

  auto cstats = cache_.stats();
  // Everything in the filler came from the cache -
  // adjust the totals so we see the amount used by the mutator.
  cstats.system_bytes -= fstats.system_bytes;
  BreakdownStats(out, cstats, "HugePageAware: cache   ");

  auto astats = alloc_.stats();
  // Everything in *all* components came from here -
  // so again adjust the totals.
  astats.system_bytes -= (fstats + rstats + cstats).system_bytes;
  BreakdownStats(out, astats, "HugePageAware: alloc   ");
  out.printf("\n");

  out.printf(
      "HugePageAware: filler donations %v (%v pages from abandoned "
      "donations)\n",
      donated_huge_pages_, abandoned_pages_);
  out.printf("HugePageAware: filler reused broken hugepages %v\n",
             reused_broken_huge_pages_);

  // Component debug output
  // Filler is by far the most important; print (some) of it
  // unconditionally.
  filler_.Print(out, everything, pageflags);
  out.printf("\n");
  if (everything) {
    regions_.Print(out);
    out.printf("\n");
    cache_.Print(out);
    alloc_.Print(out);
    out.printf("\n");

    // Use statistics
    info_.Print(out);
  }

  out.printf("PARAMETER use_huge_region_more_often %d\n",
             regions_.UseHugeRegionMoreOften() ? 1 : 0);
  out.printf("PARAMETER hpaa_subrelease %d\n", hpaa_subrelease() ? 1 : 0);
}

template <class Forwarder>
inline void HugePageAwareAllocator<Forwarder>::PrintInPbtxt(
    PbtxtRegion& region, PageFlagsBase& pageflags) {
  SmallSpanStats small;
  LargeSpanStats large;
  PageHeapSpinLockHolder l;
  GetSpanStats(&small, &large);
  PrintStatsInPbtxt(region, small, large);
  {
    auto hpaa = region.CreateSubRegion("huge_page_allocator");
    hpaa.PrintBool("using_hpaa", true);
    hpaa.PrintBool("using_hpaa_subrelease", hpaa_subrelease());
    hpaa.PrintBool("use_huge_region_more_often",
                   regions_.UseHugeRegionMoreOften());

    // Fill HPAA Usage
    auto fstats = filler_.stats();
    BreakdownStatsInPbtxt(hpaa, fstats, "filler_usage");

    auto rstats = regions_.stats();
    BreakdownStatsInPbtxt(hpaa, rstats, "region_usage");

    auto cstats = cache_.stats();
    // Everything in the filler came from the cache -
    // adjust the totals so we see the amount used by the mutator.
    cstats.system_bytes -= fstats.system_bytes;
    BreakdownStatsInPbtxt(hpaa, cstats, "cache_usage");

    auto astats = alloc_.stats();
    // Everything in *all* components came from here -
    // so again adjust the totals.
    astats.system_bytes -= (fstats + rstats + cstats).system_bytes;

    BreakdownStatsInPbtxt(hpaa, astats, "alloc_usage");

    filler_.PrintInPbtxt(hpaa, pageflags);
    regions_.PrintInPbtxt(hpaa);
    cache_.PrintInPbtxt(hpaa);
    alloc_.PrintInPbtxt(hpaa);

    // Use statistics
    info_.PrintInPbtxt(hpaa, "hpaa_stat");

    hpaa.PrintI64("filler_donated_huge_pages", donated_huge_pages_.raw_num());
    hpaa.PrintI64("filler_abandoned_pages", abandoned_pages_.raw_num());
    hpaa.PrintI64("filler_reused_broken_huge_pages",
                  reused_broken_huge_pages_.raw_num());
  }
}

template <class Forwarder>
inline AddressRange HugePageAwareAllocator<Forwarder>::AllocAndReport(
    size_t bytes, size_t align) {
  auto ret = forwarder_.AllocatePages(bytes, align, tag_);
  if (ret.ptr == nullptr) return ret;
  TC_ASSERT_EQ(GetMemoryTag(ret.ptr), tag_);
  const PageId page = PageIdContaining(ret.ptr);
  const Length page_len = BytesToLengthFloor(ret.bytes);
  TC_CHECK(forwarder_.Ensure(Range(page, page_len)),
           "Is something limiting virtual address space?");
  return ret;
}

template <class Forwarder>
inline Length
HugePageAwareAllocator<Forwarder>::ReleaseAtLeastNPagesBreakingHugepages(
    Length n, PageReleaseReason reason) {
  // We desperately need to release memory, and are willing to
  // compromise on hugepage usage. That means releasing from the region and
  // filler.

  Length released;

  released += cache_.ReleaseCachedPages(HLFromPages(n)).in_pages();

  // We try to release as many free hugepages from HugeRegion as possible.
  Length from_huge_region = n > released ? n - released : Length(0);
  released += regions_.ReleasePages(from_huge_region,
                                    forwarder_.huge_region_adaptive_release(),
                                    /*hit_limit=*/true);

  if (released >= n) {
    info_.RecordRelease(n, released, reason);
    return released;
  }

  released += filler_.ReleasePages(
      n - released, SkipSubreleaseIntervals{},
      ReleasePartialAllocPages::kDisabled,
      /*hit_limit=*/true, min_free_pages_to_break(/*hit_limit=*/true),
      forwarder_.subrelease_order_by_allocation_time());
  DrainFreedTrackers();

  info_.RecordRelease(n, released, reason);
  return released;
}

template <class Forwarder>
inline PageReleaseStats HugePageAwareAllocator<Forwarder>::GetReleaseStats()
    const {
  return info_.GetRecordedReleases();
}

template <class Forwarder>
bool HugePageAwareAllocator<Forwarder>::IsValidSizeClass(size_t size,
                                                         Length pages) {
  // We assume that dense spans won't be donated.
  size_t objects = pages.in_bytes() / size;
  if (objects > central_freelist_internal::kFewObjectsAllocMaxLimit &&
      pages > kSmallAllocPages) {
    return false;
  }
  return true;
}

template <class Forwarder>
inline bool HugePageAwareAllocator<Forwarder>::hpaa_subrelease() const {
  if (IsSampledOrColdMemory(tag_)) {
    return true;
  } else {
    return forwarder_.hpaa_subrelease();
  }
}

template <class Forwarder>
inline MinFreePagesToBreak
HugePageAwareAllocator<Forwarder>::min_free_pages_to_break(
    bool hit_limit) const {
  if (hit_limit || IsSampledOrColdMemory(tag_)) {
    return MinFreePagesToBreak{.dense = Length(1), .sparse = Length(1)};
  }
  return MinFreePagesToBreak{
      .dense = forwarder_.min_free_pages_to_break_dense_hugepage(),
      .sparse = forwarder_.min_free_pages_to_break_sparse_hugepage(),
  };
}

template <class Forwarder>
inline MaxFreePagesToCollapse
HugePageAwareAllocator<Forwarder>::max_free_pages_to_collapse() const {
  if (IsSampledOrColdMemory(tag_)) {
    return MaxFreePagesToCollapse{};
  }
  return MaxFreePagesToCollapse{
      .dense = forwarder_.max_free_pages_to_collapse_dense_hugepage(),
      .sparse = forwarder_.max_free_pages_to_collapse_sparse_hugepage(),
  };
}

template <class Forwarder>
inline HugePageAllocationStatus
HugePageAwareAllocator<Forwarder>::GetPageAllocationStatus(HugePage hp) const {
  // 1. Check PageTracker (HugePageFiller).
  FillerType::Tracker* pt = GetTracker(hp);
  if (ABSL_PREDICT_TRUE(pt != nullptr)) {
    PageSuballocator suballocator;
    if (pt->HasDenseSpans()) {
      suballocator = PageSuballocator::kFillerDense;
    } else if (pt->donated()) {
      suballocator = PageSuballocator::kFillerDonated;
    } else {
      suballocator = PageSuballocator::kFillerSparse;
    }
    return HugePageAllocationStatus{
        .allocated = pt->allocated_pages_bitmap(),
        .suballocator = suballocator,
    };
  }

  // 2. Check HugeRegions.
  if (PageBitmap pages; regions_.GetPageAllocationStatus(hp, pages)) {
    return HugePageAllocationStatus{
        .allocated = pages,
        .suballocator = PageSuballocator::kHugeRegion,
    };
  }

  // 3. Check HugeCache / HugeAllocator (unallocated / free hugepages).
  if (cache_.Contains(hp) || alloc_.Contains(hp)) {
    return HugePageAllocationStatus{
        .allocated = PageBitmap{},
        .suballocator = PageSuballocator::kHugeCacheOrAlloc,
    };
  }

  // 4. If the pagemap leaf exists, the hugepage was allocated to TCMalloc and
  // is in active use (e.g. allocated via AllocRawHugepages).
  PageBitmap pages;
  pages.SetRange(0, kPagesPerHugePage.raw_num());
  return HugePageAllocationStatus{
      .allocated = pages,
      .suballocator = PageSuballocator::kRawHugepages,
  };
}

}  // namespace huge_page_allocator_internal

using HugePageAwareAllocator =
    huge_page_allocator_internal::HugePageAwareAllocator<
        StaticForwarder<Static, tc_globals>>;

}  // namespace tcmalloc_internal
}  // namespace tcmalloc
GOOGLE_MALLOC_SECTION_END

#endif  // TCMALLOC_HUGE_PAGE_AWARE_ALLOCATOR_H_

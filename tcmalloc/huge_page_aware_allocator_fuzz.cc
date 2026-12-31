// Copyright 2022 The TCMalloc Authors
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

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <iterator>
#include <map>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "gtest/gtest.h"
#include "fuzztest/fuzztest.h"
#include "absl/base/attributes.h"
#include "absl/log/check.h"
#include "absl/numeric/bits.h"
#include "absl/status/status.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/strings/str_join.h"
#include "absl/strings/string_view.h"
#include "absl/time/time.h"
#include "tcmalloc/common.h"
#include "tcmalloc/huge_page_aware_allocator.h"
#include "tcmalloc/huge_page_filler.h"
#include "tcmalloc/huge_page_options.h"
#include "tcmalloc/huge_pages.h"
#include "tcmalloc/huge_region.h"
#include "tcmalloc/internal/clock.h"
#include "tcmalloc/internal/fake_residency.h"
#include "tcmalloc/internal/logging.h"
#include "tcmalloc/internal/memory_tag.h"
#include "tcmalloc/internal/pageflags.h"
#include "tcmalloc/internal/range_tracker.h"
#include "tcmalloc/internal/residency.h"
#include "tcmalloc/internal/scoped_allow_allocation.h"
#include "tcmalloc/internal/system_allocator.h"
#include "tcmalloc/mock_huge_page_static_forwarder.h"
#include "tcmalloc/page_allocator_interface.h"
#include "tcmalloc/pages.h"
#include "tcmalloc/sizemap.h"
#include "tcmalloc/span.h"
#include "tcmalloc/stats.h"

namespace tcmalloc::tcmalloc_internal {

namespace {

using huge_page_allocator_internal::FakeHugePageStaticForwarder;
using huge_page_allocator_internal::HugePageAwareAllocator;
using huge_page_allocator_internal::HugePageAwareAllocatorOptions;
using AllocationState = PageAllocatorInterface::AllocationState;

struct FuzzHugePageAwareAllocatorOptions {
  MemoryTag tag;
  HugeRegionUsageOption use_huge_region_more_often;

  explicit operator HugePageAwareAllocatorOptions() const {
    HugePageAwareAllocatorOptions options;
    // Roundtrip the tag through kTagMask.  Under some sanitizers, we restrict
    // the width of the tag.
    options.tag = static_cast<MemoryTag>(
        ((static_cast<uintptr_t>(tag) << kTagShift) & kTagMask) >> kTagShift);
    options.use_huge_region_more_often = use_huge_region_more_often;
    return options;
  }

  template <typename Sink>
  friend void AbslStringify(Sink& sink,
                            const FuzzHugePageAwareAllocatorOptions& options) {
    absl::Format(
        &sink,
        "FuzzHugePageAwareAllocatorOptions{"
        ".tag = static_cast<tcmalloc::tcmalloc_internal::MemoryTag>(%v), "
        ".use_huge_region_more_often = "
        "static_cast<tcmalloc::tcmalloc_internal::"
        "HugeRegionUsageOption>(%v)}",
        static_cast<int>(options.tag),
        static_cast<int>(options.use_huge_region_more_often));
  }
};

class FakeStaticForwarderWithUnback : public FakeHugePageStaticForwarder {
 public:
  AddressRange AllocatePages(size_t bytes, size_t align, MemoryTag tag) {
    if (!allocate_succeeds_) {
      return AddressRange{nullptr, 0};
    }
    return FakeHugePageStaticForwarder::AllocatePages(bytes, align, tag);
  }

  // The allocator drops pageheap_lock around the system calls below.  Each
  // invokes lock_dropped_callback_ so the fuzzer can interleave other
  // operations, as another thread would while the lock is free.
  MemoryModifyStatus ReleasePages(Range r) {
    // Whole hugepages (HugeCache, HugeRegion, and the remainder of a hugepage
    // the filler is retiring) leave the free and unmapped counts before the
    // unback, so they read as used meanwhile.  The filler's partial releases
    // are sub-hugepage ranges that it accounts as unmapped before the unback,
    // so they do not affect the used count.
    const bool whole_hugepages = r.n >= kPagesPerHugePage;
    if (whole_hugepages) {
      pending_release_ += r.n;
    }
    lock_dropped_callback_();
    if (whole_hugepages) {
      pending_release_ -= r.n;
    }

    return FakeHugePageStaticForwarder::ReleasePages(r);
  }

  MemoryModifyStatus CollapsePages(Range r) {
    lock_dropped_callback_();
    return FakeHugePageStaticForwarder::CollapsePages(r);
  }

  void SetAnonVmaName(Range r, std::optional<absl::string_view> name) {
    lock_dropped_callback_();
    FakeHugePageStaticForwarder::SetAnonVmaName(r, name);
  }

  // New and NewAligned back the span after LockAndAlloc has released
  // pageheap_lock, so the span is already accounted as used by the allocator
  // but not yet recorded by the fuzzer.
  bool Back(Range r) {
    EXPECT_TRUE(back_small_allocations());
    TC_CHECK_LE(r.in_bytes(), back_size_threshold_bytes());
    pending_back_ += r.n;
    lock_dropped_callback_();
    pending_back_ -= r.n;
    return FakeHugePageStaticForwarder::Back(r);
  }

  // Production's ShrinkToUsageLimit releases memory, breaking hugepages, when
  // over the limit.  It runs with pageheap_lock held from RefillFiller, with a
  // hugepage taken from HugeCache but not yet contributed to the filler, and
  // from Finalize, with the range carved out but not yet returned.
  // shrink_callback_ lets the fuzzer do the same.
  void ShrinkToUsageLimit(Length n, bool may_have_grown)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock) {
    FakeHugePageStaticForwarder::ShrinkToUsageLimit(n, may_have_grown);
    if (shrink_callback_) {
      shrink_callback_(n);
    }
  }

  bool allocate_succeeds_ = true;
  Length pending_release_;
  Length pending_back_;
  std::function<void()> lock_dropped_callback_;
  std::function<void(Length)> shrink_callback_;
};

struct State;

// Treatment queries hugepage backing and residency with pageheap_lock dropped.
// The forwarder hands out fake addresses, so the real PageFlags and
// ResidencyPageMap either cannot read them or report them as hugepage backed,
// and collapse never runs.  These fakes answer from State, so the fuzzer picks
// the outcome and can interleave other operations at each query.
class FakePageFlags final : public PageFlagsBase {
 public:
  explicit FakePageFlags(State& state) : state_(state) {}
  std::optional<PageStats> Get(const void* addr, size_t size) override {
    return PageStats{};
  }

  PageFlagsBitmaps GetSinglePageBitmaps(const void* addr) override;
  std::optional<bool> IsHugepageBacked(const void* addr) override;

 private:
  State& state_;
};

class FakeResidency final : public NoopResidency {
 public:
  explicit FakeResidency(State& state) : state_(state) {}

  SinglePageBitmaps GetUnbackedAndSwappedBitmaps(const void* addr) override;

 private:
  State& state_;
};

Bitmap<kMaxResidencyBits> GetBitmap(int value) {
  int v = value % kMaxResidencyBits;
  Bitmap<kMaxResidencyBits> bitmap;
  if (v > 0) {
    bitmap.SetRange(/*index=*/0, v);
  }
  return bitmap;
}

struct Alloc {
  size_t length;
  size_t num_objects;
  size_t alignment;
  bool use_aligned;
  bool dense;

  void Perform(State& state) const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink, const Alloc& a) {
    absl::Format(&sink,
                 "Alloc{.length=%v, .num_objects=%v, .alignment=%v, "
                 ".use_aligned=%v, .dense=%v}",
                 a.length, a.num_objects, a.alignment, a.use_aligned, a.dense);
  }
};

struct Dealloc {
  size_t index;

  void Perform(State& state) const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink, const Dealloc& d) {
    absl::Format(&sink, "Dealloc{.index=%v}", d.index);
  }
};

struct ReleasePages {
  size_t desired;
  bool release_memory_to_system;

  void Perform(State& state) const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink, const ReleasePages& r) {
    absl::Format(&sink,
                 "ReleasePages{.desired=%v, .release_memory_to_system=%v}",
                 r.desired, r.release_memory_to_system);
  }
};

struct ReleasePagesBreakingHugepages {
  size_t desired;
  bool soft_limit_exceeded;

  void Perform(State& state) const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink,
                            const ReleasePagesBreakingHugepages& r) {
    absl::Format(&sink,
                 "ReleasePagesBreakingHugepages{.desired=%v, "
                 ".soft_limit_exceeded=%v}",
                 r.desired, r.soft_limit_exceeded);
  }
};

struct GatherStatsPbtxt {
  void Perform(State& state) const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink, const GatherStatsPbtxt&) {
    sink.Append("GatherStatsPbtxt{}");
  }
};

struct PrintStats {
  bool everything;

  void Perform(State& state) const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink, const PrintStats& p) {
    absl::Format(&sink, "PrintStats{.everything=%v}", p.everything);
  }
};

struct GatherSpanStats {
  void Perform(State& state) const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink, const GatherSpanStats&) {
    sink.Append("GatherSpanStats{}");
  }
};

struct AdvanceClock {
  absl::Duration amount;

  void Perform(State& state) const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink, const AdvanceClock& a) {
    absl::Format(&sink, "AdvanceClock{.amount=absl::Nanoseconds(%v)}",
                 absl::ToInt64Nanoseconds(a.amount));
  }
};

struct TreatTrackers {
  EnableCollapse enable_collapse;

  void Perform(State& state) const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink, const TreatTrackers& t) {
    absl::Format(&sink, "TreatTrackers{.enable_collapse=%v}",
                 t.enable_collapse);
  }
};

struct SetFillerSkipSubreleaseShortInterval {
  int64_t duration_ns;

  void Perform(State& state) const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink,
                            const SetFillerSkipSubreleaseShortInterval& s) {
    absl::Format(&sink,
                 "SetFillerSkipSubreleaseShortInterval{.duration_ns = %v}",
                 s.duration_ns);
  }
};

struct SetFillerSkipSubreleaseLongInterval {
  int64_t duration_ns;

  void Perform(State& state) const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink,
                            const SetFillerSkipSubreleaseLongInterval& s) {
    absl::Format(&sink,
                 "SetFillerSkipSubreleaseLongInterval{.duration_ns = %v}",
                 s.duration_ns);
  }
};

struct SetFillerSkipSubreleaseColdShortInterval {
  int64_t duration_ns;

  void Perform(State& state) const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink,
                            const SetFillerSkipSubreleaseColdShortInterval& s) {
    absl::Format(&sink,
                 "SetFillerSkipSubreleaseColdShortInterval{.duration_ns = %v}",
                 s.duration_ns);
  }
};

struct SetFillerSkipSubreleaseColdLongInterval {
  int64_t duration_ns;

  void Perform(State& state) const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink,
                            const SetFillerSkipSubreleaseColdLongInterval& s) {
    absl::Format(&sink,
                 "SetFillerSkipSubreleaseColdLongInterval{.duration_ns = %v}",
                 s.duration_ns);
  }
};

struct SetReleasePartialAllocPages {
  bool value;

  void Perform(State& state) const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink, const SetReleasePartialAllocPages& s) {
    absl::Format(&sink, "SetReleasePartialAllocPages{.value=%v}", s.value);
  }
};

struct SetHpaaSubrelease {
  bool value;

  void Perform(State& state) const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink, const SetHpaaSubrelease& s) {
    absl::Format(&sink, "SetHpaaSubrelease{.value=%v}", s.value);
  }
};

struct SetSubreleaseUnbackedHugepages {
  bool value;

  void Perform(State& state) const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink,
                            const SetSubreleaseUnbackedHugepages& s) {
    absl::Format(&sink, "SetSubreleaseUnbackedHugepages{.value=%v}", s.value);
  }
};

struct SetTrackBrokenHugepages {
  bool value;

  void Perform(State& state) const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink, const SetTrackBrokenHugepages& s) {
    absl::Format(&sink, "SetTrackBrokenHugepages{.value=%v}", s.value);
  }
};

struct SetPreserveDonatedOnCollapse {
  bool value;

  void Perform(State& state) const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink, const SetPreserveDonatedOnCollapse& s) {
    absl::Format(&sink, "SetPreserveDonatedOnCollapse{.value=%v}", s.value);
  }
};

struct SetReleaseSucceeds {
  bool value;

  void Perform(State& state) const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink, const SetReleaseSucceeds& s) {
    absl::Format(&sink, "SetReleaseSucceeds{.value=%v}", s.value);
  }
};

struct SetCollapseSucceeds {
  bool value;

  void Perform(State& state) const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink, const SetCollapseSucceeds& s) {
    absl::Format(&sink, "SetCollapseSucceeds{.value=%v}", s.value);
  }
};

struct SetHugeRegionAdaptiveRelease {
  bool value;

  void Perform(State& state) const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink, const SetHugeRegionAdaptiveRelease& s) {
    absl::Format(&sink, "SetHugeRegionAdaptiveRelease{.value=%v}", s.value);
  }
};

struct SetAllocateSucceeds {
  bool value;

  void Perform(State& state) const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink, const SetAllocateSucceeds& s) {
    absl::Format(&sink, "SetAllocateSucceeds{.value=%v}", s.value);
  }
};

struct SetBackAllocations {
  bool value;

  void Perform(State& state) const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink, const SetBackAllocations& s) {
    absl::Format(&sink, "SetBackAllocations{.value=%v}", s.value);
  }
};

struct SetBackSizeThresholdBytes {
  int32_t value;

  void Perform(State& state) const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink, const SetBackSizeThresholdBytes& s) {
    absl::Format(&sink, "SetBackSizeThresholdBytes{.value=%v}", s.value);
  }
};

struct ResetSubreleaseIntervals {
  void Perform(State& state) const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink, const ResetSubreleaseIntervals&) {
    sink.Append("ResetSubreleaseIntervals{}");
  }
};

struct SetEnableUnfilteredCollapse {
  bool value;

  void Perform(State& state) const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink, const SetEnableUnfilteredCollapse& s) {
    absl::Format(&sink, "SetEnableUnfilteredCollapse{.value=%v}", s.value);
  }
};

struct SetReleaseMaxFillerPages {
  bool value;

  void Perform(State& state) const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink, const SetReleaseMaxFillerPages& s) {
    absl::Format(&sink, "SetReleaseMaxFillerPages{.value=%v}", s.value);
  }
};

struct SetPreferBackedFillerPages {
  bool value;

  void Perform(State& state) const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink, const SetPreferBackedFillerPages& s) {
    absl::Format(&sink, "SetPreferBackedFillerPages{.value=%v}", s.value);
  }
};

struct SetFillerPreferReleasedOverDonated {
  bool value;

  void Perform(State& state) const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink,
                            const SetFillerPreferReleasedOverDonated& s) {
    absl::Format(&sink, "SetFillerPreferReleasedOverDonated{.value=%v}",
                 s.value);
  }
};

struct SetCollapseReleasedHugepages {
  bool value;

  void Perform(State& state) const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink, const SetCollapseReleasedHugepages& s) {
    absl::Format(&sink, "SetCollapseReleasedHugepages{.value=%v}", s.value);
  }
};

struct SetMadvNoHugepageHugeRegions {
  bool value;

  void Perform(State& state) const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink, const SetMadvNoHugepageHugeRegions& s) {
    absl::Format(&sink, "SetMadvNoHugepageHugeRegions{.value=%v}", s.value);
  }
};

struct SetReobserveHugepageBacked {
  bool value;

  void Perform(State& state) const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink, const SetReobserveHugepageBacked& s) {
    absl::Format(&sink, "SetReobserveHugepageBacked{.value=%v}", s.value);
  }
};

// Sets what FakePageFlags and FakeResidency report for every tracker that the
// next treatments scan.
struct UpdateBitmaps {
  bool hugepage_backed_set;
  bool hugepage_backed_val;
  uint16_t unbacked_bitmap_val;
  uint16_t swapped_bitmap_val;
  uint16_t stale_bitmap_val;

  void Perform(State& state) const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink, const UpdateBitmaps& u) {
    absl::Format(&sink,
                 "UpdateBitmaps{.hugepage_backed_set=%v, "
                 ".hugepage_backed_val=%v, .unbacked_bitmap_val=%d, "
                 ".swapped_bitmap_val=%d, .stale_bitmap_val=%d}",
                 u.hugepage_backed_set, u.hugepage_backed_val,
                 u.unbacked_bitmap_val, u.swapped_bitmap_val,
                 u.stale_bitmap_val);
  }
};

// While pages > 0, every allocation's ShrinkToUsageLimit releases at least
// that many pages, breaking hugepages, from inside the allocation, as
// production does when over the memory limit.
struct SetUsageLimitPressure {
  uint16_t pages;

  void Perform(State& state) const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink, const SetUsageLimitPressure& s) {
    absl::Format(&sink, "SetUsageLimitPressure{.pages=%v}", s.pages);
  }
};

struct SetMinFreePagesToBreakDenseHugepage {
  uint16_t pages;

  void Perform(State& state) const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink,
                            const SetMinFreePagesToBreakDenseHugepage& s) {
    absl::Format(&sink, "SetMinFreePagesToBreakDenseHugepage{.pages=%v}",
                 s.pages);
  }
};

struct SetMinFreePagesToBreakSparseHugepage {
  uint16_t pages;

  void Perform(State& state) const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink,
                            const SetMinFreePagesToBreakSparseHugepage& s) {
    absl::Format(&sink, "SetMinFreePagesToBreakSparseHugepage{.pages=%v}",
                 s.pages);
  }
};

struct SetMaxFreePagesToCollapseDenseHugepage {
  uint16_t pages;

  void Perform(State& state) const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink,
                            const SetMaxFreePagesToCollapseDenseHugepage& s) {
    absl::Format(&sink, "SetMaxFreePagesToCollapseDenseHugepage{.pages=%v}",
                 s.pages);
  }
};

struct SetMaxFreePagesToCollapseSparseHugepage {
  uint16_t pages;

  void Perform(State& state) const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink,
                            const SetMaxFreePagesToCollapseSparseHugepage& s) {
    absl::Format(&sink, "SetMaxFreePagesToCollapseSparseHugepage{.pages=%v}",
                 s.pages);
  }
};

struct SetSubreleaseOrderByAllocationTime {
  bool value;

  void Perform(State& state) const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink,
                            const SetSubreleaseOrderByAllocationTime& s) {
    absl::Format(&sink, "SetSubreleaseOrderByAllocationTime{.value=%v}",
                 s.value);
  }
};

struct SetRoundEnormousAllocsToHugepage {
  bool value;

  void Perform(State& state) const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink,
                            const SetRoundEnormousAllocsToHugepage& s) {
    absl::Format(&sink, "SetRoundEnormousAllocsToHugepage{.value=%v}", s.value);
  }
};

struct Instruction;

template <typename Sink>
void AbslStringify(Sink& sink, const Instruction& i);

struct ReentrantSubprogram {
  std::vector<Instruction> subprogram;

  void Perform(State& state) const;
};

using ParamOp = std::variant<
    ResetSubreleaseIntervals, SetFillerSkipSubreleaseShortInterval,
    SetFillerSkipSubreleaseLongInterval,
    SetFillerSkipSubreleaseColdShortInterval,
    SetFillerSkipSubreleaseColdLongInterval, SetReleasePartialAllocPages,
    SetHpaaSubrelease, SetSubreleaseUnbackedHugepages, SetTrackBrokenHugepages,
    SetPreserveDonatedOnCollapse, SetReleaseSucceeds, SetCollapseSucceeds,
    SetHugeRegionAdaptiveRelease, SetAllocateSucceeds, SetBackAllocations,
    SetBackSizeThresholdBytes, ReentrantSubprogram, SetEnableUnfilteredCollapse,
    SetReleaseMaxFillerPages, SetPreferBackedFillerPages,
    SetFillerPreferReleasedOverDonated, SetCollapseReleasedHugepages,
    SetMadvNoHugepageHugeRegions, SetReobserveHugepageBacked, UpdateBitmaps,
    SetUsageLimitPressure, SetMinFreePagesToBreakDenseHugepage,
    SetMinFreePagesToBreakSparseHugepage,
    SetMaxFreePagesToCollapseDenseHugepage,
    SetMaxFreePagesToCollapseSparseHugepage, SetSubreleaseOrderByAllocationTime,
    SetRoundEnormousAllocsToHugepage>;

template <typename Sink>
void AbslStringify(Sink& sink, const ParamOp& p) {
  std::visit([&](auto&& arg) { AbslStringify(sink, arg); }, p);
}

struct ChangeParam {
  ParamOp op;

  void Perform(State& state) const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink, const ChangeParam& c) {
    absl::Format(&sink, "ChangeParam{.op=%v}", c.op);
  }
};

using InstructionVariant =
    std::variant<Alloc, Dealloc, ReleasePages, ReleasePagesBreakingHugepages,
                 GatherStatsPbtxt, PrintStats, GatherSpanStats, TreatTrackers,
                 AdvanceClock, ChangeParam>;

template <typename Sink>
void AbslStringify(Sink& sink, const InstructionVariant& v) {
  std::visit([&](auto&& arg) { AbslStringify(sink, arg); }, v);
}

struct Instruction {
  InstructionVariant instr;

  void Perform(State& state) const;

  template <typename Sink>
  friend void AbslStringify(Sink& sink, const Instruction& i) {
    absl::Format(&sink, "Instruction{.instr=%v}", i.instr);
  }
};

template <typename Sink>
void AbslStringify(Sink& sink, const ReentrantSubprogram& r) {
  absl::Format(&sink, "ReentrantSubprogram{.subprogram={%s}}",
               absl::StrJoin(r.subprogram, ", ",
                             [](std::string* out, const Instruction& i) {
                               absl::StrAppend(out, i);
                             }));
}

struct SpanInfo {
  AllocationState span;
  size_t objects_per_span;
  AccessDensityPrediction density;
};

struct State {
  explicit State(HugePageAwareAllocatorOptions options)
      : allocator(options), tag(options.tag) {
    allocs.reserve(100000);
    reentrant_stack.reserve(1000);
    output.resize(1 << 20);

    allocator.forwarder().lock_dropped_callback_ = [this]() {
      OnLockDropped();
    };
    allocator.forwarder().shrink_callback_ = [this](Length n) {
      OnShrinkToUsageLimit(n);
    };
  }

  // Releases usage_limit_pressure pages from inside the allocation in
  // progress, as production's ShrinkToUsageLimit does over the memory limit.
  void OnShrinkToUsageLimit(Length n) {
    pageheap_lock.AssertHeld();
    // The release may drop pageheap_lock and run further allocations; those
    // must not nest another release.
    if (usage_limit_pressure == Length(0) || in_usage_limit_release) {
      return;
    }
    in_usage_limit_release = true;
    pending_alloc = n;
    const Length released = allocator.ReleaseAtLeastNPagesBreakingHugepages(
        usage_limit_pressure, PageReleaseReason::kSoftLimitExceeded);
    pending_alloc = Length(0);
    // Accounted as ReleasePagesBreakingHugepages::Perform does.
    expected_stats.total += released;
    expected_stats.soft_limit_exceeded += released;
    in_usage_limit_release = false;
  }

  // Checks the allocator's accounting and runs the next queued reentrant
  // subprogram, if any.  Invoked by the forwarder and the residency fakes
  // wherever the allocator has dropped pageheap_lock around a system call.
  void OnLockDropped() {
    if (tcmalloc::tcmalloc_internal::pageheap_lock.IsHeld()) {
      // This permits a slight degree of nondeterminism when linked against
      // TCMalloc for the real memory allocator, as a background thread could
      // also be holding the lock.  Nevertheless, HPAA doesn't make it clear
      // when we are releasing with/without the pageheap_lock.
      //
      // TODO(b/73749855): When all release paths unconditionally release the
      // lock, remove this check and take the lock for an instant to ensure it
      // can be taken.
      return;
    }

    // Another thread could take the lock here whether or not a subprogram
    // does, so the accounting must be consistent at every drop.
    ++lock_drops;
    CheckInvariants();
    --lock_drops;

    if (reentrant_stack.empty()) {
      return;
    }

    if (depth >= 5) {
      return;
    }

    absl::Span<const Instruction> ops = reentrant_stack.back();
    reentrant_stack.pop_back();

    depth++;
    reentrant_runs++;
    // The instruction that dropped the lock may still be inside a
    // PageHeapSpinLockHolder, whose AllocationGuard would otherwise abort
    // the fuzzer's own bookkeeping (live_ranges) in the subprogram.
    ScopedAllocationAllow allow;
    RunInstructions(ops);
    depth--;
  }

  void RunInstructions(absl::Span<const Instruction> instrs) {
    for (const auto& instruction_wrapper : instrs) {
      instruction_wrapper.Perform(*this);
      CheckInvariants();
    }
  }

  void Delete(const SpanInfo& span_info) {
    const Range r = span_info.span.r;
    allocated -= r.n;
    // A donated span longer than a hugepage came straight from HugeCache, with
    // its tail on a hugepage the filler tracks.  Delete returns the whole
    // hugepages to HugeCache, which may unback them with pageheap_lock
    // dropped, before returning the tail to the filler (see
    // HugePageAwareAllocator::Delete).
    const bool tail_tracked = span_info.span.donated && r.n > kPagesPerHugePage;
    if (tail_tracked) {
      tails_in_flight.push_back(r.n % kPagesPerHugePage);
    }
    {
      PageHeapSpinLockHolder l;
      allocator.Delete(span_info.span,
                       {.objects_per_span = span_info.objects_per_span,
                        .density = span_info.density});
    }
    if (tail_tracked) {
      tails_in_flight.pop_back();
    }
  }

  void CheckInvariants() {
    BackingStats stats;
    PageReleaseStats release_stats;
    BackingStats filler_stats;
    HugeLength donated;
    Length abandoned;
    HugeLength reused_broken;
    HugeLength regions_free_backed;
    BackingStats regions_stats;
    {
      PageHeapSpinLockHolder l;
      stats = allocator.stats();
      release_stats = allocator.GetReleaseStats();
      filler_stats = allocator.FillerStats();
      donated = allocator.DonatedHugePages();
      abandoned = allocator.AbandonedPages();
      reused_broken = allocator.ReusedBrokenHugePages();
      regions_free_backed = allocator.RegionsFreeBacked();
      regions_stats = allocator.RegionsStats();
    }
    TC_CHECK_EQ(release_stats, expected_stats);
    TC_CHECK_EQ(live_ranges.size(), allocs.size());
    // Everything not free or unmapped is held by a live span, except for
    // pages whose release is in flight.
    TC_CHECK_GE(stats.system_bytes, stats.free_bytes + stats.unmapped_bytes);
    const size_t used =
        stats.system_bytes - stats.free_bytes - stats.unmapped_bytes;
    const size_t expected_used =
        allocated.in_bytes() +
        allocator.forwarder().pending_release_.in_bytes() +
        allocator.forwarder().pending_back_.in_bytes();
    TC_CHECK_GE(used, expected_used);
    // A tracker emptied by a reentrant free while a treatment or release still
    // pins it is parked off every list until that operation finishes, so its
    // hugepage is neither free nor unmapped in stats until then.  Only a
    // subprogram can free from inside such an operation.  The filler also
    // takes a hugepage it is retiring off the free and unmapped counts before
    // it drops the lock to unback the remainder.
    const bool mid_operation = depth > 0 || lock_drops > 0;
    if (!mid_operation) {
      // HugeRegionSet::ReleasePages subtracts unbacked hugepages from
      // free_backed_count_ only when the sweep returns, so check the bound
      // once any in-flight operation has finished.
      TC_CHECK_LE(regions_free_backed.in_bytes(), regions_stats.free_bytes);
      CheckReleasedPagesNonResident();
    }
    auto parked_only = [&](size_t over) {
      return over == 0 || (mid_operation && over % kHugePageSize == 0);
    };
    // `over` is what the allocator counts as used beyond the live spans and
    // the pending releases and backs.  Besides parked trackers, each Delete
    // in flight may hold its span's tail: Delete returns the whole hugepages
    // to HugeCache, which may unback them with pageheap_lock dropped, before
    // it returns the tail to the filler, so the tail reads as used until then.
    // A subprogram can interrupt several nested Deletes, and which of them
    // have reached the filler is not observable from here, so accept any
    // subset of tails_in_flight, with the remainder explained by parked
    // trackers.
    auto explained = [&](size_t over) {
      const size_t n = tails_in_flight.size();
      for (size_t mask = 0; mask < (size_t{1} << n); ++mask) {
        Length held;
        for (size_t i = 0; i < n; ++i) {
          if (mask & (size_t{1} << i)) {
            held += tails_in_flight[i];
          }
        }
        if (over >= held.in_bytes() && parked_only(over - held.in_bytes())) {
          return true;
        }
      }
      return false;
    };
    size_t over = used - expected_used;
    // Every donated hugepage is a tracker the filler counts, and abandoned
    // pages are the donor's share of a donated hugepage.  A donated tracker
    // that empties leaves the filler's count in HandleFullyFreedTracker, but
    // ReleaseHugepage fixes the donation telemetry only once the filler hands
    // the tracker back: after the unback it drops pageheap_lock for, or, when
    // a treatment still pins it, once the pinning operation drains it.  Such
    // a hugepage is meanwhile neither free nor unmapped, so it is counted in
    // pending_release_ while its unback is in flight and in `over` otherwise;
    // both are zero outside any operation, where the bound is exact.
    const size_t retiring =
        over + allocator.forwarder().pending_release_.in_bytes();
    TC_CHECK_LE(donated.in_bytes(), filler_stats.system_bytes + retiring,
                "%v %v", filler_stats.system_bytes, retiring);
    TC_CHECK_LE(reused_broken.in_bytes(), filler_stats.system_bytes + retiring,
                "%v %v", filler_stats.system_bytes, retiring);
    TC_CHECK_LE(abandoned, donated.in_pages());
    if (pending_alloc == Length(0)) {
      TC_CHECK(explained(over), "%v", over);
      return;
    }
    // An allocation's usage-limit release is running.  The allocation is not
    // yet in `allocated`, and holds either the range it carved out but has
    // not yet returned (Finalize) or a whole hugepage taken from HugeCache
    // but not yet contributed to the filler (RefillFiller).
    const size_t range = pending_alloc.in_bytes();
    TC_CHECK((over >= range && explained(over - range)) ||
                 (over >= kHugePageSize && explained(over - kHugePageSize)),
             "%v %v", over, range);
  }

  // Every page marked in a tracker's released_by_page() bitmap must be
  // non-resident in the forwarder (unbacked by ReleasePages or reported
  // unbacked by Residency, and not since re-backed by Back or CollapsePages).
  void CheckReleasedPagesNonResident() {
    PageHeapSpinLockHolder l;
    allocator.forwarder().ForEachTracker(
        [&](HugePage hp, const PageTracker* pt) ABSL_EXCLUSIVE_LOCKS_REQUIRED(
            pageheap_lock) {
          const PageId first = hp.first_page();
          pt->released_by_page().ForEachSet(0, [&](size_t i) {
            TC_CHECK(!allocator.forwarder().IsPageResident(first + Length(i)),
                     "%v", first + Length(i));
          });
        });
  }

  // Marks every TCMalloc page whose native pages are all set in
  // `unbacked_bitmap` as non-resident in the forwarder, matching what
  // HugePageUnbackedTrackerTreatment::Treat() observes for `addr`.
  void MarkUnbackedBitmapPagesNonResident(const void* addr) {
    const HugePage hp = HugePageContaining(PageIdContaining(addr));
    const size_t pages_per_huge_page = kHugePageSize / GetPageSize();
    const PageBitmap scaled = Scale<kPagesPerHugePage.raw_num()>(
        unbacked_bitmap, pages_per_huge_page, ReductionOp::kAll);
    scaled.ForEachSet(0, [&](size_t i) {
      allocator.forwarder().MarkPagesNonResident(
          Range(hp.first_page() + Length(i), Length(1)));
    });
  }

  HugePageAwareAllocator<FakeStaticForwarderWithUnback> allocator;
  const MemoryTag tag;
  FakePageFlags pageflags{*this};
  FakeResidency residency{*this};
  std::optional<bool> is_hugepage_backed = true;
  Bitmap<kMaxResidencyBits> unbacked_bitmap;
  Bitmap<kMaxResidencyBits> swapped_bitmap;
  Bitmap<kMaxResidencyBits> stale_bitmap;
  std::vector<SpanInfo> allocs;
  // Live spans keyed by first page index, for overlap checks.
  std::map<PageId, Length> live_ranges;
  Length allocated;
  PageReleaseStats expected_stats;
  // Usage-limit release nested in allocations (SetUsageLimitPressure and
  // FakeStaticForwarderWithUnback::ShrinkToUsageLimit).  pending_alloc is the
  // length of the allocation whose release is in progress.
  Length usage_limit_pressure;
  bool in_usage_limit_release = false;
  Length pending_alloc;
  std::vector<absl::Span<const Instruction>> reentrant_stack;
  int depth = 0;
  // Nonzero while CheckInvariants runs from a callback the allocator invoked
  // with pageheap_lock dropped, before any subprogram.
  int lock_drops = 0;
  // Tails of donated spans longer than a hugepage whose Delete is in
  // progress; outer entries belong to Deletes a reentrant subprogram
  // interrupted.  Bounded by the subprogram depth.
  std::vector<Length> tails_in_flight;
  // Bumped whenever a reentrant subprogram runs, so an operation can tell
  // whether other instructions interleaved with it.
  size_t reentrant_runs = 0;
  bool treating_trackers = false;
  std::string output;
};

PageFlagsBase::PageFlagsBitmaps FakePageFlags::GetSinglePageBitmaps(
    const void* addr) {
  state_.OnLockDropped();
  return {.stale = state_.stale_bitmap, .status = absl::StatusCode::kOk};
}

std::optional<bool> FakePageFlags::IsHugepageBacked(const void* addr) {
  state_.OnLockDropped();
  return state_.is_hugepage_backed;
}

Residency::SinglePageBitmaps FakeResidency::GetUnbackedAndSwappedBitmaps(
    const void* addr) {
  state_.OnLockDropped();
  state_.MarkUnbackedBitmapPagesNonResident(addr);
  return {state_.unbacked_bitmap, state_.swapped_bitmap, absl::StatusCode::kOk};
}

void ChangeParam::Perform(State& state) const {
  std::visit([&](const auto& o) { o.Perform(state); }, op);
}

void Instruction::Perform(State& state) const {
  std::visit([&](const auto& i) { i.Perform(state); }, instr);
}

constexpr size_t kMaxAllocPages =
    HugeRegion::size().in_pages().raw_num() + 4 * kPagesPerHugePage.raw_num();

void Alloc::Perform(State& state) const {
  Length len(std::clamp<size_t>(length, 1, kMaxAllocPages));
  size_t num_obj = std::max<size_t>(num_objects, 1);
  size_t object_size = len.in_bytes() / num_obj;
  const Length align(
      use_aligned
          ? std::clamp<size_t>(alignment, 1, kPagesPerHugePage.raw_num() - 1)
          : 1);
  AccessDensityPrediction density = dense ? AccessDensityPrediction::kDense
                                          : AccessDensityPrediction::kSparse;

  if (object_size > kMaxSize || align > Length(1) ||
      len > kPagesPerHugePage / 2) {
    // Truncate to a single object.
    num_obj = 1;
    // TODO(b/283843066): Revisit this once we have fluid partitioning.
    density = AccessDensityPrediction::kSparse;
  } else if (!SizeMap::IsValidSizeClass(object_size, len, kMinObjectsToMove)) {
    // This is an invalid size class, so skip it.
    return;
  } else if (density == AccessDensityPrediction::kDense) {
    len = Length(1);
  }

  // Allocation is too big for filler if we try to allocate >
  // kPagesPerHugePage / 2 run of pages. The allocations may go to HugeRegion
  // and that might lead to donations with kSparse density.
  if (len > kPagesPerHugePage / 2) {
    density = AccessDensityPrediction::kSparse;
  }

  SpanAllocInfo alloc_info = {.objects_per_span = num_obj, .density = density};
  TC_CHECK(density == AccessDensityPrediction::kSparse || len == Length(1));
  BackingStats before_stats;
  {
    PageHeapSpinLockHolder l;
    before_stats = state.allocator.stats();
  }
  const size_t before_backed =
      before_stats.system_bytes - before_stats.unmapped_bytes;
  const size_t runs_before = state.reentrant_runs;
  state.allocator.forwarder().clear_last_may_have_grown();

  AllocationState s = use_aligned
                          ? state.allocator.NewAligned(len, align, alloc_info)
                          : state.allocator.New(len, alloc_info);
  if (!s) {
    return;
  }
  TC_CHECK_EQ(s.r.n, state.allocator.AllocatedPages(len));
  TC_CHECK(GetMemoryTag(s.r.p.start_addr()) == state.tag);
  if (align > Length(1)) {
    // NewAligned requires a power-of-two alignment; honor the largest one the
    // fuzzed value implies.
    size_t pow2 = absl::bit_ceil(align.raw_num());
    TC_CHECK_EQ(s.r.p.index() % pow2, 0);
  }

  // The span is disjoint from every live span.
  const PageId first = s.r.p;
  const PageId end = first + s.r.n;
  auto next = state.live_ranges.lower_bound(first);
  TC_CHECK(next == state.live_ranges.end() || next->first >= end);
  if (next != state.live_ranges.begin()) {
    const auto prev = std::prev(next);
    TC_CHECK_LE(prev->first + prev->second, first);
  }
  state.live_ranges.emplace(first, s.r.n);

  // A subprogram run while backing the span may have grown the heap itself.
  if (runs_before == state.reentrant_runs &&
      !state.allocator.forwarder().last_may_have_grown()) {
    BackingStats after_stats;
    {
      PageHeapSpinLockHolder l;
      after_stats = state.allocator.stats();
    }
    const size_t after_backed =
        after_stats.system_bytes - after_stats.unmapped_bytes;
    TC_CHECK_LE(after_backed, before_backed);
  }

  state.allocs.push_back(SpanInfo{s, num_obj, density});
  state.allocated += s.r.n;
}

void Dealloc::Perform(State& state) const {
  if (state.allocs.empty()) {
    return;
  }

  const size_t pos = index % state.allocs.size();
  std::swap(state.allocs[pos], state.allocs.back());

  SpanInfo span_info = state.allocs.back();
  state.allocs.pop_back();
  TC_CHECK_EQ(state.live_ranges.erase(span_info.span.r.p), 1);
  state.Delete(span_info);
}

void ReleasePages::Perform(State& state) const {
  const Length desired_len(desired);
  const PageReleaseReason reason =
      release_memory_to_system ? PageReleaseReason::kReleaseMemoryToSystem
                               : PageReleaseReason::kProcessBackgroundActions;
  Length released;
  PageReleaseStats actual_stats;
  {
    PageHeapSpinLockHolder l;
    released = state.allocator.ReleaseAtLeastNPages(desired_len, reason);
    actual_stats = state.allocator.GetReleaseStats();
  }

  state.expected_stats.total += released;
  if (reason == PageReleaseReason::kReleaseMemoryToSystem) {
    state.expected_stats.release_memory_to_system += released;
  } else {
    state.expected_stats.process_background_actions += released;
  }

  TC_CHECK_EQ(actual_stats, state.expected_stats);
}

void ReleasePagesBreakingHugepages::Perform(State& state) const {
  const Length desired_len(desired);
  const PageReleaseReason reason = soft_limit_exceeded
                                       ? PageReleaseReason::kSoftLimitExceeded
                                       : PageReleaseReason::kHardLimitExceeded;
  Length released;
  size_t releasable_bytes;
  PageReleaseStats actual_stats;
  // If we might run other operations when we simulate the lock being
  // released, we might not get the results we expected.  Nested in another
  // operation (depth > 0), releasable_bytes also counts trackers that
  // operation has pinned or is collapsing, which this release cannot select.
  const bool reentrant_was_pending =
      state.depth > 0 || !state.reentrant_stack.empty();
  {
    PageHeapSpinLockHolder l;
    releasable_bytes = state.allocator.FillerStats().free_bytes +
                       state.allocator.RegionsFreeBacked().in_bytes() +
                       state.allocator.CacheStats().free_bytes;
    released = state.allocator.ReleaseAtLeastNPagesBreakingHugepages(
        desired_len, reason);
    actual_stats = state.allocator.GetReleaseStats();
  }

  if (state.allocator.forwarder().release_succeeds() &&
      !reentrant_was_pending) {
    const size_t min_released =
        std::min(desired_len.in_bytes(), releasable_bytes);
    EXPECT_GE(released.in_bytes(), min_released);
  } else {
    // TODO(b/271282540):  This is not strict equality due to
    // HugePageFiller's unmapping_unaccounted_ state.  Narrow this bound.
    TC_CHECK_GE(released.in_bytes(), 0);
  }

  state.expected_stats.total += released;
  if (reason == PageReleaseReason::kSoftLimitExceeded) {
    state.expected_stats.soft_limit_exceeded += released;
  } else {
    state.expected_stats.hard_limit_exceeded += released;
  }

  TC_CHECK_EQ(actual_stats, state.expected_stats);
}

void GatherStatsPbtxt::Perform(State& state) const {
  Printer p(&state.output[0], state.output.size());
  {
    PbtxtRegion region(p, kTop);
    state.allocator.PrintInPbtxt(region, state.pageflags);
  }
  CHECK_LE(p.SpaceRequired(), state.output.size());
}

void PrintStats::Perform(State& state) const {
  Printer p(&state.output[0], state.output.size());
  state.allocator.Print(p, everything, state.pageflags);
}

void GatherSpanStats::Perform(State& state) const {
  SmallSpanStats small;
  LargeSpanStats large;
  PageHeapSpinLockHolder l;
  state.allocator.GetSmallSpanStats(&small);
  state.allocator.GetLargeSpanStats(&large);
}

void AdvanceClock::Perform(State& state) const {
  state.allocator.forwarder().AdvanceClock(
      std::clamp(amount, absl::ZeroDuration(), absl::Hours(1)));
}

void TreatTrackers::Perform(State& state) const {
  // Treatment drops pageheap_lock around collapse and VMA naming, so a
  // reentrant subprogram could start a second treatment.  Production runs
  // treatment from a single background thread, and nested treatments would
  // clear each other's DontFreeTracker bits, so never nest them.
  // TODO(b/565392619): Fuzz concurrent treatments once tracker state survives
  // multiple treatment threads.
  if (state.treating_trackers) {
    return;
  }
  state.treating_trackers = true;
  state.allocator.TreatHugepageTrackers(enable_collapse, &state.pageflags,
                                        &state.residency);
  state.treating_trackers = false;
}

void ResetSubreleaseIntervals::Perform(State& state) const {
  auto& forwarder = state.allocator.forwarder();
  forwarder.filler_skip_subrelease_short_interval.set(absl::ZeroDuration());
  forwarder.filler_skip_subrelease_long_interval.set(absl::ZeroDuration());
  forwarder.filler_skip_subrelease_cold_short_interval.set(
      absl::ZeroDuration());
  forwarder.filler_skip_subrelease_cold_long_interval.set(absl::ZeroDuration());
}

void SetFillerSkipSubreleaseShortInterval::Perform(State& state) const {
  state.allocator.forwarder().filler_skip_subrelease_short_interval.set(
      absl::Nanoseconds(duration_ns));
}

void SetFillerSkipSubreleaseLongInterval::Perform(State& state) const {
  state.allocator.forwarder().filler_skip_subrelease_long_interval.set(
      absl::Nanoseconds(duration_ns));
}

void SetFillerSkipSubreleaseColdShortInterval::Perform(State& state) const {
  state.allocator.forwarder().filler_skip_subrelease_cold_short_interval.set(
      absl::Nanoseconds(duration_ns));
}

void SetFillerSkipSubreleaseColdLongInterval::Perform(State& state) const {
  state.allocator.forwarder().filler_skip_subrelease_cold_long_interval.set(
      absl::Nanoseconds(duration_ns));
}

void SetReleasePartialAllocPages::Perform(State& state) const {
  state.allocator.forwarder().release_partial_alloc_pages.set(
      value ? ReleasePartialAllocPages::kEnabled
            : ReleasePartialAllocPages::kDisabled);
}

void SetHpaaSubrelease::Perform(State& state) const {
  state.allocator.forwarder().hpaa_subrelease.set(value);
}

void SetSubreleaseUnbackedHugepages::Perform(State& state) const {
  state.allocator.forwarder().subrelease_unbacked_hugepages.set(
      value ? SubreleaseUnbackedMode::kEnabled
            : SubreleaseUnbackedMode::kDisabled);
}

void SetTrackBrokenHugepages::Perform(State& state) const {
  state.allocator.forwarder().track_broken_hugepages.set(
      value ? TrackBrokenHugepages::kEnabled : TrackBrokenHugepages::kDisabled);
}

void SetPreserveDonatedOnCollapse::Perform(State& state) const {
  state.allocator.forwarder().preserve_donated_on_collapse.set(
      value ? PreserveDonatedOnCollapse::kEnabled
            : PreserveDonatedOnCollapse::kDisabled);
}

void SetReleaseSucceeds::Perform(State& state) const {
  state.allocator.forwarder().set_release_succeeds(value);
}

void SetCollapseSucceeds::Perform(State& state) const {
  state.allocator.forwarder().set_collapse_succeeds(value);
}

void SetHugeRegionAdaptiveRelease::Perform(State& state) const {
  state.allocator.forwarder().huge_region_adaptive_release.set(
      value ? HugeRegionAdaptiveRelease::kEnabled
            : HugeRegionAdaptiveRelease::kDisabled);
}

void SetAllocateSucceeds::Perform(State& state) const {
  state.allocator.forwarder().allocate_succeeds_ = value;
}

void SetBackAllocations::Perform(State& state) const {
  state.allocator.forwarder().back_small_allocations.set(value);
}

void SetBackSizeThresholdBytes::Perform(State& state) const {
  state.allocator.forwarder().back_size_threshold_bytes.set(value);
}

void ReentrantSubprogram::Perform(State& state) const {
  state.reentrant_stack.push_back(subprogram);
}

void SetEnableUnfilteredCollapse::Perform(State& state) const {
  state.allocator.forwarder().enable_unfiltered_collapse.set(
      value ? EnableUnfilteredCollapse::kEnabled
            : EnableUnfilteredCollapse::kDisabled);
}

void SetReleaseMaxFillerPages::Perform(State& state) const {
  state.allocator.forwarder().release_max_filler_pages.set(value);
}

void SetPreferBackedFillerPages::Perform(State& state) const {
  state.allocator.forwarder().prefer_backed_filler_pages.set(
      value ? PreferBackedPages::kEnabled : PreferBackedPages::kDisabled);
}

void SetFillerPreferReleasedOverDonated::Perform(State& state) const {
  state.allocator.forwarder().filler_prefer_released_over_donated.set(
      value ? PreferReleasedOverDonated::kEnabled
            : PreferReleasedOverDonated::kDisabled);
}

void SetCollapseReleasedHugepages::Perform(State& state) const {
  state.allocator.forwarder().collapse_released_hugepages.set(
      value ? CollapseReleasedHugePages::kEnabled
            : CollapseReleasedHugePages::kDisabled);
}

void SetMadvNoHugepageHugeRegions::Perform(State& state) const {
  state.allocator.forwarder().madvise_cold_regions_nohugepage.set(
      value ? MadviseRegionsNoHugepage::kEnabled
            : MadviseRegionsNoHugepage::kDisabled);
}

void SetReobserveHugepageBacked::Perform(State& state) const {
  state.allocator.forwarder().reobserve_hugepage_backed.set(
      value ? ReobserveHugepageBacked::kEnabled
            : ReobserveHugepageBacked::kDisabled);
}

void SetUsageLimitPressure::Perform(State& state) const {
  state.usage_limit_pressure = Length(pages);
}

void SetMinFreePagesToBreakDenseHugepage::Perform(State& state) const {
  state.allocator.forwarder().min_free_pages_to_break_dense_hugepage.set(
      std::clamp(Length(pages), Length(1), kPagesPerHugePage));
}

void SetMinFreePagesToBreakSparseHugepage::Perform(State& state) const {
  state.allocator.forwarder().min_free_pages_to_break_sparse_hugepage.set(
      std::clamp(Length(pages), Length(1), kPagesPerHugePage));
}

void SetMaxFreePagesToCollapseDenseHugepage::Perform(State& state) const {
  state.allocator.forwarder().max_free_pages_to_collapse_dense_hugepage.set(
      std::min(Length(pages), kPagesPerHugePage));
}

void SetMaxFreePagesToCollapseSparseHugepage::Perform(State& state) const {
  state.allocator.forwarder().max_free_pages_to_collapse_sparse_hugepage.set(
      std::min(Length(pages), kPagesPerHugePage));
}

void SetSubreleaseOrderByAllocationTime::Perform(State& state) const {
  state.allocator.forwarder().subrelease_order_by_allocation_time.set(
      value ? SubreleaseOrderByAllocationTime::kEnabled
            : SubreleaseOrderByAllocationTime::kDisabled);
}

void SetRoundEnormousAllocsToHugepage::Perform(State& state) const {
  state.allocator.forwarder().round_enormous_allocs_to_hugepage.set(
      value ? RoundEnormousAllocsToHugepage::kEnabled
            : RoundEnormousAllocsToHugepage::kDisabled);
}

void UpdateBitmaps::Perform(State& state) const {
  if (hugepage_backed_set) {
    state.is_hugepage_backed = hugepage_backed_val;
  } else {
    state.is_hugepage_backed = std::nullopt;
  }
  if (state.is_hugepage_backed.value_or(false)) {
    state.unbacked_bitmap.Clear();
    state.swapped_bitmap.Clear();
    state.stale_bitmap.Clear();
    return;
  }
  state.unbacked_bitmap = GetBitmap(unbacked_bitmap_val);
  state.swapped_bitmap = GetBitmap(swapped_bitmap_val);
  state.stale_bitmap = GetBitmap(stale_bitmap_val);
}

// Runs instructions, cleans up, and returns the allocator's final release
// stats, which equal the fuzzer's expected_stats.
PageReleaseStats RunHPAA(FuzzHugePageAwareAllocatorOptions fuzz_options,
                         const std::vector<Instruction>& instructions) {
  HugePageAwareAllocatorOptions options =
      static_cast<HugePageAwareAllocatorOptions>(fuzz_options);
  // Use kNormalP1 memory tag only if we have more than one partitions.
  if (kNormalPartitions == 1 && options.tag == MemoryTag::kNormalP1) {
    options.tag = MemoryTag::kNormalP0;
  }

  FakeHugePageStaticForwarder::ResetClock();
  State state(options);
  state.CheckInvariants();
  state.RunInstructions(instructions);

  // Stop recursing, since allocator.Delete below might cause us to "release"
  // more pages to the system.
  state.reentrant_stack.clear();

  // Clean up.
  const PageReleaseStats final_stats = [&] {
    for (auto span_info : state.allocs) {
      state.Delete(span_info);
    }

    PageHeapSpinLockHolder l;
    return state.allocator.GetReleaseStats();
  }();

  TC_CHECK_EQ(state.allocated.in_bytes(), 0);
  TC_CHECK_EQ(final_stats, state.expected_stats);

  // With every span returned, nothing may be left in the filler: every
  // tracker, including any an operation that dropped pageheap_lock had
  // pinned, must have gone back to HugeCache, unwinding the donation and
  // abandonment telemetry with it.
  state.CheckInvariants();
  PageHeapSpinLockHolder l;
  TC_CHECK_EQ(state.allocator.FillerStats().system_bytes, 0);
  TC_CHECK_EQ(state.allocator.DonatedHugePages(), NHugePages(0));
  TC_CHECK_EQ(state.allocator.AbandonedPages(), Length(0));
  TC_CHECK_EQ(state.allocator.ReusedBrokenHugePages(), NHugePages(0));
  // Nor may any region hold a used page; with every span returned, every
  // backed page in a region is on a free, backed hugepage.
  const BackingStats regions = state.allocator.RegionsStats();
  TC_CHECK_EQ(regions.system_bytes,
              regions.free_bytes + regions.unmapped_bytes);
  TC_CHECK_EQ(state.allocator.RegionsFreeBacked().in_bytes(),
              regions.free_bytes);
  return final_stats;
}

// FUZZ_TEST only accepts a property function returning void, so regression
// tests that inspect the final release stats call RunHPAA directly.
void FuzzHPAA(FuzzHugePageAwareAllocatorOptions fuzz_options,
              const std::vector<Instruction>& instructions) {
  RunHPAA(fuzz_options, instructions);
}

auto AnyDuration() { return fuzztest::NonNegative<int64_t>(); }

auto GetHPAADomain() {
  return fuzztest::Map(
      [](MemoryTag tag, HugeRegionUsageOption usage) {
        return FuzzHugePageAwareAllocatorOptions{tag, usage};
      },
      fuzztest::ElementOf({MemoryTag::kSampledOrCold,
                           MemoryTag::kSampledOrColdP1, MemoryTag::kNormalP0,
                           MemoryTag::kNormalP1, MemoryTag::kNormal}),
      fuzztest::ElementOf({HugeRegionUsageOption::kDefault,
                           HugeRegionUsageOption::kUseForAllLargeAllocs}));
}

fuzztest::Domain<Instruction> GetInstructionDomain(int depth);

fuzztest::Domain<ChangeParam> GetChangeParamDomain(int depth) {
  auto base_domain = fuzztest::OneOf(
      fuzztest::Map([](ResetSubreleaseIntervals r) { return ChangeParam{r}; },
                    fuzztest::Arbitrary<ResetSubreleaseIntervals>()),
      fuzztest::Map(
          [](int64_t d) {
            return ChangeParam{SetFillerSkipSubreleaseShortInterval{d}};
          },
          AnyDuration()),
      fuzztest::Map(
          [](int64_t d) {
            return ChangeParam{SetFillerSkipSubreleaseLongInterval{d}};
          },
          AnyDuration()),
      fuzztest::Map(
          [](int64_t d) {
            return ChangeParam{SetFillerSkipSubreleaseColdShortInterval{d}};
          },
          AnyDuration()),
      fuzztest::Map(
          [](int64_t d) {
            return ChangeParam{SetFillerSkipSubreleaseColdLongInterval{d}};
          },
          AnyDuration()),
      fuzztest::Map(
          [](SetReleasePartialAllocPages s) { return ChangeParam{s}; },
          fuzztest::Arbitrary<SetReleasePartialAllocPages>()),
      fuzztest::Map([](SetHpaaSubrelease s) { return ChangeParam{s}; },
                    fuzztest::Arbitrary<SetHpaaSubrelease>()),
      fuzztest::Map(
          [](SetSubreleaseUnbackedHugepages s) { return ChangeParam{s}; },
          fuzztest::Arbitrary<SetSubreleaseUnbackedHugepages>()),
      fuzztest::Map([](SetTrackBrokenHugepages s) { return ChangeParam{s}; },
                    fuzztest::Arbitrary<SetTrackBrokenHugepages>()),
      fuzztest::Map(
          [](SetPreserveDonatedOnCollapse s) { return ChangeParam{s}; },
          fuzztest::Arbitrary<SetPreserveDonatedOnCollapse>()),
      fuzztest::Map([](SetReleaseSucceeds s) { return ChangeParam{s}; },
                    fuzztest::Arbitrary<SetReleaseSucceeds>()),
      fuzztest::Map([](SetCollapseSucceeds s) { return ChangeParam{s}; },
                    fuzztest::Arbitrary<SetCollapseSucceeds>()),
      fuzztest::Map(
          [](SetHugeRegionAdaptiveRelease s) { return ChangeParam{s}; },
          fuzztest::Arbitrary<SetHugeRegionAdaptiveRelease>()),
      fuzztest::Map([](SetAllocateSucceeds s) { return ChangeParam{s}; },
                    fuzztest::Arbitrary<SetAllocateSucceeds>()),
      fuzztest::Map([](SetBackAllocations s) { return ChangeParam{s}; },
                    fuzztest::Arbitrary<SetBackAllocations>()),
      fuzztest::Map([](SetBackSizeThresholdBytes s) { return ChangeParam{s}; },
                    fuzztest::Arbitrary<SetBackSizeThresholdBytes>()),
      fuzztest::Map(
          [](SetEnableUnfilteredCollapse s) { return ChangeParam{s}; },
          fuzztest::Arbitrary<SetEnableUnfilteredCollapse>()),
      fuzztest::Map([](SetReleaseMaxFillerPages s) { return ChangeParam{s}; },
                    fuzztest::Arbitrary<SetReleaseMaxFillerPages>()),
      fuzztest::Map([](SetPreferBackedFillerPages s) { return ChangeParam{s}; },
                    fuzztest::Arbitrary<SetPreferBackedFillerPages>()),
      fuzztest::Map(
          [](SetFillerPreferReleasedOverDonated s) { return ChangeParam{s}; },
          fuzztest::Arbitrary<SetFillerPreferReleasedOverDonated>()),
      fuzztest::Map(
          [](SetCollapseReleasedHugepages s) { return ChangeParam{s}; },
          fuzztest::Arbitrary<SetCollapseReleasedHugepages>()),
      fuzztest::Map(
          [](SetMadvNoHugepageHugeRegions s) { return ChangeParam{s}; },
          fuzztest::Arbitrary<SetMadvNoHugepageHugeRegions>()),
      fuzztest::Map([](SetReobserveHugepageBacked s) { return ChangeParam{s}; },
                    fuzztest::Arbitrary<SetReobserveHugepageBacked>()),
      fuzztest::Map([](UpdateBitmaps u) { return ChangeParam{u}; },
                    fuzztest::Arbitrary<UpdateBitmaps>()),
      // Nonzero pressure makes every allocation release; keep it off half the
      // time and otherwise at most a hugepage so programs stay allocation
      // heavy.
      fuzztest::Map(
          [](uint16_t pages) {
            return ChangeParam{SetUsageLimitPressure{.pages = pages}};
          },
          fuzztest::OneOf(
              fuzztest::Just(uint16_t{0}),
              fuzztest::InRange<uint16_t>(
                  1, static_cast<uint16_t>(kPagesPerHugePage.raw_num())))),
      fuzztest::Map(
          [](uint16_t pages) {
            return ChangeParam{
                SetMinFreePagesToBreakDenseHugepage{.pages = pages}};
          },
          fuzztest::InRange<uint16_t>(
              1, static_cast<uint16_t>(kPagesPerHugePage.raw_num()))),
      fuzztest::Map(
          [](uint16_t pages) {
            return ChangeParam{
                SetMinFreePagesToBreakSparseHugepage{.pages = pages}};
          },
          fuzztest::InRange<uint16_t>(
              1, static_cast<uint16_t>(kPagesPerHugePage.raw_num()))),
      fuzztest::Map(
          [](uint16_t pages) {
            return ChangeParam{
                SetMaxFreePagesToCollapseDenseHugepage{.pages = pages}};
          },
          fuzztest::InRange<uint16_t>(
              0, static_cast<uint16_t>(kPagesPerHugePage.raw_num()))),
      fuzztest::Map(
          [](uint16_t pages) {
            return ChangeParam{
                SetMaxFreePagesToCollapseSparseHugepage{.pages = pages}};
          },
          fuzztest::InRange<uint16_t>(
              0, static_cast<uint16_t>(kPagesPerHugePage.raw_num()))),
      fuzztest::Map(
          [](SetRoundEnormousAllocsToHugepage s) { return ChangeParam{s}; },
          fuzztest::Arbitrary<SetRoundEnormousAllocsToHugepage>()));

  if (depth <= 0) {
    return fuzztest::OneOf(
        base_domain, fuzztest::Map(
                         [](std::vector<Instruction> v) {
                           return ChangeParam{ReentrantSubprogram{v}};
                         },
                         fuzztest::VectorOf(fuzztest::Just(Instruction{
                                                Alloc{1, 1, 1, false, false}}))
                             .WithSize(0)));
  }

  return fuzztest::OneOf(
      base_domain, fuzztest::Map(
                       [](std::vector<Instruction> v) {
                         return ChangeParam{ReentrantSubprogram{v}};
                       },
                       fuzztest::VectorOf(GetInstructionDomain(depth - 1))));
}

auto GetAllocDomain() {
  constexpr size_t kRegionPages = HugeRegion::size().in_pages().raw_num();
  return fuzztest::Map(
      [](size_t length, size_t num_objects, size_t alignment, bool use_aligned,
         bool dense) {
        return Alloc{.length = length,
                     .num_objects = num_objects,
                     .alignment = alignment,
                     .use_aligned = use_aligned,
                     .dense = dense};
      },
      fuzztest::OneOf(
          fuzztest::InRange<size_t>(1, kPagesPerHugePage.raw_num()),
          fuzztest::InRange<size_t>(1, 4 * kPagesPerHugePage.raw_num()),
          fuzztest::InRange<size_t>(kRegionPages, kMaxAllocPages)),
      fuzztest::Arbitrary<size_t>(), fuzztest::Arbitrary<size_t>(),
      fuzztest::Arbitrary<bool>(), fuzztest::Arbitrary<bool>());
}

fuzztest::Domain<Instruction> GetInstructionDomain(int depth) {
  return fuzztest::OneOf(
      fuzztest::Map([](Alloc a) { return Instruction{a}; }, GetAllocDomain()),
      fuzztest::Map([](Dealloc d) { return Instruction{d}; },
                    fuzztest::Arbitrary<Dealloc>()),
      fuzztest::Map([](ReleasePages r) { return Instruction{r}; },
                    fuzztest::Arbitrary<ReleasePages>()),
      fuzztest::Map(
          [](ReleasePagesBreakingHugepages r) { return Instruction{r}; },
          fuzztest::Arbitrary<ReleasePagesBreakingHugepages>()),
      fuzztest::Map([](GatherStatsPbtxt g) { return Instruction{g}; },
                    fuzztest::Arbitrary<GatherStatsPbtxt>()),
      fuzztest::Map([](PrintStats p) { return Instruction{p}; },
                    fuzztest::Arbitrary<PrintStats>()),
      fuzztest::Map([](GatherSpanStats g) { return Instruction{g}; },
                    fuzztest::Arbitrary<GatherSpanStats>()),
      fuzztest::Map([](TreatTrackers t) { return Instruction{t}; },
                    fuzztest::Arbitrary<TreatTrackers>()),
      fuzztest::Map(
          [](int64_t ns) {
            return Instruction{AdvanceClock{absl::Nanoseconds(ns)}};
          },
          fuzztest::InRange<int64_t>(
              0, absl::ToInt64Nanoseconds(absl::Minutes(10)))),
      fuzztest::Map([](ChangeParam c) { return Instruction{c}; },
                    GetChangeParamDomain(depth)));
}

FUZZ_TEST(HugePageAwareAllocatorTest, FuzzHPAA)
    .WithDomains(GetHPAADomain(),
                 fuzztest::VectorOf(GetInstructionDomain(/*depth=*/5)));

TEST(HugePageAwareAllocatorTest, FuzzHPAARegression) {
  FuzzHugePageAwareAllocatorOptions options;
  options.tag = MemoryTag::kNormal;
  options.use_huge_region_more_often =
      HugeRegionUsageOption::kUseForAllLargeAllocs;

  std::vector<Instruction> instructions;
  instructions.push_back(Instruction{Alloc{
      .length = 255,
      .num_objects = 8025,
      .alignment = 255,
      .use_aligned = true,
      .dense = true,
  }});

  FuzzHPAA(options, instructions);
}

TEST(HugePageAwareAllocatorTest, FuzzHPAARegression2) {
  FuzzHugePageAwareAllocatorOptions options;
  options.tag = MemoryTag::kSampledOrCold;
  options.use_huge_region_more_often =
      HugeRegionUsageOption::kUseForAllLargeAllocs;

  std::vector<Instruction> instructions;
  instructions.push_back(Instruction{Alloc{
      .length = 255,
      .num_objects = 31615,
      .alignment = 255,
      .use_aligned = true,
      .dense = false,
  }});

  FuzzHPAA(options, instructions);
}

TEST(HugePageAwareAllocatorTest, SmallAllocRefillRecordsGrowth) {
  FuzzHPAA(
      FuzzHugePageAwareAllocatorOptions{
          .tag = MemoryTag::kNormal,
          .use_huge_region_more_often =
              HugeRegionUsageOption::kUseForAllLargeAllocs},
      {Instruction{.instr = Alloc{.length = 1,
                                  .num_objects = 1,
                                  .alignment = 1,
                                  .use_aligned = false,
                                  .dense = true}}});
}

// ReleaseAtLeastNPages runs under PageHeapSpinLockHolder, whose
// AllocationGuard outlives the lock drop in UnbackWithoutLock.  A subprogram
// interleaved there must still be able to allocate, both in the allocator under
// test and in the fuzzer's own bookkeeping.
TEST(HugePageAwareAllocatorTest, ReentrantAllocDuringRelease) {
  FuzzHPAA(
      FuzzHugePageAwareAllocatorOptions{
          .tag = MemoryTag::kNormal,
          .use_huge_region_more_often = HugeRegionUsageOption::kDefault},
      {Instruction{.instr = Alloc{.length = 1,
                                  .num_objects = 1,
                                  .alignment = 1,
                                  .use_aligned = false,
                                  .dense = false}},
       Instruction{.instr = Dealloc{.index = 0}},
       Instruction{
           .instr = ChangeParam{.op =
                                    ReentrantSubprogram{
                                        .subprogram = {Instruction{
                                            .instr = Alloc{.length = 1,
                                                           .num_objects = 1,
                                                           .alignment = 1,
                                                           .use_aligned = false,
                                                           .dense = false}}}}}},
       Instruction{.instr = ReleasePages{.desired = 65535,
                                         .release_memory_to_system = true}}});
}

// A span that came straight from HugeCache with slack donated to the filler
// goes back to HugeCache before its tail goes back to the filler.  Once the
// cache is over its limit, that release unbacks with pageheap_lock dropped
// while the donated tracker still counts the tail as used.  Two hugepages
// return to the cache per free, so freeing six spans overflows the initial
// ten-hugepage limit.
TEST(HugePageAwareAllocatorTest, SlackHeldDuringCacheRelease) {
  constexpr int kSpans = 8;
  std::vector<Instruction> instructions;
  instructions.reserve(2 * kSpans);
  for (int i = 0; i < kSpans; ++i) {
    instructions.push_back(Instruction{
        .instr = Alloc{.length = 2 * kPagesPerHugePage.raw_num() - 12,
                       .num_objects = 1,
                       .alignment = 1,
                       .use_aligned = false,
                       .dense = false}});
  }
  for (int i = 0; i < kSpans; ++i) {
    instructions.push_back(Instruction{.instr = Dealloc{.index = 0}});
  }
  FuzzHPAA(
      FuzzHugePageAwareAllocatorOptions{
          .tag = MemoryTag::kNormal,
          .use_huge_region_more_often = HugeRegionUsageOption::kDefault},
      instructions);
}

// Frees the tracker under treatment while collapse has dropped pageheap_lock.
// The tracker must be parked and drained after treatment rather than freed
// under the treatment's feet.
TEST(HugePageAwareAllocatorTest, ReentrantDeallocDuringCollapse) {
  FuzzHPAA(
      FuzzHugePageAwareAllocatorOptions{
          .tag = MemoryTag::kNormal,
          .use_huge_region_more_often = HugeRegionUsageOption::kDefault},
      {Instruction{
           .instr =
               ChangeParam{.op = SetEnableUnfilteredCollapse{.value = true}}},
       Instruction{
           .instr =
               ChangeParam{.op = UpdateBitmaps{.hugepage_backed_set = true,
                                               .hugepage_backed_val = false,
                                               .unbacked_bitmap_val = 0,
                                               .swapped_bitmap_val = 0,
                                               .stale_bitmap_val = 0}}},
       Instruction{.instr = Alloc{.length = 1,
                                  .num_objects = 1,
                                  .alignment = 1,
                                  .use_aligned = false,
                                  .dense = false}},
       Instruction{
           .instr = ChangeParam{.op =
                                    ReentrantSubprogram{
                                        .subprogram = {Instruction{
                                            .instr = Dealloc{.index = 0}}}}}},
       Instruction{.instr = TreatTrackers{.enable_collapse =
                                              EnableCollapse::kEnabled}}});
}

// Sampled trackers are renamed once kRecordInterval has elapsed, with
// pageheap_lock dropped around each SetAnonVmaName.  Free every span while the
// treatment is naming, so the sampled tracker empties under it and must be
// parked, un-named, and drained rather than freed.  The filler samples 1% of
// trackers from a fixed-seed generator, so a few hundred trackers reliably
// include one.
TEST(HugePageAwareAllocatorTest, ReentrantDeallocDuringSampledNaming) {
  constexpr int kAllocs = 400;
  std::vector<Instruction> instructions;
  std::vector<Instruction> free_all;
  for (int i = 0; i < kAllocs; ++i) {
    instructions.push_back(
        Instruction{.instr = Alloc{.length = kPagesPerHugePage.raw_num() / 2,
                                   .num_objects = 1,
                                   .alignment = 1,
                                   .use_aligned = false,
                                   .dense = false}});
    free_all.push_back(Instruction{.instr = Dealloc{.index = 0}});
  }
  instructions.push_back(
      Instruction{.instr = AdvanceClock{.amount = absl::Minutes(6)}});
  instructions.push_back(Instruction{
      .instr = ChangeParam{
          .op = ReentrantSubprogram{.subprogram = std::move(free_all)}}});
  instructions.push_back(Instruction{
      .instr = TreatTrackers{.enable_collapse = EnableCollapse::kDisabled}});

  FuzzHPAA(
      FuzzHugePageAwareAllocatorOptions{
          .tag = MemoryTag::kNormal,
          .use_huge_region_more_often = HugeRegionUsageOption::kDefault},
      instructions);
}

// Allocating from released pages backs the span outside pageheap_lock, after
// the allocator counts it as used but before the fuzzer records it.  Stats
// checks and further allocations interleaved there must still balance.
TEST(HugePageAwareAllocatorTest, ReentrantAllocDuringBack) {
  FuzzHPAA(
      FuzzHugePageAwareAllocatorOptions{
          .tag = MemoryTag::kNormal,
          .use_huge_region_more_often = HugeRegionUsageOption::kDefault},
      {Instruction{.instr =
                       ChangeParam{.op = SetBackAllocations{.value = true}}},
       Instruction{
           .instr =
               ChangeParam{.op = SetBackSizeThresholdBytes{.value = 1 << 20}}},
       Instruction{.instr = Alloc{.length = 1,
                                  .num_objects = 1,
                                  .alignment = 1,
                                  .use_aligned = false,
                                  .dense = false}},
       Instruction{.instr =
                       ReleasePagesBreakingHugepages{
                           .desired = 255, .soft_limit_exceeded = true}},
       Instruction{
           .instr = ChangeParam{.op =
                                    ReentrantSubprogram{
                                        .subprogram = {Instruction{
                                            .instr = Alloc{.length = 1,
                                                           .num_objects = 1,
                                                           .alignment = 1,
                                                           .use_aligned = false,
                                                           .dense = false}}}}}},
       Instruction{.instr = Alloc{.length = 1,
                                  .num_objects = 1,
                                  .alignment = 1,
                                  .use_aligned = false,
                                  .dense = false}}});
}

TEST(HugePageAwareAllocatorTest, b471822138) {
  FuzzHPAA(
      FuzzHugePageAwareAllocatorOptions{
          .tag = MemoryTag::kNormalP0,
          .use_huge_region_more_often = HugeRegionUsageOption::kDefault},
      {Instruction{.instr = Alloc{.length = 15576967129319913528ULL,
                                  .num_objects = 1,
                                  .alignment = 18446744073709551615ULL,
                                  .use_aligned = false,
                                  .dense = false}},
       Instruction{.instr = Alloc{.length = 9223372036854775807ULL,
                                  .num_objects = 0,
                                  .alignment = 1,
                                  .use_aligned = false,
                                  .dense = false}},
       Instruction{.instr = GatherStatsPbtxt{}},
       Instruction{.instr = PrintStats{.everything = true}},
       Instruction{.instr = Dealloc{.index = 18446744073709551615ULL}},
       Instruction{.instr = PrintStats{.everything = true}},
       Instruction{.instr = ReleasePagesBreakingHugepages{
                       .desired = 18446744073709551615ULL,
                       .soft_limit_exceeded = true}}});
}

TEST(HugePageAwareAllocatorTest, b470332457) {
  // Regression found in b/470332457.
  FuzzHPAA(
      FuzzHugePageAwareAllocatorOptions{
          .tag = MemoryTag::kNormalP1,
          .use_huge_region_more_often =
              HugeRegionUsageOption::kUseForAllLargeAllocs},
      {Instruction{.instr = GatherStatsPbtxt{}},
       Instruction{.instr = PrintStats{.everything = false}},
       Instruction{
           .instr = ChangeParam{.op =
                                    SetFillerSkipSubreleaseLongInterval{
                                        .duration_ns = 7795569869804108969}}},
       Instruction{.instr = ReleasePages{.desired = 9223372036854775807,
                                         .release_memory_to_system = false}}});
}

TEST(HugePageAwareAllocatorTest, b509249056) {
  FuzzHPAA(
      FuzzHugePageAwareAllocatorOptions{
          .tag = static_cast<tcmalloc::tcmalloc_internal::MemoryTag>(4),
          .use_huge_region_more_often =
              static_cast<tcmalloc::tcmalloc_internal::HugeRegionUsageOption>(
                  0)},
      {Instruction{ChangeParam{ReentrantSubprogram{
           {Instruction{ReleasePagesBreakingHugepages{1, false}}}}}},
       Instruction{Alloc{15576967129319913528ULL, 1, 18446744073709551615ULL,
                         false, false}},
       Instruction{Alloc{9223372036854775807ULL, 0, 9223372036854775809ULL,
                         false, false}},
       Instruction{GatherStatsPbtxt{}}, Instruction{PrintStats{true}},
       Instruction{Dealloc{18446744073709551615ULL}},
       Instruction{
           ReleasePagesBreakingHugepages{18446744073709551615ULL, true}}});
}

TEST(HugePageAwareAllocatorTest, b552964934) {
  FuzzHPAA(
      FuzzHugePageAwareAllocatorOptions{
          .tag = static_cast<MemoryTag>(255),
          .use_huge_region_more_often = HugeRegionUsageOption::kDefault},
      {Instruction{Alloc{.length = 18446744073709551615ULL,
                         .num_objects = 0,
                         .alignment = 0,
                         .use_aligned = false,
                         .dense = true}},
       Instruction{
           ChangeParam{ReentrantSubprogram{{Instruction{GatherStatsPbtxt{}}}}}},
       Instruction{Alloc{.length = 0,
                         .num_objects = 18446744073709551615ULL,
                         .alignment = 4986272791356442309ULL,
                         .use_aligned = true,
                         .dense = true}},
       Instruction{GatherStatsPbtxt{}},
       Instruction{Alloc{.length = 13048929216474975844ULL,
                         .num_objects = 9223372036854775807ULL,
                         .alignment = 9223372036854775807ULL,
                         .use_aligned = true,
                         .dense = true}},
       Instruction{GatherStatsPbtxt{}},
       Instruction{Dealloc{.index = 16919753808000827841ULL}},
       Instruction{Alloc{.length = 18446744073709551615ULL,
                         .num_objects = 9223372036854775807ULL,
                         .alignment = 18446744073709551615ULL,
                         .use_aligned = true,
                         .dense = true}},
       Instruction{ReleasePagesBreakingHugepages{
           .desired = 679955740158667079ULL, .soft_limit_exceeded = true}},
       Instruction{Alloc{.length = 0,
                         .num_objects = 7098601873124347438ULL,
                         .alignment = 18446744073709551615ULL,
                         .use_aligned = false,
                         .dense = true}},
       Instruction{Alloc{.length = 8989307443488097081ULL,
                         .num_objects = 9223372036854775807ULL,
                         .alignment = 1,
                         .use_aligned = false,
                         .dense = false}},
       Instruction{Alloc{.length = 12986827811513833492ULL,
                         .num_objects = 0,
                         .alignment = 11998874783831327886ULL,
                         .use_aligned = false,
                         .dense = true}},
       Instruction{GatherStatsPbtxt{}},
       Instruction{Alloc{.length = 9223372036854775807ULL,
                         .num_objects = 0,
                         .alignment = 3877567228145324769ULL,
                         .use_aligned = true,
                         .dense = true}},
       Instruction{Alloc{.length = 0,
                         .num_objects = 0,
                         .alignment = 18165241808580756788ULL,
                         .use_aligned = true,
                         .dense = true}},
       Instruction{Alloc{.length = 18446744073709551615ULL,
                         .num_objects = 0,
                         .alignment = 1,
                         .use_aligned = true,
                         .dense = true}},
       Instruction{ReleasePages{.desired = 18446744073709551615ULL,
                                .release_memory_to_system = false}},
       Instruction{Alloc{.length = 1263613339170499819ULL,
                         .num_objects = 1,
                         .alignment = 0,
                         .use_aligned = true,
                         .dense = false}},
       Instruction{Alloc{.length = 562949953421312ULL,
                         .num_objects = 0,
                         .alignment = 9085375705730478286ULL,
                         .use_aligned = true,
                         .dense = false}},
       Instruction{GatherStatsPbtxt{}},
       Instruction{Alloc{.length = 9223372036854775807ULL,
                         .num_objects = 1040401377717634479ULL,
                         .alignment = 18446744073709551615ULL,
                         .use_aligned = true,
                         .dense = false}},
       Instruction{Alloc{.length = 1012,
                         .num_objects = 1,
                         .alignment = 1,
                         .use_aligned = true,
                         .dense = true}},
       Instruction{Alloc{.length = 1818594535876303149ULL,
                         .num_objects = 1316016424333542563ULL,
                         .alignment = 2326280589541938511ULL,
                         .use_aligned = true,
                         .dense = false}},
       Instruction{ReleasePagesBreakingHugepages{
           .desired = 18446744073709551610ULL, .soft_limit_exceeded = true}},
       Instruction{Alloc{.length = 9223372036854775807ULL,
                         .num_objects = 12111074860701291363ULL,
                         .alignment = 18446744073709551615ULL,
                         .use_aligned = true,
                         .dense = false}},
       Instruction{Dealloc{.index = 18446603336221196287ULL}},
       Instruction{Alloc{.length = 0,
                         .num_objects = 18446744073709551615ULL,
                         .alignment = 18446744073709551611ULL,
                         .use_aligned = true,
                         .dense = false}},
       Instruction{ReleasePages{.desired = 9223372036854775810ULL,
                                .release_memory_to_system = true}},
       Instruction{ReleasePagesBreakingHugepages{.desired = 1,
                                                 .soft_limit_exceeded = true}},
       Instruction{GatherStatsPbtxt{}},
       Instruction{PrintStats{.everything = true}}});
}

TEST(HugePageAwareAllocatorTest, b552964557) {
  FuzzHPAA(
      FuzzHugePageAwareAllocatorOptions{
          .tag = static_cast<tcmalloc::tcmalloc_internal::MemoryTag>(6),
          .use_huge_region_more_often =
              static_cast<tcmalloc::tcmalloc_internal::HugeRegionUsageOption>(
                  0)},
      {Instruction{Alloc{.length = 18446744073709551615ULL,
                         .num_objects = 0,
                         .alignment = 0,
                         .use_aligned = false,
                         .dense = true}},
       Instruction{
           ChangeParam{ReentrantSubprogram{{Instruction{GatherStatsPbtxt{}}}}}},
       Instruction{Alloc{.length = 0,
                         .num_objects = 18446744073709551615ULL,
                         .alignment = 4986272791356442309ULL,
                         .use_aligned = true,
                         .dense = true}},
       Instruction{GatherStatsPbtxt{}},
       Instruction{Alloc{.length = 13048929216474975844ULL,
                         .num_objects = 9223372036854775807ULL,
                         .alignment = 9223372036854775807ULL,
                         .use_aligned = true,
                         .dense = true}},
       Instruction{GatherStatsPbtxt{}},
       Instruction{Dealloc{.index = 16919753808000827841ULL}},
       Instruction{Alloc{.length = 18446744073709551615ULL,
                         .num_objects = 9223372036854775807ULL,
                         .alignment = 18446744073709551615ULL,
                         .use_aligned = true,
                         .dense = true}},
       Instruction{ReleasePagesBreakingHugepages{
           .desired = 679955740158667079ULL, .soft_limit_exceeded = true}},
       Instruction{Alloc{.length = 0,
                         .num_objects = 7098601873124347438ULL,
                         .alignment = 18446744073709551615ULL,
                         .use_aligned = false,
                         .dense = true}},
       Instruction{Alloc{.length = 8989307443488097081ULL,
                         .num_objects = 9223372036854775807ULL,
                         .alignment = 1,
                         .use_aligned = false,
                         .dense = false}},
       Instruction{Alloc{.length = 12986827811513833492ULL,
                         .num_objects = 0,
                         .alignment = 11998874783831327886ULL,
                         .use_aligned = false,
                         .dense = true}},
       Instruction{GatherStatsPbtxt{}},
       Instruction{Alloc{.length = 9223372036854775807ULL,
                         .num_objects = 0,
                         .alignment = 3877567228145324769ULL,
                         .use_aligned = true,
                         .dense = true}},
       Instruction{Alloc{.length = 0,
                         .num_objects = 0,
                         .alignment = 18165241808580756788ULL,
                         .use_aligned = true,
                         .dense = true}},
       Instruction{Alloc{.length = 18446744073709551615ULL,
                         .num_objects = 0,
                         .alignment = 1,
                         .use_aligned = true,
                         .dense = true}},
       Instruction{ReleasePages{.desired = 18446744073709551615ULL,
                                .release_memory_to_system = false}},
       Instruction{Alloc{.length = 1263613339170499819ULL,
                         .num_objects = 1,
                         .alignment = 0,
                         .use_aligned = true,
                         .dense = false}},
       Instruction{Alloc{.length = 562949953421312ULL,
                         .num_objects = 0,
                         .alignment = 9085375705730478286ULL,
                         .use_aligned = true,
                         .dense = false}},
       Instruction{GatherStatsPbtxt{}},
       Instruction{Alloc{.length = 9223372036854775807ULL,
                         .num_objects = 1040401377717634479ULL,
                         .alignment = 18446744073709551615ULL,
                         .use_aligned = true,
                         .dense = false}},
       Instruction{Alloc{.length = 1012,
                         .num_objects = 1,
                         .alignment = 1,
                         .use_aligned = true,
                         .dense = true}},
       Instruction{Alloc{.length = 1818594535876303149ULL,
                         .num_objects = 1316016424333542563ULL,
                         .alignment = 2326280589541938511ULL,
                         .use_aligned = true,
                         .dense = false}},
       Instruction{ReleasePagesBreakingHugepages{
           .desired = 18446744073709551610ULL, .soft_limit_exceeded = true}},
       Instruction{Alloc{.length = 9223372036854775807ULL,
                         .num_objects = 12111074860701291363ULL,
                         .alignment = 18446744073709551615ULL,
                         .use_aligned = true,
                         .dense = false}},
       Instruction{Dealloc{.index = 18446603336221196287ULL}},
       Instruction{Alloc{.length = 0,
                         .num_objects = 18446744073709551615ULL,
                         .alignment = 18446744073709551611ULL,
                         .use_aligned = true,
                         .dense = false}},
       Instruction{ReleasePages{.desired = 9223372036854775810ULL,
                                .release_memory_to_system = true}},
       Instruction{ReleasePagesBreakingHugepages{.desired = 1,
                                                 .soft_limit_exceeded = true}},
       Instruction{GatherStatsPbtxt{}},
       Instruction{PrintStats{.everything = true}}});
}

// A release nested inside an allocation.  Unaligned 64 page allocations pack
// four to a hugepage through AllocSmall.  With usage-limit pressure set, a 100
// page allocation that does not fit the first hugepage's 64 page free run
// makes RefillFiller take a fresh hugepage from HugeCache, and
// ShrinkToUsageLimit then releases from the filler with that hugepage out of
// the cache but not yet in the filler.  The queued program runs at the next
// lock drop, allocates (another hugepage, whose own ShrinkToUsageLimit must
// not nest a second release) and frees everything else.
TEST(HugePageAwareAllocatorTest, ReleaseNestedInAllocation) {
  const Alloc quarter{.length = 64,
                      .num_objects = 1,
                      .alignment = 1,
                      .use_aligned = false,
                      .dense = false};
  const Alloc refill{.length = 100,
                     .num_objects = 1,
                     .alignment = 1,
                     .use_aligned = false,
                     .dense = false};
  const PageReleaseStats stats = RunHPAA(
      FuzzHugePageAwareAllocatorOptions{
          .tag = MemoryTag::kNormal,
          .use_huge_region_more_often = HugeRegionUsageOption::kDefault},
      {Instruction{quarter}, Instruction{quarter}, Instruction{quarter},
       Instruction{quarter}, Instruction{Dealloc{.index = 0}},
       Instruction{ChangeParam{SetUsageLimitPressure{.pages = 1}}},
       Instruction{ChangeParam{ReentrantSubprogram{
           {Instruction{quarter}, Instruction{Dealloc{.index = 0}},
            Instruction{Dealloc{.index = 0}}, Instruction{Dealloc{.index = 0}},
            Instruction{Dealloc{.index = 0}}}}}},
       Instruction{refill},
       Instruction{ChangeParam{SetUsageLimitPressure{.pages = 0}}}});
  // Only the nested releases use kSoftLimitExceeded; the first of them must
  // at least have broken up the first hugepage's free run.
  EXPECT_GE(stats.soft_limit_exceeded, Length(64));
}

TEST(HugePageAwareAllocatorTest, PrinterTest) {
  Alloc a{.length = 15576967129319913528ULL,
          .num_objects = 1,
          .alignment = 18446744073709551615ULL,
          .use_aligned = false,
          .dense = true};
  EXPECT_EQ(
      absl::StrCat(a),
      "Alloc{.length=15576967129319913528, .num_objects=1, "
      ".alignment=18446744073709551615, .use_aligned=false, .dense=true}");

  Dealloc d{.index = 18446744073709551615ULL};
  EXPECT_EQ(absl::StrCat(d), "Dealloc{.index=18446744073709551615}");

  Instruction i{Alloc{1, 2, 3, true, false}};
  EXPECT_EQ(absl::StrCat(i),
            "Instruction{.instr=Alloc{.length=1, .num_objects=2, .alignment=3, "
            ".use_aligned=true, .dense=false}}");

  ReentrantSubprogram r{{Instruction{Dealloc{5}}}};
  EXPECT_EQ(absl::StrCat(r),
            "ReentrantSubprogram{.subprogram={Instruction{.instr=Dealloc{."
            "index=5}}}}");

  EXPECT_EQ(absl::StrCat(GatherStatsPbtxt{}), "GatherStatsPbtxt{}");
  EXPECT_EQ(absl::StrCat(GatherStatsPbtxt{}), "GatherStatsPbtxt{}");
  EXPECT_EQ(absl::StrCat(GatherSpanStats{}), "GatherSpanStats{}");
  EXPECT_EQ(
      absl::StrCat(TreatTrackers{.enable_collapse = EnableCollapse::kEnabled}),
      "TreatTrackers{.enable_collapse=EnableCollapse::kEnabled}");
  EXPECT_EQ(absl::StrCat(ResetSubreleaseIntervals{}),
            "ResetSubreleaseIntervals{}");
  EXPECT_EQ(absl::StrCat(SetAllocateSucceeds{.value = false}),
            "SetAllocateSucceeds{.value=false}");
  EXPECT_EQ(absl::StrCat(SetCollapseSucceeds{.value = true}),
            "SetCollapseSucceeds{.value=true}");
  EXPECT_EQ(absl::StrCat(SetSubreleaseUnbackedHugepages{.value = false}),
            "SetSubreleaseUnbackedHugepages{.value=false}");
  EXPECT_EQ(absl::StrCat(SetTrackBrokenHugepages{.value = false}),
            "SetTrackBrokenHugepages{.value=false}");
  EXPECT_EQ(absl::StrCat(SetPreserveDonatedOnCollapse{.value = true}),
            "SetPreserveDonatedOnCollapse{.value=true}");
  EXPECT_EQ(absl::StrCat(SetUsageLimitPressure{.pages = 3}),
            "SetUsageLimitPressure{.pages=3}");
  EXPECT_EQ(absl::StrCat(SetMinFreePagesToBreakDenseHugepage{.pages = 8}),
            "SetMinFreePagesToBreakDenseHugepage{.pages=8}");
  EXPECT_EQ(absl::StrCat(SetMinFreePagesToBreakSparseHugepage{.pages = 16}),
            "SetMinFreePagesToBreakSparseHugepage{.pages=16}");
  EXPECT_EQ(absl::StrCat(SetSubreleaseOrderByAllocationTime{.value = true}),
            "SetSubreleaseOrderByAllocationTime{.value=true}");
  EXPECT_EQ(absl::StrCat(SetRoundEnormousAllocsToHugepage{.value = true}),
            "SetRoundEnormousAllocsToHugepage{.value=true}");
}

// Regression tests for the three lock-drop interleavings while collapsing a
// partially released tracker with SetCollapseReleasedHugepages{.value = true}:
//   1. ReleasePages between tracker selection and Collapse()
//   2. ReleasePages after Collapse() succeeds and before Restore()
//   3. Dealloc emptying and parking the tracker during Collapse()
TEST(HugePageAwareAllocatorTest,
     CollapseReleasedInterleavedReleaseBeforeCollapse) {
  const Alloc alloc{.length = 4, .num_objects = 1};
  RunHPAA(
      FuzzHugePageAwareAllocatorOptions{
          .tag = MemoryTag::kNormal,
          .use_huge_region_more_often = HugeRegionUsageOption::kDefault},
      {Instruction{ChangeParam{SetCollapseReleasedHugepages{.value = true}}},
       Instruction{ChangeParam{UpdateBitmaps{.hugepage_backed_set = true,
                                             .hugepage_backed_val = false,
                                             .unbacked_bitmap_val = 0,
                                             .swapped_bitmap_val = 0,
                                             .stale_bitmap_val = 0}}},
       Instruction{alloc}, Instruction{alloc}, Instruction{alloc},
       Instruction{Dealloc{.index = 1}},
       Instruction{ReleasePagesBreakingHugepages{.desired = 4,
                                                 .soft_limit_exceeded = true}},
       Instruction{Dealloc{.index = 1}},
       // First lock drop in Treat() is IsHugepageBacked() before Collapse():
       // release the remaining free pages before Collapse() re-backs the whole
       // hugepage.
       Instruction{ChangeParam{
           ReentrantSubprogram{{Instruction{ReleasePagesBreakingHugepages{
               .desired = 4, .soft_limit_exceeded = true}}}}}},
       Instruction{TreatTrackers{.enable_collapse = EnableCollapse::kEnabled}},
       Instruction{Dealloc{.index = 0}}});
}

TEST(HugePageAwareAllocatorTest,
     CollapseReleasedInterleavedReleaseAfterCollapse) {
  const Alloc alloc{.length = 4, .num_objects = 1};
  const Alloc large{.length = 200, .num_objects = 1};
  RunHPAA(
      FuzzHugePageAwareAllocatorOptions{
          .tag = MemoryTag::kNormal,
          .use_huge_region_more_often = HugeRegionUsageOption::kDefault},
      {Instruction{ChangeParam{SetCollapseReleasedHugepages{.value = true}}},
       Instruction{ChangeParam{UpdateBitmaps{.hugepage_backed_set = true,
                                             .hugepage_backed_val = false,
                                             .unbacked_bitmap_val = 0,
                                             .swapped_bitmap_val = 0,
                                             .stale_bitmap_val = 0}}},
       // First tracker on regular_alloc_partial_released_ (scanned first),
       // second tracker on regular_alloc_ (scanned second).
       Instruction{alloc}, Instruction{alloc}, Instruction{alloc},
       Instruction{large}, Instruction{Dealloc{.index = 1}},
       Instruction{ReleasePagesBreakingHugepages{.desired = 4,
                                                 .soft_limit_exceeded = true}},
       Instruction{Dealloc{.index = 1}},
       // Pop empty subprograms across tracker 0's 4 lock drops
       // (IsHugepageBacked, GetUnbackedAndSwappedBitmaps, GetSinglePageBitmaps,
       // CollapsePages), then fire ReleasePagesBreakingHugepages on tracker 1's
       // IsHugepageBacked drop after tracker 0's Collapse() has returned and
       // before Restore() runs.  (reentrant_stack is LIFO.)
       Instruction{ChangeParam{
           ReentrantSubprogram{{Instruction{ReleasePagesBreakingHugepages{
               .desired = 4, .soft_limit_exceeded = true}}}}}},
       Instruction{ChangeParam{ReentrantSubprogram{{}}}},
       Instruction{ChangeParam{ReentrantSubprogram{{}}}},
       Instruction{ChangeParam{ReentrantSubprogram{{}}}},
       Instruction{ChangeParam{ReentrantSubprogram{{}}}},
       Instruction{TreatTrackers{.enable_collapse = EnableCollapse::kEnabled}},
       Instruction{Dealloc{.index = 0}}, Instruction{Dealloc{.index = 0}}});
}

TEST(HugePageAwareAllocatorTest,
     CollapseReleasedInterleavedDeallocDuringCollapse) {
  const Alloc alloc{.length = 4, .num_objects = 1};
  RunHPAA(
      FuzzHugePageAwareAllocatorOptions{
          .tag = MemoryTag::kNormal,
          .use_huge_region_more_often = HugeRegionUsageOption::kDefault},
      {Instruction{ChangeParam{SetCollapseReleasedHugepages{.value = true}}},
       Instruction{ChangeParam{UpdateBitmaps{.hugepage_backed_set = true,
                                             .hugepage_backed_val = false,
                                             .unbacked_bitmap_val = 0,
                                             .swapped_bitmap_val = 0,
                                             .stale_bitmap_val = 0}}},
       Instruction{alloc}, Instruction{alloc}, Instruction{Dealloc{.index = 1}},
       Instruction{ReleasePagesBreakingHugepages{.desired = 4,
                                                 .soft_limit_exceeded = true}},
       // LIFO: empty on IsHugepageBacked, GetUnbackedAndSwappedBitmaps,
       // GetSinglePageBitmaps; then Dealloc{.index = 0} inside CollapsePages()!
       Instruction{ChangeParam{
           ReentrantSubprogram{{Instruction{Dealloc{.index = 0}}}}}},
       Instruction{ChangeParam{ReentrantSubprogram{{}}}},
       Instruction{ChangeParam{ReentrantSubprogram{{}}}},
       Instruction{ChangeParam{ReentrantSubprogram{{}}}},
       Instruction{
           TreatTrackers{.enable_collapse = EnableCollapse::kEnabled}}});
}

// HugeRegionSet::ReleasePages subtracts unbacked hugepages from
// free_backed_count_ only when the sweep returns, whereas HugeRegion subtracts
// each contiguous batch before dropping pageheap_lock.
TEST(HugePageAwareAllocatorTest, MultiBatchRegionRelease) {
  const size_t pages_per_hp = kPagesPerHugePage.raw_num();
  const size_t threshold_pages =
      HLFromBytes(64 * 1024 * 1024).in_pages().raw_num();
  const size_t slack_per_span = pages_per_hp - 1;
  const size_t warmup = (threshold_pages + slack_per_span - 1) / slack_per_span;

  // `warmup` spans cross the 64 MiB slack threshold to open a HugeRegion, and
  // three more spans s0..s2 cover HPs 0..3; freeing s2 and s0 leaves HPs 0 and
  // 3 free-and-backed, separated by s1 on HPs 1..2.
  std::vector<Instruction> instructions(
      warmup + 3,
      Instruction{Alloc{.length = pages_per_hp + 1, .num_objects = 1}});
  instructions.push_back(Instruction{Dealloc{.index = warmup + 2}});
  instructions.push_back(Instruction{Dealloc{.index = warmup}});
  instructions.push_back(Instruction{ReleasePagesBreakingHugepages{
      .desired = 2 * pages_per_hp, .soft_limit_exceeded = true}});

  const PageReleaseStats stats = RunHPAA(
      FuzzHugePageAwareAllocatorOptions{
          .tag = MemoryTag::kNormal,
          .use_huge_region_more_often =
              HugeRegionUsageOption::kUseForAllLargeAllocs},
      instructions);
  EXPECT_EQ(stats.soft_limit_exceeded, NHugePages(2).in_pages());
}

TEST(HugePageAwareAllocatorTest, RoundEnormousAllocs) {
  constexpr size_t kRegionPages = HugeRegion::size().in_pages().raw_num();
  RunHPAA(
      FuzzHugePageAwareAllocatorOptions{
          .tag = MemoryTag::kNormal,
          .use_huge_region_more_often = HugeRegionUsageOption::kDefault},
      {Instruction{
           ChangeParam{SetRoundEnormousAllocsToHugepage{.value = true}}},
       // Exactly HugeRegion::size() is not rounded; strictly larger requests
       // round up for both unaligned and aligned allocations.
       Instruction{Alloc{.length = kRegionPages,
                         .num_objects = 1,
                         .alignment = 1,
                         .use_aligned = false,
                         .dense = false}},
       Instruction{Alloc{.length = kRegionPages + 1,
                         .num_objects = 1,
                         .alignment = 1,
                         .use_aligned = false,
                         .dense = false}},
       Instruction{Alloc{.length = kRegionPages + 17,
                         .num_objects = 1,
                         .alignment = 4,
                         .use_aligned = true,
                         .dense = false}},
       // Toggling the option off while rounded spans are live must keep
       // accounting consistent across subsequent unrounded donations and frees.
       Instruction{
           ChangeParam{SetRoundEnormousAllocsToHugepage{.value = false}}},
       Instruction{Alloc{.length = kRegionPages + 1,
                         .num_objects = 1,
                         .alignment = 1,
                         .use_aligned = false,
                         .dense = false}},
       Instruction{GatherStatsPbtxt{}},
       Instruction{PrintStats{.everything = true}},
       Instruction{GatherSpanStats{}}, Instruction{Dealloc{.index = 0}},
       Instruction{Dealloc{.index = 0}}, Instruction{Dealloc{.index = 0}},
       Instruction{Dealloc{.index = 0}},
       Instruction{ReleasePagesBreakingHugepages{
           .desired = kMaxAllocPages, .soft_limit_exceeded = true}}});
}

}  // namespace
}  // namespace tcmalloc::tcmalloc_internal

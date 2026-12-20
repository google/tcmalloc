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

#ifndef TCMALLOC_HUGE_PAGE_OPTIONS_H_
#define TCMALLOC_HUGE_PAGE_OPTIONS_H_

#include <cstdint>

#include "tcmalloc/internal/config.h"

GOOGLE_MALLOC_SECTION_BEGIN
namespace tcmalloc::tcmalloc_internal {

enum class HugePageTreatmentType : uint8_t {
  kSampled = 1 << 0,
  kCollapse = 1 << 1,
};

enum class EnableCollapse : uint8_t {
  kDisabled = false,
  kEnabled = true,
};

template <typename Sink>
inline void AbslStringify(Sink& sink, EnableCollapse v) {
  switch (v) {
    case EnableCollapse::kDisabled:
      sink.Append("EnableCollapse::kDisabled");
      return;
    case EnableCollapse::kEnabled:
      sink.Append("EnableCollapse::kEnabled");
      return;
  }
}

enum class EnableUnfilteredCollapse : bool {
  kDisabled = false,
  kEnabled = true,
};

enum class CollapseReleasedHugePages : bool {
  kDisabled = false,
  kEnabled = true,
};

enum class ReleaseStalePages : bool {
  kDisabled = false,
  kEnabled = true,
};

enum class MadviseRegionsNoHugepage : bool {
  kDisabled = false,
  kEnabled = true,
};

enum class TrackBrokenHugepages : bool {
  kDisabled = false,
  kEnabled = true,
};

enum class PreserveDonatedOnCollapse : bool {
  kDisabled = false,
  kEnabled = true,
};

enum class PreferBackedPages : bool {
  kDisabled = false,
  kEnabled = true,
};

template <typename Sink>
inline void AbslStringify(Sink& sink, PreferBackedPages v) {
  switch (v) {
    case PreferBackedPages::kDisabled:
      sink.Append("false");
      return;
    case PreferBackedPages::kEnabled:
      sink.Append("true");
      return;
  }
}

// Controls whether HugePageFiller::TryGet checks subreleased regular hugepages
// (regular_alloc_partial_released_ and regular_alloc_released_) ahead of
// donated_alloc_.  When disabled, TryGet searches donated_alloc_ before the
// subreleased regular lists.  When enabled, TryGet falls back to donated_alloc_
// only after both subreleased regular lists fail to satisfy the request,
// avoiding pinning donated tail hugepages from large allocations when
// regular_alloc_ has been subreleased.
enum class PreferReleasedOverDonated : bool {
  kDisabled = false,
  kEnabled = true,
};

template <typename Sink>
inline void AbslStringify(Sink& sink, PreferReleasedOverDonated v) {
  switch (v) {
    case PreferReleasedOverDonated::kDisabled:
      sink.Append("false");
      return;
    case PreferReleasedOverDonated::kEnabled:
      sink.Append("true");
      return;
  }
}

// Controls whether HugePageFiller::ReleasePages quantizes used-page counts into
// 16-page (1/16th of a hugepage) occupancy bands and orders candidates within
// each band and density class by oldest last-allocation time first.
enum class SubreleaseOrderByAllocationTime : bool {
  kDisabled = false,
  kEnabled = true,
};

template <typename Sink>
inline void AbslStringify(Sink& sink, SubreleaseOrderByAllocationTime v) {
  switch (v) {
    case SubreleaseOrderByAllocationTime::kDisabled:
      sink.Append("false");
      return;
    case SubreleaseOrderByAllocationTime::kEnabled:
      sink.Append("true");
      return;
  }
}

// Controls whether allocations larger than HugeRegion::size() (1 GiB) are
// rounded up to a hugepage boundary so they never donate a tail hugepage to
// HugePageFiller.
enum class RoundEnormousAllocsToHugepage : bool {
  kDisabled = false,
  kEnabled = true,
};

template <typename Sink>
inline void AbslStringify(Sink& sink, RoundEnormousAllocsToHugepage v) {
  switch (v) {
    case RoundEnormousAllocsToHugepage::kDisabled:
      sink.Append("false");
      return;
    case RoundEnormousAllocsToHugepage::kEnabled:
      sink.Append("true");
      return;
  }
}

enum class HugeRegionUsageOption : bool {
  // This is a default behavior. We use slack to determine when to use
  // HugeRegion. When slack is greater than 64MB (to ignore small binaries), and
  // greater than the number of small allocations, we allocate large allocations
  // from HugeRegion.
  kDefault,
  // When the experiment TEST_ONLY_TCMALLOC_USE_HUGE_REGIONS_MORE_OFTEN is
  // enabled, we use number of abandoned pages in addition to slack to make a
  // decision. If the size of abandoned pages plus slack exceeds 64MB (to ignore
  // small binaries), we use HugeRegion for large allocations.
  kUseForAllLargeAllocs
};

enum class SubreleaseUnbackedMode : bool {
  kDisabled = false,
  kEnabled = true,
};

enum class ReleasePartialAllocPages : bool {
  kDisabled = false,
  kEnabled = true,
};

enum class HugeRegionAdaptiveRelease : bool {
  kDisabled = false,
  kEnabled = true,
};

// Controls whether HugeRegionSet::ReleasePages subreleases contiguous
// free-and-backed page runs inside partially-allocated hugepages (breaking
// hugepages when hit_limit is true, for sampled/cold memory, or for runs at
// least min_free_gap pages past the demand window).
enum class HugeRegionPartialSubrelease : bool {
  kDisabled = false,
  kEnabled = true,
};

template <typename Sink>
inline void AbslStringify(Sink& sink, HugeRegionPartialSubrelease v) {
  switch (v) {
    case HugeRegionPartialSubrelease::kDisabled:
      sink.Append("false");
      return;
    case HugeRegionPartialSubrelease::kEnabled:
      sink.Append("true");
      return;
  }
}

enum class ReobserveHugepageBacked : bool {
  kDisabled = false,
  kEnabled = true,
};

}  // namespace tcmalloc::tcmalloc_internal
GOOGLE_MALLOC_SECTION_END

#endif  // TCMALLOC_HUGE_PAGE_OPTIONS_H_

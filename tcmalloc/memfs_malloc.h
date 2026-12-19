// Copyright 2023 Google LLC
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#ifndef TCMALLOC_MEMFS_MALLOC_H_
#define TCMALLOC_MEMFS_MALLOC_H_

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include <algorithm>
#include <limits>
#include <optional>
#include <string>
#include <utility>

#include "absl/base/const_init.h"
#include "absl/base/internal/spinlock.h"
#include "absl/base/nullability.h"
#include "absl/base/thread_annotations.h"
#include "absl/flags/declare.h"
#include "absl/types/span.h"
#include "tcmalloc/internal/config.h"
#include "tcmalloc/malloc_extension.h"

ABSL_DECLARE_FLAG(std::string, memfs_malloc_path);

#ifdef __linux__

GOOGLE_MALLOC_SECTION_BEGIN
namespace tcmalloc {
namespace tcmalloc_internal {

// Shared base class for AddressRegionFactory implementations backed by an
// external hugepage or device-dax store. Tracks mapped virtual ranges and
// per-2 MiB cluster release state for idempotent release/back accounting.
class MemfsRegionFactoryBase : public AddressRegionFactory {
 public:
  static constexpr size_t kClusterSize = kHugePageSize;
  // 8192 * 64 = 524,288 clusters * 2 MiB = 1 TiB of tracked virtual memory.
  static constexpr size_t kClusterBitmapWords = 8192;
  static constexpr size_t kMaxTrackedClusters = kClusterBitmapWords * 64;
  static constexpr size_t kMaxMappedRanges = 2048;

  MemfsRegionFactoryBase(AddressRegionFactory* fallback, size_t min_page_size);
  ~MemfsRegionFactoryBase() override = default;

  [[nodiscard]] AddressRegion* absl_nonnull Create(void* absl_nonnull start,
                                                   size_t size,
                                                   UsageHint hint) override;

  bool NotifyRelease(void* absl_nullable start, size_t length) override;
  bool NotifyBack(void* absl_nullable start, size_t length) override;

  [[nodiscard]] size_t MinAllocGranularity(UsageHint hint) const override {
    return ShouldUseBacking(hint) ? min_page_size_ : 0;
  }

  AddressRegionFactory* fallback() const { return fallback_; }
  size_t min_page_size() const { return min_page_size_; }

  struct Stats {
    int64_t allocated_bytes = 0;
    int64_t released_bytes = 0;
    int64_t aligned_bytes = 0;  // End of the last allocation in the file.

    int64_t active_bytes() const {
      return std::max<int64_t>(0, allocated_bytes - released_bytes);
    }
  };
  Stats stats() const ABSL_LOCKS_EXCLUDED(stats_mu_);

 protected:
  struct MappedRange {
    uintptr_t start;
    uintptr_t end;
    off_t file_offset;
    size_t bitmap_bit_offset;
    size_t num_clusters;
  };

  // Returns start + length, or the last address if that overflows.
  static uintptr_t RangeEnd(uintptr_t start, size_t length) {
    constexpr uintptr_t kMax = std::numeric_limits<uintptr_t>::max();
    return start > kMax - length ? kMax : start + length;
  }

  // Returns [first, last) of the clusters of `range` that overlap [start, end)
  // if `outward`, or that lie fully inside it if not.
  static std::pair<size_t, size_t> ClustersInRange(const MappedRange& range,
                                                   uintptr_t start,
                                                   uintptr_t end, bool outward);

  // Enables eager backing for all released page allocations <= min_page_size_
  // so small-span reuse from released pages calls Back() -> NotifyBack().
  void ConfigureBackingThresholds() const;

  void AddToAllocatedBytesLocked(const void* ptr, size_t actual_size,
                                 off_t file_offset, bool start_unbacked)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(stats_mu_);

  bool OwnsRange(const void* absl_nullable start, size_t length) const
      ABSL_LOCKS_EXCLUDED(stats_mu_);

  void UpdateClusterBitmap(void* absl_nullable start, size_t length,
                           bool mark_released) ABSL_LOCKS_EXCLUDED(stats_mu_);

  virtual bool AllowFallbackOnAllocFailure() const { return true; }
  virtual bool ShouldUseBacking(UsageHint hint) const = 0;
  virtual off_t BackingCapacity() const = 0;
  // Maps the file range [offset, offset + size) at `start`.  On failure,
  // returns false and leaves `start` reserved.
  virtual bool MapBacking(void* start, size_t size, off_t offset) = 0;

  AddressRegionFactory* const fallback_;
  size_t min_page_size_;

  mutable absl::base_internal::SpinLock stats_mu_{
      absl::kConstInit, absl::base_internal::SCHEDULE_KERNEL_ONLY};
  Stats stats_ ABSL_GUARDED_BY(stats_mu_);
  off_t next_offset_ ABSL_GUARDED_BY(stats_mu_) = 0;
  MappedRange mapped_ranges_[kMaxMappedRanges] ABSL_GUARDED_BY(stats_mu_) = {};
  size_t num_mapped_ranges_ ABSL_GUARDED_BY(stats_mu_) = 0;
  size_t next_bitmap_bit_ ABSL_GUARDED_BY(stats_mu_) = 0;
  uint64_t released_cluster_bitmap_[kClusterBitmapWords] ABSL_GUARDED_BY(
      stats_mu_) = {};
  bool bitmap_tracking_incomplete_ ABSL_GUARDED_BY(stats_mu_) = false;

 private:
  class MemfsRegion;

  std::optional<off_t> ReserveBackingRange(size_t size)
      ABSL_LOCKS_EXCLUDED(stats_mu_);
  void RollbackBackingRange(off_t offset, size_t size)
      ABSL_LOCKS_EXCLUDED(stats_mu_);

  void MarkClustersLocked(const MappedRange& range, uintptr_t start,
                          uintptr_t end, bool mark_released)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(stats_mu_);
};

// AddressRegionFactory backed by an unlinked file on hugetlbfs or tmpfs.
class HugetlbRegionFactory final : public MemfsRegionFactoryBase {
 public:
  explicit HugetlbRegionFactory(AddressRegionFactory* fallback);
  ~HugetlbRegionFactory() override = default;

  bool Initialize(const char* config_path);
  size_t GetStats(absl::Span<char> buffer) override;

  int fd() const { return fd_; }

 private:
  bool ShouldUseBacking(UsageHint hint) const override;
  off_t BackingCapacity() const override {
    return std::numeric_limits<off_t>::max();
  }
  bool EnsureFileSize(off_t required_end) ABSL_LOCKS_EXCLUDED(stats_mu_);
  bool MapBacking(void* start, size_t size, off_t offset) override;

  int fd_ = -1;
  size_t preferred_page_size_ = 0;
  off_t file_size_ ABSL_GUARDED_BY(stats_mu_) = 0;
};

}  // namespace tcmalloc_internal
}  // namespace tcmalloc
GOOGLE_MALLOC_SECTION_END

extern "C" {
size_t TCMalloc_Internal_GetMemfsMappedBytes();
size_t TCMalloc_Internal_GetMemfsReleasedBytes();
size_t TCMalloc_Internal_GetMemfsActiveBytes();
}

#endif  // __linux__

#endif  // TCMALLOC_MEMFS_MALLOC_H_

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

#ifndef TCMALLOC_PARAMETERS_H_
#define TCMALLOC_PARAMETERS_H_

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>

#include "absl/time/time.h"
#include "tcmalloc/central_freelist_options.h"
#include "tcmalloc/huge_page_options.h"
#include "tcmalloc/internal/config.h"
#include "tcmalloc/internal/logging.h"
#include "tcmalloc/internal/parameter_accessors.h"
#include "tcmalloc/malloc_extension.h"

GOOGLE_MALLOC_SECTION_BEGIN
namespace tcmalloc {
namespace tcmalloc_internal {

// The configured heap partitioning mode.
enum class HeapPartitioningMode {
  // Heap partitioning is disabled.
  kOff = 0,
  // Full heap partitioning with strong isolation is enabled.
  kFull = 1,
  // Lightweight heap partitioning with weaker isolation is enabled; this is a
  // more performant mode with weaker security properties (vs. kFull).
  kLight = 2,
};

// The algorithm used for changing per-CPU class capacities
// (and max class capacities, and slab resizing).
enum class CapacityControlMode : bool { kClassic, kPI };

class Parameters {
 public:
  [[nodiscard]] static MallocExtension::BytesPerSecond
  background_release_rate() {
    return background_release_rate_.load(std::memory_order_relaxed);
  }

  static void set_background_release_rate(
      MallocExtension::BytesPerSecond value);

  [[nodiscard]] static uint64_t heap_size_hard_limit();
  static void set_heap_size_hard_limit(uint64_t value);

  [[nodiscard]] static bool hpaa_subrelease();
  static void set_hpaa_subrelease(bool value);

  [[nodiscard]] static int64_t guarded_sampling_interval() {
    return guarded_sampling_interval_.load(std::memory_order_relaxed);
  }

  static void set_guarded_sampling_interval(int64_t value) {
    TCMalloc_Internal_SetGuardedSamplingInterval(value);
  }

  [[nodiscard]] static int32_t max_per_cpu_cache_size();

  static void set_max_per_cpu_cache_size(int32_t value) {
    TCMalloc_Internal_SetMaxPerCpuCacheSize(value);
  }

  [[nodiscard]] static int64_t max_total_thread_cache_bytes() {
    return max_total_thread_cache_bytes_.load(std::memory_order_relaxed);
  }

  [[nodiscard]] static tcmalloc::hot_cold_t min_hot_access_hint() {
    return min_hot_access_hint_.load(std::memory_order_relaxed);
  }

  static void set_min_hot_access_hint(tcmalloc::hot_cold_t value) {
    TCMalloc_Internal_SetMinHotAccessHint(static_cast<uint8_t>(value));
  }

  static void set_max_total_thread_cache_bytes(int64_t value) {
    TCMalloc_Internal_SetMaxTotalThreadCacheBytes(value);
  }

  [[nodiscard]] static double peak_sampling_heap_growth_fraction() {
    return peak_sampling_heap_growth_fraction_.load(std::memory_order_relaxed);
  }

  [[nodiscard]] static ReleasePartialAllocPages release_partial_alloc_pages() {
    return release_partial_alloc_pages_.load(std::memory_order_relaxed);
  }

  [[nodiscard]] static EnableCollapse usermode_hugepage_collapse();

  [[nodiscard]] static SubreleaseUnbackedMode subrelease_unbacked_hugepages();

  [[nodiscard]] static TrackBrokenHugepages track_broken_hugepages() {
    return track_broken_hugepages_.load(std::memory_order_relaxed);
  }

  static void set_track_broken_hugepages(bool value) {
    TCMalloc_Internal_SetTrackBrokenHugepages(value);
  }

  [[nodiscard]] static bool back_small_allocations() {
    return back_small_allocations_.load(std::memory_order_relaxed);
  }

  [[nodiscard]] static int32_t back_size_threshold_bytes() {
    return back_size_threshold_bytes_.load(std::memory_order_relaxed);
  }

  [[nodiscard]] static bool release_pages_from_huge_region() {
    return release_pages_from_huge_region_.load(std::memory_order_relaxed);
  }

  [[nodiscard]] static bool resize_size_class_max_capacity() {
    return resize_size_class_max_capacity_.load(std::memory_order_relaxed);
  }

  [[nodiscard]] static bool per_cpu_caches() {
    return per_cpu_caches_enabled_.load(std::memory_order_relaxed);
  }

  [[nodiscard]] static EnableUnfilteredCollapse enable_unfiltered_collapse() {
    return enable_unfiltered_collapse_.load(std::memory_order_relaxed);
  }

  static void set_enable_unfiltered_collapse(EnableUnfilteredCollapse value) {
    const bool enabled = value == EnableUnfilteredCollapse::kEnabled;
    TCMalloc_Internal_SetEnableUnfilteredCollapse(enabled);
  }

  [[nodiscard]] static PreserveDonatedOnCollapse
  preserve_donated_on_collapse() {
    return preserve_donated_on_collapse_.load(std::memory_order_relaxed);
  }

  static void set_preserve_donated_on_collapse(bool value) {
    TCMalloc_Internal_SetPreserveDonatedOnCollapse(value);
  }

  [[nodiscard]] static HugeRegionAdaptiveRelease
  huge_region_adaptive_release() {
    return huge_region_adaptive_release_.load(std::memory_order_relaxed);
  }

  [[nodiscard]] static HugeRegionUsageOption huge_region_option();

  [[nodiscard]] static bool release_max_filler_pages() {
    return release_max_filler_pages_.load(std::memory_order_relaxed);
  }

  [[nodiscard]] static size_t min_free_bytes_to_break_dense_hugepage() {
    return min_free_bytes_to_break_dense_hugepage_.load(
        std::memory_order_relaxed);
  }

  static void set_min_free_bytes_to_break_dense_hugepage(size_t value) {
    TCMalloc_Internal_SetMinFreeBytesToBreakDenseHugepage(value);
  }

  [[nodiscard]] static size_t min_free_bytes_to_break_sparse_hugepage() {
    return min_free_bytes_to_break_sparse_hugepage_.load(
        std::memory_order_relaxed);
  }

  static void set_min_free_bytes_to_break_sparse_hugepage(size_t value) {
    TCMalloc_Internal_SetMinFreeBytesToBreakSparseHugepage(value);
  }

  [[nodiscard]] static size_t max_free_bytes_to_collapse_dense_hugepage() {
    return max_free_bytes_to_collapse_dense_hugepage_.load(
        std::memory_order_relaxed);
  }

  static void set_max_free_bytes_to_collapse_dense_hugepage(size_t value) {
    TCMalloc_Internal_SetMaxFreeBytesToCollapseDenseHugepage(value);
  }

  [[nodiscard]] static size_t max_free_bytes_to_collapse_sparse_hugepage() {
    return max_free_bytes_to_collapse_sparse_hugepage_.load(
        std::memory_order_relaxed);
  }

  static void set_max_free_bytes_to_collapse_sparse_hugepage(size_t value) {
    TCMalloc_Internal_SetMaxFreeBytesToCollapseSparseHugepage(value);
  }

  [[nodiscard]] static CollapseReleasedHugePages collapse_released_hugepages() {
    return collapse_released_hugepages_.load(std::memory_order_relaxed);
  }

  static void set_collapse_released_hugepages(bool value) {
    TCMalloc_Internal_SetCollapseReleasedHugepages(value);
  }

  [[nodiscard]] static PreferBackedPages prefer_backed_filler_pages() {
    return prefer_backed_filler_pages_.load(std::memory_order_relaxed);
  }

  static void set_prefer_backed_filler_pages(bool value) {
    TCMalloc_Internal_SetPreferBackedFillerPages(value);
  }

  [[nodiscard]] static PreferReleasedOverDonated
  filler_prefer_released_over_donated() {
    return filler_prefer_released_over_donated_.load(std::memory_order_relaxed);
  }

  static void set_filler_prefer_released_over_donated(bool value) {
    TCMalloc_Internal_SetFillerPreferReleasedOverDonated(value);
  }

  [[nodiscard]] static SubreleaseOrderByAllocationTime
  subrelease_order_by_allocation_time() {
    return subrelease_order_by_allocation_time_.load(std::memory_order_relaxed);
  }

  static void set_subrelease_order_by_allocation_time(bool value) {
    TCMalloc_Internal_SetSubreleaseOrderByAllocationTime(value);
  }

  [[nodiscard]] static RoundEnormousAllocsToHugepage
  round_enormous_allocs_to_hugepage() {
    return round_enormous_allocs_to_hugepage_.load(std::memory_order_relaxed);
  }

  static void set_round_enormous_allocs_to_hugepage(bool value) {
    TCMalloc_Internal_SetRoundEnormousAllocsToHugepage(value);
  }

  [[nodiscard]] static MadviseRegionsNoHugepage
  madvise_cold_regions_nohugepage() {
    return madvise_cold_regions_nohugepage_.load(std::memory_order_relaxed);
  }

  [[nodiscard]] static ReobserveHugepageBacked reobserve_hugepage_backed() {
    return reobserve_hugepage_backed_.load(std::memory_order_relaxed);
  }

  static void set_reobserve_hugepage_backed(ReobserveHugepageBacked value) {
    const bool enabled = value == ReobserveHugepageBacked::kEnabled;
    TCMalloc_Internal_SetReobserveHugepageBacked(enabled);
  }

  [[nodiscard]] static MadviseSampledAllocations madvise_sampled_allocations() {
    return madvise_sampled_allocations_.load(std::memory_order_relaxed);
  }

  static void set_madvise_sampled_allocations(MadviseSampledAllocations value) {
    TCMalloc_Internal_SetMadviseSampledAllocations(value);
  }

  [[nodiscard]] static size_t event_trace_memory_limit() {
    return event_trace_memory_limit_.load(std::memory_order_relaxed);
  }

  static void set_per_cpu_caches(bool value) {
#if !defined(TCMALLOC_DEPRECATED_PERTHREAD)
    if (!value) {
      TC_LOG(
          "Using per-thread caches requires linking against "
          ":tcmalloc_deprecated_perthread.");
      return;
    }
#endif  // !TCMALLOC_DEPRECATED_PERTHREAD

    TCMalloc_Internal_SetPerCpuCachesEnabled(value);
  }

  [[nodiscard]] static int64_t profile_sampling_interval() {
    return profile_sampling_interval_.load(std::memory_order_relaxed);
  }

  static void set_profile_sampling_interval(int64_t value) {
    TCMalloc_Internal_SetProfileSamplingInterval(value);
  }

  [[nodiscard]] static bool background_process_actions_enabled() {
    return background_process_actions_enabled_.load(std::memory_order_relaxed);
  }
  static void set_background_process_actions_enabled(bool value) {
    background_process_actions_enabled_.store(value, std::memory_order_relaxed);
  }
  [[nodiscard]] static absl::Duration background_process_sleep_interval() {
    return absl::Nanoseconds(
        background_process_sleep_interval_ns_.load(std::memory_order_relaxed));
  }
  static void set_background_process_sleep_interval(absl::Duration value) {
    if (value <= absl::ZeroDuration()) {
      TC_LOG("Ignoring non-positive background_process_sleep_interval: %v ns",
             absl::ToInt64Nanoseconds(value));
      return;
    }
    background_process_sleep_interval_ns_.store(absl::ToInt64Nanoseconds(value),
                                                std::memory_order_relaxed);
  }

  static void set_filler_skip_subrelease_short_interval(absl::Duration value) {
    if (value >= absl::ZeroDuration()) {
    }
    TCMalloc_Internal_SetHugePageFillerSkipSubreleaseShortInterval(value);
  }

  [[nodiscard]] static absl::Duration filler_skip_subrelease_short_interval() {
    return absl::Nanoseconds(
        skip_subrelease_short_interval_ns_.load(std::memory_order_relaxed));
  }

  static void set_filler_skip_subrelease_long_interval(absl::Duration value) {
    if (value >= absl::ZeroDuration()) {
    }
    TCMalloc_Internal_SetHugePageFillerSkipSubreleaseLongInterval(value);
  }

  [[nodiscard]] static absl::Duration filler_skip_subrelease_long_interval() {
    return absl::Nanoseconds(
        skip_subrelease_long_interval_ns_.load(std::memory_order_relaxed));
  }

  static void set_filler_skip_subrelease_cold_short_interval(
      absl::Duration value) {
    if (value >= absl::ZeroDuration()) {
    }
    TCMalloc_Internal_SetHugePageFillerSkipSubreleaseColdShortInterval(value);
  }

  [[nodiscard]] static absl::Duration
  filler_skip_subrelease_cold_short_interval() {
    return absl::Nanoseconds(skip_subrelease_cold_short_interval_ns_.load(
        std::memory_order_relaxed));
  }

  static void set_filler_skip_subrelease_cold_long_interval(
      absl::Duration value) {
    if (value >= absl::ZeroDuration()) {
    }
    TCMalloc_Internal_SetHugePageFillerSkipSubreleaseColdLongInterval(value);
  }

  [[nodiscard]] static absl::Duration
  filler_skip_subrelease_cold_long_interval() {
    return absl::Nanoseconds(
        skip_subrelease_cold_long_interval_ns_.load(std::memory_order_relaxed));
  }

  [[nodiscard]] static bool per_cpu_caches_dynamic_slab_enabled() {
    return per_cpu_caches_dynamic_slab_.load(std::memory_order_relaxed);
  }

  [[nodiscard]] static double per_cpu_caches_dynamic_slab_grow_threshold() {
    return per_cpu_caches_dynamic_slab_grow_threshold_.load(
        std::memory_order_relaxed);
  }

  [[nodiscard]] static double per_cpu_caches_dynamic_slab_shrink_threshold() {
    return per_cpu_caches_dynamic_slab_shrink_threshold_.load(
        std::memory_order_relaxed);
  }

  [[nodiscard]] static bool fix_max_capacity_bug();

  // NOTE: There is no setter, as this is read once during CentralFreeList::Init
  // and can only be activated through experiments.
  // TODO: b/598219559 - Remove this function once the experiment is cleaned up.
  [[nodiscard]] static central_freelist_internal::
      CflHugepageOccupancyPrioritization
      cfl_hugepage_occupancy_prioritization() {
    return cfl_hugepage_occupancy_prioritization_.load(
        std::memory_order_relaxed);
  }

  [[nodiscard]] static HeapPartitioningMode heap_partitioning_mode();

  // NOTE: There is no setter, as we cannot change to and from PI mode at
  // runtime; this can only be activated through experiments.
  [[nodiscard]] static CapacityControlMode capacity_pi() {
    return capacity_pi_.load(std::memory_order_relaxed);
  }

  [[nodiscard]] static float capacity_multi_span_lambda() {
    return capacity_multi_span_lambda_.load(std::memory_order_relaxed);
  }

  [[nodiscard]] static float capacity_single_span_lambda() {
    return capacity_single_span_lambda_.load(std::memory_order_relaxed);
  }

 private:
  friend class Static;
  friend void ::TCMalloc_Internal_SetBackgroundReleaseRate(size_t v);
  friend void ::TCMalloc_Internal_SetGuardedSamplingInterval(int64_t v);
  friend void ::TCMalloc_Internal_SetReleasePartialAllocPagesEnabled(bool v);
  friend void ::TCMalloc_Internal_SetUsermodeHugepageCollapse(bool v);
  friend void ::TCMalloc_Internal_SetReleasePagesFromHugeRegionEnabled(bool v);
  friend void ::TCMalloc_Internal_SetResizeSizeClassMaxCapacityEnabled(bool v);
  friend void ::TCMalloc_Internal_SetMaxTotalThreadCacheBytes(int64_t v);
  friend void ::TCMalloc_Internal_SetPeakSamplingHeapGrowthFraction(double v);
  friend void ::TCMalloc_Internal_SetPerCpuCachesEnabledNoBuildRequirement(
      bool v);
  friend void ::TCMalloc_Internal_SetProfileSamplingInterval(int64_t v);

  friend void ::TCMalloc_Internal_SetHugePageFillerSkipSubreleaseShortInterval(
      absl::Duration v);
  friend void ::TCMalloc_Internal_SetHugePageFillerSkipSubreleaseLongInterval(
      absl::Duration v);
  friend void ::
      TCMalloc_Internal_SetHugePageFillerSkipSubreleaseColdShortInterval(
          absl::Duration v);
  friend void ::
      TCMalloc_Internal_SetHugePageFillerSkipSubreleaseColdLongInterval(
          absl::Duration v);
  friend void ::TCMalloc_Internal_SetPerCpuCachesDynamicSlabEnabled(bool v);

  friend void ::TCMalloc_Internal_SetMinHotAccessHint(uint8_t v);

  friend void ::TCMalloc_Internal_SetBackSmallAllocations(bool v);
  friend void ::TCMalloc_Internal_SetBackSizeThresholdBytes(int32_t v);
  friend void ::TCMalloc_Internal_SetEnableUnfilteredCollapse(bool v);
  friend void ::TCMalloc_Internal_SetHugeRegionAdaptiveReleaseEnabled(bool v);
  friend void ::TCMalloc_Internal_SetReleaseMaxFillerPages(bool v);
  friend void ::TCMalloc_Internal_SetMinFreeBytesToBreakDenseHugepage(size_t v);
  friend void ::TCMalloc_Internal_SetMinFreeBytesToBreakSparseHugepage(
      size_t v);
  friend void ::TCMalloc_Internal_SetMaxFreeBytesToCollapseDenseHugepage(
      size_t v);
  friend void ::TCMalloc_Internal_SetMaxFreeBytesToCollapseSparseHugepage(
      size_t v);
  friend void ::TCMalloc_Internal_SetTrackBrokenHugepages(bool v);
  friend void ::TCMalloc_Internal_SetPreserveDonatedOnCollapse(bool v);
  friend void ::TCMalloc_Internal_SetCollapseReleasedHugepages(bool v);
  friend void ::TCMalloc_Internal_SetPreferBackedFillerPages(bool v);
  friend void ::TCMalloc_Internal_SetFillerPreferReleasedOverDonated(bool v);
  friend void ::TCMalloc_Internal_SetSubreleaseOrderByAllocationTime(bool v);
  friend void ::TCMalloc_Internal_SetRoundEnormousAllocsToHugepage(bool v);
  friend void ::TCMalloc_Internal_SetMadviseColdRegionsNoHugepage(bool v);
  friend void ::TCMalloc_Internal_SetMadviseSampledAllocations(
      tcmalloc::tcmalloc_internal::MadviseSampledAllocations v);
  friend void ::TCMalloc_Internal_SetEventTraceMemoryLimit(size_t v);
  friend void ::TCMalloc_Internal_SetCapacityMultiSpanLambda(float v);
  friend void ::TCMalloc_Internal_SetCapacitySingleSpanLambda(float v);
  friend void ::TCMalloc_Internal_SetReobserveHugepageBacked(bool v);

  static void InitializeFromExperiments();

  static std::atomic<bool> background_process_actions_enabled_;
  static std::atomic<int64_t> background_process_sleep_interval_ns_;

  static std::atomic<int64_t> guarded_sampling_interval_;
  static std::atomic<int64_t> max_total_thread_cache_bytes_;
  static std::atomic<double> peak_sampling_heap_growth_fraction_;
  static std::atomic<bool> per_cpu_caches_enabled_;
  static std::atomic<ReleasePartialAllocPages> release_partial_alloc_pages_;
  static std::atomic<bool> release_pages_from_huge_region_;
  static std::atomic<bool> resize_size_class_max_capacity_;
  static std::atomic<int64_t> profile_sampling_interval_;
  static std::atomic<bool> per_cpu_caches_dynamic_slab_;
  static std::atomic<tcmalloc::hot_cold_t> min_hot_access_hint_;
  static std::atomic<double> per_cpu_caches_dynamic_slab_grow_threshold_;
  static std::atomic<double> per_cpu_caches_dynamic_slab_shrink_threshold_;
  static std::atomic<CollapseReleasedHugePages> collapse_released_hugepages_;
  static std::atomic<EnableCollapse> usermode_hugepage_collapse_enabled_;
  static std::atomic<bool> back_small_allocations_;
  static std::atomic<int32_t> back_size_threshold_bytes_;
  static std::atomic<EnableUnfilteredCollapse> enable_unfiltered_collapse_;
  static std::atomic<MadviseSampledAllocations> madvise_sampled_allocations_;
  static std::atomic<size_t> event_trace_memory_limit_;
  static std::atomic<HugeRegionAdaptiveRelease> huge_region_adaptive_release_;
  static std::atomic<MallocExtension::BytesPerSecond> background_release_rate_;
  static std::atomic<int64_t> skip_subrelease_short_interval_ns_;
  static std::atomic<int64_t> skip_subrelease_long_interval_ns_;
  static std::atomic<int64_t> skip_subrelease_cold_short_interval_ns_;
  static std::atomic<int64_t> skip_subrelease_cold_long_interval_ns_;
  static std::atomic<bool> release_max_filler_pages_;
  static std::atomic<size_t> min_free_bytes_to_break_dense_hugepage_;
  static std::atomic<size_t> min_free_bytes_to_break_sparse_hugepage_;
  static std::atomic<size_t> max_free_bytes_to_collapse_dense_hugepage_;
  static std::atomic<size_t> max_free_bytes_to_collapse_sparse_hugepage_;
  static std::atomic<TrackBrokenHugepages> track_broken_hugepages_;
  static std::atomic<PreserveDonatedOnCollapse> preserve_donated_on_collapse_;
  static std::atomic<PreferBackedPages> prefer_backed_filler_pages_;
  static std::atomic<PreferReleasedOverDonated>
      filler_prefer_released_over_donated_;
  static std::atomic<SubreleaseOrderByAllocationTime>
      subrelease_order_by_allocation_time_;
  static std::atomic<RoundEnormousAllocsToHugepage>
      round_enormous_allocs_to_hugepage_;
  static std::atomic<MadviseRegionsNoHugepage> madvise_cold_regions_nohugepage_;
  static std::atomic<ReobserveHugepageBacked> reobserve_hugepage_backed_;
  static std::atomic<CapacityControlMode> capacity_pi_;
  static std::atomic<float> capacity_multi_span_lambda_;
  static std::atomic<float> capacity_single_span_lambda_;
  static std::atomic<
      central_freelist_internal::CflHugepageOccupancyPrioritization>
      cfl_hugepage_occupancy_prioritization_;
};

}  // namespace tcmalloc_internal
}  // namespace tcmalloc
GOOGLE_MALLOC_SECTION_END

#endif  // TCMALLOC_PARAMETERS_H_

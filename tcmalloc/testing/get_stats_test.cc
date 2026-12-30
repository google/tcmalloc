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

#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/base/config.h"
#include "absl/strings/str_cat.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "tcmalloc/central_freelist_options.h"
#include "tcmalloc/experiment.h"
#include "tcmalloc/experiment_config.h"
#include "tcmalloc/internal/logging.h"
#include "tcmalloc/malloc_extension.h"
#include "tcmalloc/parameters.h"
#include "tcmalloc/testing/rseq_util.h"
#include "tcmalloc/testing/testutil.h"

namespace tcmalloc {
namespace {

using tcmalloc_internal::EnableUnfilteredCollapse;
using tcmalloc_internal::MadviseSampledAllocations;
using tcmalloc_internal::Parameters;
using tcmalloc_internal::ReobserveHugepageBacked;
using ::testing::AnyOf;
using ::testing::ContainsRegex;
using ::testing::HasSubstr;

class GetStatsTest : public ::testing::Test {};

TEST_F(GetStatsTest, Pbtxt) {
  // Trigger a sampled allocation.
  constexpr size_t kSize = 123456;
  void* alloc;
  {
    ScopedAlwaysSample s;
    alloc = ::operator new(kSize);
  }

  const std::string buf = GetStatsInPbTxt();

  std::optional<size_t> fragmentation = MallocExtension::GetNumericProperty(
      "tcmalloc.sampled_internal_fragmentation");
  if (tcmalloc_internal::kSanitizerPresent) {
    EXPECT_THAT(fragmentation, ::testing::Eq(std::nullopt));
    return;
  }
  ASSERT_THAT(fragmentation, ::testing::Ne(std::nullopt));
  EXPECT_GT(*fragmentation, 0);

  // Expect `buf` to be in pbtxt format.
  EXPECT_THAT(buf, ContainsRegex(R"(in_use_by_app: [0-9]+)"));
  EXPECT_THAT(buf, ContainsRegex(R"(page_heap_freelist: [0-9]+)"));
  EXPECT_THAT(buf, ContainsRegex(R"(tcmalloc_huge_page_size: [0-9]+)"));
  EXPECT_THAT(buf, ContainsRegex(R"(pagemap_root_size: [1-9][0-9]*)"));
#if defined(GTEST_USES_PCRE)
  EXPECT_THAT(buf,
              ContainsRegex(absl::StrCat(
                  R"(freelist\s{\s*sizeclass:\s\d+\s*bytes:\s\d+\s*)",
                  R"(num_spans_requested:\s\d+\s*num_spans_returned:\s\d+\s*)",
                  R"(obj_capacity:\s\d+\s*)")));
#endif  // defined(GTEST_USES_PCRE)
  EXPECT_THAT(buf, AnyOf(HasSubstr(R"(page_heap {)"),
                         HasSubstr(R"(huge_page_aware {)")));
  EXPECT_THAT(buf, HasSubstr(R"(gwp_asan {)"));

  EXPECT_THAT(buf, ContainsRegex(R"(mmap_sys_allocator: [0-9]*)"));
  EXPECT_THAT(buf, HasSubstr("memory_release_failures: 0"));

  if (MallocExtension::PerCpuCachesActive()) {
    if (Parameters::capacity_pi() ==
        tcmalloc_internal::CapacityControlMode::kPI) {
      // Normally 0, but we could have out-of-schedule growth if we are unlucky
      // with the timing.
      EXPECT_THAT(buf, ContainsRegex(R"(per_cpu_cache_freelist: [0-9]+)"));
    } else {
      EXPECT_THAT(buf, ContainsRegex(R"(per_cpu_cache_freelist: [1-9][0-9]*)"));
    }
  } else {
    EXPECT_THAT(buf, HasSubstr("per_cpu_cache_freelist: 0"));
  }
  if (MallocExtension::PerCpuCachesActive()) {
    EXPECT_THAT(buf, ContainsRegex(R"(percpu_slab_size: [1-9][0-9]*)"));
    EXPECT_THAT(buf, ContainsRegex(R"(percpu_slab_residence: [1-9][0-9]*)"));
  } else {
    EXPECT_THAT(buf, HasSubstr("percpu_slab_size: 0"));
    EXPECT_THAT(buf, HasSubstr("percpu_slab_residence: 0"));
  }
  EXPECT_THAT(buf, ContainsRegex("(cpus_allowed: [1-9][0-9]*)"));

  EXPECT_THAT(buf, HasSubstr("desired_usage_limit_bytes: -1"));
  EXPECT_THAT(buf,
              HasSubstr(absl::StrCat("profile_sampling_interval: ",
                                     Parameters::profile_sampling_interval())));
  EXPECT_THAT(buf, HasSubstr("limit_hits: 0"));
  EXPECT_THAT(buf,
              HasSubstr(absl::StrCat(
                  "tcmalloc_skip_subrelease_short_interval_ns: ",
                  absl::ToInt64Nanoseconds(
                      Parameters::filler_skip_subrelease_short_interval()))));
  EXPECT_THAT(buf,
              HasSubstr(absl::StrCat(
                  "tcmalloc_skip_subrelease_long_interval_ns: ",
                  absl::ToInt64Nanoseconds(
                      Parameters::filler_skip_subrelease_long_interval()))));
  EXPECT_THAT(
      buf, HasSubstr(absl::StrCat(
               "tcmalloc_skip_subrelease_cold_short_interval_ns: ",
               absl::ToInt64Nanoseconds(
                   Parameters::filler_skip_subrelease_cold_short_interval()))));
  EXPECT_THAT(
      buf, HasSubstr(absl::StrCat(
               "tcmalloc_skip_subrelease_cold_long_interval_ns: ",
               absl::ToInt64Nanoseconds(
                   Parameters::filler_skip_subrelease_cold_long_interval()))));

  EXPECT_THAT(buf, HasSubstr("tcmalloc_release_partial_alloc_pages: true"));

#ifdef NDEBUG
  EXPECT_THAT(buf, HasSubstr("usermode_hugepage_collapse: true"));
#else
  EXPECT_THAT(buf, HasSubstr("usermode_hugepage_collapse: false"));
#endif

  EXPECT_THAT(buf, HasSubstr("back_small_allocations: false"));
  EXPECT_THAT(buf, ContainsRegex("(back_size_threshold_bytes: [1-9][0-9]*)"));

  EXPECT_THAT(buf, HasSubstr("tcmalloc_release_pages_from_huge_region: true"));
  EXPECT_THAT(buf, HasSubstr("tcmalloc_huge_region_adaptive_release: true"));
  if (IsExperimentActive(
          Experiment::TCMALLOC_SONIC_SUBRELEASE_UNBACKED_PAGES_HOLDBACK)) {
    EXPECT_THAT(buf, HasSubstr("subrelease_unbacked_hugepages: false"));
  } else {
    EXPECT_THAT(buf, HasSubstr("subrelease_unbacked_hugepages: true"));
  }
  EXPECT_THAT(buf, HasSubstr(absl::StrCat(
                       "min_hot_access_hint: ",
                       static_cast<int>(Parameters::min_hot_access_hint()))));
  EXPECT_THAT(buf,
              HasSubstr(absl::StrCat(
                  "madvise_cold_regions_nohugepage: ",
                  Parameters::madvise_cold_regions_nohugepage() ==
                          tcmalloc_internal::MadviseRegionsNoHugepage::kEnabled
                      ? "true"
                      : "false")));
  EXPECT_THAT(buf,
              HasSubstr(absl::StrCat(
                  "tcmalloc_release_max_filler_pages: ",
                  Parameters::release_max_filler_pages() ? "true" : "false")));
  EXPECT_THAT(buf, HasSubstr(absl::StrCat(
                       "tcmalloc_track_broken_hugepages: ",
                       Parameters::track_broken_hugepages() ==
                               tcmalloc_internal::TrackBrokenHugepages::kEnabled
                           ? "true"
                           : "false")));
  EXPECT_THAT(buf,
              HasSubstr(absl::StrCat(
                  "tcmalloc_preserve_donated_on_collapse: ",
                  Parameters::preserve_donated_on_collapse() ==
                          tcmalloc_internal::PreserveDonatedOnCollapse::kEnabled
                      ? "true"
                      : "false")));
  EXPECT_THAT(
      buf, HasSubstr(absl::StrCat("tcmalloc_prefer_backed_filler_pages: ",
                                  Parameters::prefer_backed_filler_pages())));
  EXPECT_THAT(buf, HasSubstr(absl::StrCat(
                       "tcmalloc_filler_prefer_released_over_donated: ",
                       Parameters::filler_prefer_released_over_donated())));
  EXPECT_THAT(buf, HasSubstr(absl::StrCat(
                       "tcmalloc_round_enormous_allocs_to_hugepage: ",
                       Parameters::round_enormous_allocs_to_hugepage())));
  EXPECT_THAT(buf, HasSubstr(absl::StrCat(
                       "tcmalloc_min_free_bytes_to_break_dense_hugepage: ",
                       Parameters::min_free_bytes_to_break_dense_hugepage())));
  EXPECT_THAT(buf, HasSubstr(absl::StrCat(
                       "tcmalloc_min_free_bytes_to_break_sparse_hugepage: ",
                       Parameters::min_free_bytes_to_break_sparse_hugepage())));
  EXPECT_THAT(buf,
              HasSubstr(absl::StrCat(
                  "tcmalloc_max_free_bytes_to_collapse_dense_hugepage: ",
                  Parameters::max_free_bytes_to_collapse_dense_hugepage())));
  EXPECT_THAT(buf,
              HasSubstr(absl::StrCat(
                  "tcmalloc_max_free_bytes_to_collapse_sparse_hugepage: ",
                  Parameters::max_free_bytes_to_collapse_sparse_hugepage())));

  EXPECT_THAT(buf,
              HasSubstr(absl::StrCat("tcmalloc_enable_unfiltered_collapse: ",
                                     Parameters::enable_unfiltered_collapse() ==
                                             EnableUnfilteredCollapse::kEnabled
                                         ? "true"
                                         : "false")));
  if (MallocExtension::PerCpuCachesActive()) {
    EXPECT_THAT(buf, ContainsRegex("cpu_caches_touched: [0-9]+"));
    EXPECT_THAT(buf, ContainsRegex("max_cpu_cache_touched: [0-9]+"));
  }

  EXPECT_THAT(buf, HasSubstr("tcmalloc_reobserve_hugepage_backed: false"));

  EXPECT_THAT(buf, HasSubstr(absl::StrCat(
                       "tcmalloc_fix_max_capacity_bug: ",
                       Parameters::fix_max_capacity_bug() ? "true" : "false")));
  EXPECT_THAT(buf, HasSubstr(absl::StrCat(
                       "tcmalloc_cfl_hugepage_occupancy_prioritization: ",
                       Parameters::cfl_hugepage_occupancy_prioritization() ==
                               tcmalloc_internal::central_freelist_internal::
                                   CflHugepageOccupancyPrioritization::kEnabled
                           ? "true"
                           : "false")));

  sized_delete(alloc, kSize);
}

TEST_F(GetStatsTest, ArenaTypeStats) {
  if (tcmalloc_internal::kSanitizerPresent) {
    return;
  }

  const std::string text = MallocExtension::GetStats();
  EXPECT_THAT(text, HasSubstr("MALLOC:   Arena per-type allocations:"));
  EXPECT_THAT(text,
              ContainsRegex(R"(MALLOC:     Span:\s+[0-9]+\.[0-9]{3} MiB)"));
  EXPECT_THAT(text,
              ContainsRegex(R"(MALLOC:     PageMap:\s+[0-9]+\.[0-9]{3} MiB)"));
  EXPECT_THAT(text, Not(HasSubstr("Test:")));
}

TEST_F(GetStatsTest, Parameters) {
  const bool old_hpaa_subrelease = Parameters::hpaa_subrelease();
  Parameters::set_hpaa_subrelease(false);
  ScopedGuardedSamplingInterval guarded_sampling_interval(-1);
  const bool old_per_cpu_caches = Parameters::per_cpu_caches();
#ifdef TCMALLOC_DEPRECATED_PERTHREAD
  Parameters::set_per_cpu_caches(false);
#endif  // TCMALLOC_DEPRECATED_PERTHREAD
  const int64_t old_max_per_cpu_cache_size =
      Parameters::max_per_cpu_cache_size();
  Parameters::set_max_per_cpu_cache_size(-1);
  const int64_t old_max_total_thread_cache_bytes =
      Parameters::max_total_thread_cache_bytes();
  Parameters::set_max_total_thread_cache_bytes(-1);
  ScopedSkipSubreleaseShortInterval skip_subrelease_short(absl::Seconds(2));
  ScopedSkipSubreleaseLongInterval skip_subrelease_long(absl::Seconds(3));
  const absl::Duration old_skip_subrelease_cold_short =
      Parameters::filler_skip_subrelease_cold_short_interval();
  Parameters::set_filler_skip_subrelease_cold_short_interval(absl::Seconds(4));
  const absl::Duration old_skip_subrelease_cold_long =
      Parameters::filler_skip_subrelease_cold_long_interval();
  Parameters::set_filler_skip_subrelease_cold_long_interval(absl::Seconds(5));
  const bool old_track_broken_hugepages =
      Parameters::track_broken_hugepages() ==
      tcmalloc_internal::TrackBrokenHugepages::kEnabled;
  Parameters::set_track_broken_hugepages(false);
  const bool old_preserve_donated_on_collapse =
      Parameters::preserve_donated_on_collapse() ==
      tcmalloc_internal::PreserveDonatedOnCollapse::kEnabled;
  Parameters::set_preserve_donated_on_collapse(false);
  const bool old_collapse_released_hugepages =
      Parameters::collapse_released_hugepages() ==
      tcmalloc_internal::CollapseReleasedHugePages::kEnabled;
  Parameters::set_collapse_released_hugepages(false);
  const bool old_prefer_backed_filler_pages =
      Parameters::prefer_backed_filler_pages() ==
      tcmalloc_internal::PreferBackedPages::kEnabled;
  Parameters::set_prefer_backed_filler_pages(false);
  ScopedFillerPreferReleasedOverDonated filler_prefer_released_over_donated(
      false);
  const bool old_subrelease_order_by_allocation_time =
      Parameters::subrelease_order_by_allocation_time() ==
      tcmalloc_internal::SubreleaseOrderByAllocationTime::kEnabled;
  Parameters::set_subrelease_order_by_allocation_time(false);
  ScopedRoundEnormousAllocsToHugepage round_enormous_allocs_to_hugepage(false);
  ScopedEnableUnfilteredCollapse enable_unfiltered_collapse(false);
  const size_t old_min_free_bytes_to_break_dense_hugepage =
      Parameters::min_free_bytes_to_break_dense_hugepage();
  Parameters::set_min_free_bytes_to_break_dense_hugepage(0);
  const size_t old_min_free_bytes_to_break_sparse_hugepage =
      Parameters::min_free_bytes_to_break_sparse_hugepage();
  Parameters::set_min_free_bytes_to_break_sparse_hugepage(0);
  const size_t old_max_free_bytes_to_collapse_dense_hugepage =
      Parameters::max_free_bytes_to_collapse_dense_hugepage();
  Parameters::set_max_free_bytes_to_collapse_dense_hugepage(0);
  const size_t old_max_free_bytes_to_collapse_sparse_hugepage =
      Parameters::max_free_bytes_to_collapse_sparse_hugepage();
  Parameters::set_max_free_bytes_to_collapse_sparse_hugepage(0);
  ScopedReobserveHugepageBacked reobserve_hugepage_backed(false);
  const hot_cold_t old_min_hot_access_hint = Parameters::min_hot_access_hint();
  ScopedMadviseSampledAllocations s(MadviseSampledAllocations::kDisabled);
  ASSERT_NE(&TCMalloc_Internal_GetBackSmallAllocations, nullptr);
  const bool old_back_small_allocations =
      TCMalloc_Internal_GetBackSmallAllocations();
  TCMalloc_Internal_SetBackSmallAllocations(false);

  std::string buf = MallocExtension::GetStats();
  std::string pbtxt = GetStatsInPbTxt();

  if (!tcmalloc_internal::kSanitizerPresent) {
    EXPECT_THAT(buf, HasSubstr(R"(PARAMETER hpaa_subrelease 0)"));
    EXPECT_THAT(buf,
                HasSubstr(R"(PARAMETER tcmalloc_guarded_sample_parameter -1)"));
#ifdef TCMALLOC_DEPRECATED_PERTHREAD
    EXPECT_THAT(buf, HasSubstr(R"(PARAMETER tcmalloc_per_cpu_caches 0)"));
#endif  // TCMALLOC_DEPRECATED_PERTHREAD
    if (Parameters::capacity_pi() ==
        tcmalloc_internal::CapacityControlMode::kClassic) {
      EXPECT_THAT(buf,
                  HasSubstr(R"(PARAMETER tcmalloc_max_per_cpu_cache_size 0)"));
    }
    EXPECT_THAT(
        buf,
        HasSubstr(R"(PARAMETER tcmalloc_max_total_thread_cache_bytes -1)"));
    EXPECT_THAT(
        buf,
        HasSubstr(R"(PARAMETER tcmalloc_skip_subrelease_short_interval 2s)"));
    EXPECT_THAT(
        buf,
        HasSubstr(R"(PARAMETER tcmalloc_skip_subrelease_long_interval 3s)"));
    EXPECT_THAT(
        buf,
        HasSubstr(
            R"(PARAMETER tcmalloc_skip_subrelease_cold_short_interval 4s)"));
    EXPECT_THAT(
        buf,
        HasSubstr(
            R"(PARAMETER tcmalloc_skip_subrelease_cold_long_interval 5s)"));

    EXPECT_THAT(
        buf, HasSubstr(R"(PARAMETER tcmalloc_release_partial_alloc_pages 1)"));

#ifdef NDEBUG
    EXPECT_THAT(
        buf, HasSubstr(R"(PARAMETER tcmalloc_usermode_hugepage_collapse 1)"));
#else
    EXPECT_THAT(
        buf, HasSubstr(R"(PARAMETER tcmalloc_usermode_hugepage_collapse 0)"));
#endif

    EXPECT_THAT(buf,
                HasSubstr(R"(PARAMETER tcmalloc_back_small_allocations 0)"));
    EXPECT_THAT(
        buf, ContainsRegex("(tcmalloc_back_size_threshold_bytes [1-9][0-9]*)"));

    EXPECT_THAT(
        buf, HasSubstr(R"(PARAMETER tcmalloc_enable_unfiltered_collapse 0)"));

    EXPECT_THAT(
        buf,
        HasSubstr(R"(PARAMETER tcmalloc_release_pages_from_huge_region 1)"));
    EXPECT_THAT(
        buf, HasSubstr(R"(PARAMETER tcmalloc_huge_region_adaptive_release 1)"));
    if (IsExperimentActive(
            Experiment::TCMALLOC_SONIC_SUBRELEASE_UNBACKED_PAGES_HOLDBACK)) {
      EXPECT_THAT(
          buf,
          HasSubstr(R"(PARAMETER tcmalloc_subrelease_unbacked_hugepages 0)"));
      EXPECT_THAT(pbtxt, HasSubstr(R"(subrelease_unbacked_hugepages: false)"));
    } else {
      EXPECT_THAT(
          buf,
          HasSubstr(R"(PARAMETER tcmalloc_subrelease_unbacked_hugepages 1)"));
      EXPECT_THAT(pbtxt, HasSubstr(R"(subrelease_unbacked_hugepages: true)"));
    }
    EXPECT_THAT(
        buf, HasSubstr(absl::StrCat(
                 "PARAMETER madvise_cold_regions_nohugepage ",
                 Parameters::madvise_cold_regions_nohugepage() ==
                         tcmalloc_internal::MadviseRegionsNoHugepage::kEnabled
                     ? 1
                     : 0)));
    EXPECT_THAT(buf, HasSubstr(absl::StrCat(
                         "PARAMETER tcmalloc_release_max_filler_pages ",
                         Parameters::release_max_filler_pages() ? 1 : 0)));
    EXPECT_THAT(buf,
                HasSubstr(R"(PARAMETER tcmalloc_track_broken_hugepages 0)"));
    EXPECT_THAT(
        buf, HasSubstr(R"(PARAMETER tcmalloc_preserve_donated_on_collapse 0)"));
    EXPECT_THAT(
        buf, HasSubstr(R"(PARAMETER tcmalloc_collapse_released_hugepages 0)"));
    EXPECT_THAT(
        buf, HasSubstr(R"(PARAMETER tcmalloc_prefer_backed_filler_pages 0)"));
    EXPECT_THAT(
        buf,
        HasSubstr(
            R"(PARAMETER tcmalloc_filler_prefer_released_over_donated 0)"));
    EXPECT_THAT(
        buf,
        HasSubstr(
            R"(PARAMETER tcmalloc_subrelease_order_by_allocation_time 0)"));
    EXPECT_THAT(
        buf,
        HasSubstr(R"(PARAMETER tcmalloc_round_enormous_allocs_to_hugepage 0)"));
    EXPECT_THAT(
        buf,
        HasSubstr(
            R"(PARAMETER tcmalloc_min_free_bytes_to_break_dense_hugepage 0)"));
    EXPECT_THAT(
        buf,
        HasSubstr(
            R"(PARAMETER tcmalloc_min_free_bytes_to_break_sparse_hugepage 0)"));
    EXPECT_THAT(
        buf,
        HasSubstr(
            R"(PARAMETER tcmalloc_max_free_bytes_to_collapse_dense_hugepage 0)"));
    EXPECT_THAT(
        buf,
        HasSubstr(
            R"(PARAMETER tcmalloc_max_free_bytes_to_collapse_sparse_hugepage 0)"));
    EXPECT_THAT(
        buf, HasSubstr(R"(PARAMETER tcmalloc_madvise_sampled_allocations 0)"));

    EXPECT_THAT(pbtxt, HasSubstr(R"(using_hpaa_subrelease: false)"));
    EXPECT_THAT(pbtxt, HasSubstr(R"(guarded_sample_parameter: -1)"));
    EXPECT_THAT(pbtxt,
                HasSubstr(R"(tcmalloc_madvise_sampled_allocations: false)"));
    EXPECT_THAT(pbtxt, HasSubstr(R"(back_small_allocations: false)"));
    EXPECT_THAT(
        pbtxt, HasSubstr(absl::StrCat(
                   "tcmalloc_release_max_filler_pages: ",
                   Parameters::release_max_filler_pages() ? "true" : "false")));
    EXPECT_THAT(pbtxt, HasSubstr(R"(tcmalloc_track_broken_hugepages: false)"));
    EXPECT_THAT(pbtxt,
                HasSubstr(R"(tcmalloc_preserve_donated_on_collapse: false)"));
    EXPECT_THAT(pbtxt,
                HasSubstr(R"(tcmalloc_collapse_released_hugepages: false)"));
    EXPECT_THAT(pbtxt,
                HasSubstr(R"(tcmalloc_prefer_backed_filler_pages: false)"));
    EXPECT_THAT(
        pbtxt,
        HasSubstr(R"(tcmalloc_filler_prefer_released_over_donated: false)"));
    EXPECT_THAT(
        pbtxt,
        HasSubstr(R"(tcmalloc_subrelease_order_by_allocation_time: false)"));
    EXPECT_THAT(
        pbtxt,
        HasSubstr(R"(tcmalloc_round_enormous_allocs_to_hugepage: false)"));
    EXPECT_THAT(pbtxt,
                HasSubstr(R"(tcmalloc_enable_unfiltered_collapse: false)"));
    EXPECT_THAT(
        pbtxt,
        HasSubstr(R"(tcmalloc_min_free_bytes_to_break_dense_hugepage: 0)"));
    EXPECT_THAT(
        pbtxt,
        HasSubstr(R"(tcmalloc_min_free_bytes_to_break_sparse_hugepage: 0)"));
    EXPECT_THAT(
        pbtxt,
        HasSubstr(R"(tcmalloc_max_free_bytes_to_collapse_dense_hugepage: 0)"));
    EXPECT_THAT(
        pbtxt,
        HasSubstr(R"(tcmalloc_max_free_bytes_to_collapse_sparse_hugepage: 0)"));
#ifdef TCMALLOC_DEPRECATED_PERTHREAD
    EXPECT_THAT(pbtxt, HasSubstr(R"(tcmalloc_per_cpu_caches: false)"));
#endif  // TCMALLOC_DEPRECATED_PERTHREAD
    if (Parameters::capacity_pi() ==
        tcmalloc_internal::CapacityControlMode::kClassic) {
      EXPECT_THAT(pbtxt, HasSubstr(R"(tcmalloc_max_per_cpu_cache_size: 0)"));
    }
    EXPECT_THAT(pbtxt,
                HasSubstr(R"(tcmalloc_max_total_thread_cache_bytes: -1)"));
    EXPECT_THAT(
        pbtxt,
        HasSubstr(R"(tcmalloc_skip_subrelease_short_interval_ns: 2000000000)"));
    EXPECT_THAT(
        pbtxt,
        HasSubstr(R"(tcmalloc_skip_subrelease_long_interval_ns: 3000000000)"));
    EXPECT_THAT(
        pbtxt,
        HasSubstr(
            R"(tcmalloc_skip_subrelease_cold_short_interval_ns: 4000000000)"));
    EXPECT_THAT(
        pbtxt,
        HasSubstr(
            R"(tcmalloc_skip_subrelease_cold_long_interval_ns: 5000000000)"));
    EXPECT_THAT(pbtxt,
                HasSubstr(absl::StrCat(
                    "min_hot_access_hint: ",
                    static_cast<int>(Parameters::min_hot_access_hint()))));

    EXPECT_THAT(buf,
                HasSubstr(R"(PARAMETER tcmalloc_reobserve_hugepage_backed 0)"));

    EXPECT_THAT(buf, HasSubstr(absl::StrCat(
                         "PARAMETER tcmalloc_fix_max_capacity_bug ",
                         Parameters::fix_max_capacity_bug() ? 1 : 0)));
    EXPECT_THAT(buf,
                HasSubstr(absl::StrCat(
                    "PARAMETER tcmalloc_cfl_hugepage_occupancy_prioritization ",
                    Parameters::cfl_hugepage_occupancy_prioritization() ==
                            tcmalloc_internal::central_freelist_internal::
                                CflHugepageOccupancyPrioritization::kEnabled
                        ? 1
                        : 0)));
  }

  Parameters::set_hpaa_subrelease(true);
  Parameters::set_guarded_sampling_interval(
      50 * Parameters::profile_sampling_interval());
  Parameters::set_per_cpu_caches(true);
  Parameters::set_max_per_cpu_cache_size(3 << 20);
  Parameters::set_max_total_thread_cache_bytes(4 << 20);
  Parameters::set_filler_skip_subrelease_short_interval(
      absl::Milliseconds(120250));
  Parameters::set_filler_skip_subrelease_long_interval(
      absl::Milliseconds(180375));
  Parameters::set_filler_skip_subrelease_cold_short_interval(
      absl::Milliseconds(240500));
  Parameters::set_filler_skip_subrelease_cold_long_interval(
      absl::Milliseconds(300625));
  Parameters::set_track_broken_hugepages(true);
  Parameters::set_preserve_donated_on_collapse(true);
  Parameters::set_collapse_released_hugepages(true);
  Parameters::set_prefer_backed_filler_pages(true);
  Parameters::set_filler_prefer_released_over_donated(true);
  Parameters::set_subrelease_order_by_allocation_time(true);
  Parameters::set_round_enormous_allocs_to_hugepage(true);
  Parameters::set_enable_unfiltered_collapse(
      EnableUnfilteredCollapse::kEnabled);
  Parameters::set_min_free_bytes_to_break_dense_hugepage(131072);
  Parameters::set_min_free_bytes_to_break_sparse_hugepage(65536);
  Parameters::set_max_free_bytes_to_collapse_dense_hugepage(122880);
  Parameters::set_max_free_bytes_to_collapse_sparse_hugepage(57344);
  Parameters::set_reobserve_hugepage_backed(ReobserveHugepageBacked::kEnabled);
  Parameters::set_min_hot_access_hint(hot_cold_t{3});
  Parameters::set_madvise_sampled_allocations(
      MadviseSampledAllocations::kEnabled);
  TCMalloc_Internal_SetBackSmallAllocations(true);
  EXPECT_TRUE(TCMalloc_Internal_GetBackSmallAllocations());

  buf = MallocExtension::GetStats();
  pbtxt = GetStatsInPbTxt();

  if (!tcmalloc_internal::kSanitizerPresent) {
    // Sampled and cold allocators always report 1; check that none report 0.
    EXPECT_THAT(buf, Not(HasSubstr(R"(PARAMETER hpaa_subrelease 0)")));
    EXPECT_THAT(buf,
                HasSubstr(R"(PARAMETER tcmalloc_guarded_sample_parameter 50)"));
    EXPECT_THAT(
        buf,
        HasSubstr(
            R"(PARAMETER desired_usage_limit_bytes 18446744073709551615)"));
    EXPECT_THAT(buf, HasSubstr(R"(PARAMETER tcmalloc_per_cpu_caches 1)"));
    if (Parameters::capacity_pi() ==
        tcmalloc_internal::CapacityControlMode::kClassic) {
      EXPECT_THAT(
          buf,
          HasSubstr(R"(PARAMETER tcmalloc_max_per_cpu_cache_size 3145728)"));
    }
    EXPECT_THAT(
        buf, HasSubstr(
                 R"(PARAMETER tcmalloc_max_total_thread_cache_bytes 4194304)"));
    EXPECT_THAT(
        buf,
        HasSubstr(
            R"(PARAMETER tcmalloc_skip_subrelease_short_interval 2m0.25s)"));
    EXPECT_THAT(
        buf,
        HasSubstr(
            R"(PARAMETER tcmalloc_skip_subrelease_long_interval 3m0.375s)"));
    EXPECT_THAT(
        buf,
        HasSubstr(
            R"(PARAMETER tcmalloc_skip_subrelease_cold_short_interval 4m0.5s)"));
    EXPECT_THAT(
        buf,
        HasSubstr(
            R"(PARAMETER tcmalloc_skip_subrelease_cold_long_interval 5m0.625s)"));
    EXPECT_THAT(buf,
                HasSubstr(R"(PARAMETER tcmalloc_track_broken_hugepages 1)"));
    EXPECT_THAT(
        buf, HasSubstr(R"(PARAMETER tcmalloc_preserve_donated_on_collapse 1)"));
    EXPECT_THAT(
        buf, HasSubstr(R"(PARAMETER tcmalloc_collapse_released_hugepages 1)"));
    EXPECT_THAT(
        buf, HasSubstr(R"(PARAMETER tcmalloc_prefer_backed_filler_pages 1)"));
    EXPECT_THAT(
        buf,
        HasSubstr(
            R"(PARAMETER tcmalloc_filler_prefer_released_over_donated 1)"));
    EXPECT_THAT(buf,
                HasSubstr(R"(PARAMETER tcmalloc_reobserve_hugepage_backed 1)"));
    EXPECT_THAT(
        buf,
        HasSubstr(
            R"(PARAMETER tcmalloc_subrelease_order_by_allocation_time 1)"));
    EXPECT_THAT(
        buf,
        HasSubstr(R"(PARAMETER tcmalloc_round_enormous_allocs_to_hugepage 1)"));
    EXPECT_THAT(
        buf, HasSubstr(R"(PARAMETER tcmalloc_enable_unfiltered_collapse 1)"));
    EXPECT_THAT(
        buf,
        HasSubstr(
            R"(PARAMETER tcmalloc_min_free_bytes_to_break_dense_hugepage 131072)"));
    EXPECT_THAT(
        buf,
        HasSubstr(
            R"(PARAMETER tcmalloc_min_free_bytes_to_break_sparse_hugepage 65536)"));
    EXPECT_THAT(
        buf,
        HasSubstr(
            R"(PARAMETER tcmalloc_max_free_bytes_to_collapse_dense_hugepage 122880)"));
    EXPECT_THAT(
        buf,
        HasSubstr(
            R"(PARAMETER tcmalloc_max_free_bytes_to_collapse_sparse_hugepage 57344)"));
    EXPECT_THAT(
        buf, HasSubstr(R"(PARAMETER tcmalloc_madvise_sampled_allocations 1)"));
    EXPECT_THAT(buf,
                HasSubstr(R"(PARAMETER tcmalloc_back_small_allocations 1)"));

    EXPECT_THAT(pbtxt, Not(HasSubstr(R"(using_hpaa_subrelease: false)")));
    EXPECT_THAT(pbtxt, HasSubstr(R"(guarded_sample_parameter: 50)"));
    EXPECT_THAT(pbtxt, HasSubstr(R"(desired_usage_limit_bytes: -1)"));
    EXPECT_THAT(pbtxt, HasSubstr(R"(hard_usage_limit_bytes: -1)"));
    EXPECT_THAT(pbtxt, HasSubstr(R"(tcmalloc_per_cpu_caches: true)"));
    if (Parameters::capacity_pi() ==
        tcmalloc_internal::CapacityControlMode::kClassic) {
      EXPECT_THAT(pbtxt,
                  HasSubstr(R"(tcmalloc_max_per_cpu_cache_size: 3145728)"));
    }
    EXPECT_THAT(pbtxt,
                HasSubstr(R"(tcmalloc_max_total_thread_cache_bytes: 4194304)"));
    EXPECT_THAT(
        pbtxt,
        HasSubstr(
            R"(tcmalloc_skip_subrelease_short_interval_ns: 120250000000)"));
    EXPECT_THAT(
        pbtxt,
        HasSubstr(
            R"(tcmalloc_skip_subrelease_long_interval_ns: 180375000000)"));
    EXPECT_THAT(
        pbtxt,
        HasSubstr(
            R"(tcmalloc_skip_subrelease_cold_short_interval_ns: 240500000000)"));
    EXPECT_THAT(
        pbtxt,
        HasSubstr(
            R"(tcmalloc_skip_subrelease_cold_long_interval_ns: 300625000000)"));
    EXPECT_THAT(pbtxt, HasSubstr(R"(tcmalloc_track_broken_hugepages: true)"));
    EXPECT_THAT(pbtxt,
                HasSubstr(R"(tcmalloc_preserve_donated_on_collapse: true)"));
    EXPECT_THAT(pbtxt,
                HasSubstr(R"(tcmalloc_collapse_released_hugepages: true)"));
    EXPECT_THAT(pbtxt,
                HasSubstr(R"(tcmalloc_prefer_backed_filler_pages: true)"));
    EXPECT_THAT(
        pbtxt,
        HasSubstr(R"(tcmalloc_filler_prefer_released_over_donated: true)"));
    EXPECT_THAT(
        pbtxt,
        HasSubstr(R"(tcmalloc_subrelease_order_by_allocation_time: true)"));
    EXPECT_THAT(
        pbtxt,
        HasSubstr(R"(tcmalloc_round_enormous_allocs_to_hugepage: true)"));
    EXPECT_THAT(pbtxt,
                HasSubstr(R"(tcmalloc_enable_unfiltered_collapse: true)"));
    EXPECT_THAT(
        pbtxt,
        HasSubstr(
            R"(tcmalloc_min_free_bytes_to_break_dense_hugepage: 131072)"));
    EXPECT_THAT(
        pbtxt,
        HasSubstr(
            R"(tcmalloc_min_free_bytes_to_break_sparse_hugepage: 65536)"));
    EXPECT_THAT(
        pbtxt,
        HasSubstr(
            R"(tcmalloc_max_free_bytes_to_collapse_dense_hugepage: 122880)"));
    EXPECT_THAT(
        pbtxt,
        HasSubstr(
            R"(tcmalloc_max_free_bytes_to_collapse_sparse_hugepage: 57344)"));
    EXPECT_THAT(pbtxt,
                HasSubstr(R"(tcmalloc_reobserve_hugepage_backed: true)"));
    EXPECT_THAT(pbtxt, HasSubstr(R"(min_hot_access_hint: 3)"));
    EXPECT_THAT(pbtxt,
                HasSubstr(R"(tcmalloc_madvise_sampled_allocations: true)"));
    EXPECT_THAT(pbtxt, HasSubstr(R"(back_small_allocations: true)"));
  }

  Parameters::set_hpaa_subrelease(old_hpaa_subrelease);
  Parameters::set_per_cpu_caches(old_per_cpu_caches);
  Parameters::set_max_per_cpu_cache_size(old_max_per_cpu_cache_size);
  Parameters::set_max_total_thread_cache_bytes(
      old_max_total_thread_cache_bytes);
  Parameters::set_filler_skip_subrelease_cold_short_interval(
      old_skip_subrelease_cold_short);
  Parameters::set_filler_skip_subrelease_cold_long_interval(
      old_skip_subrelease_cold_long);
  Parameters::set_track_broken_hugepages(old_track_broken_hugepages);
  Parameters::set_preserve_donated_on_collapse(
      old_preserve_donated_on_collapse);
  Parameters::set_collapse_released_hugepages(old_collapse_released_hugepages);
  Parameters::set_prefer_backed_filler_pages(old_prefer_backed_filler_pages);
  Parameters::set_subrelease_order_by_allocation_time(
      old_subrelease_order_by_allocation_time);
  Parameters::set_min_free_bytes_to_break_dense_hugepage(
      old_min_free_bytes_to_break_dense_hugepage);
  Parameters::set_min_free_bytes_to_break_sparse_hugepage(
      old_min_free_bytes_to_break_sparse_hugepage);
  Parameters::set_max_free_bytes_to_collapse_dense_hugepage(
      old_max_free_bytes_to_collapse_dense_hugepage);
  Parameters::set_max_free_bytes_to_collapse_sparse_hugepage(
      old_max_free_bytes_to_collapse_sparse_hugepage);
  Parameters::set_min_hot_access_hint(old_min_hot_access_hint);
  TCMalloc_Internal_SetBackSmallAllocations(old_back_small_allocations);
}

TEST_F(GetStatsTest, StackDepth) {
  GTEST_SKIP() << "Skipping";

  // We run a thread with a limited stack size to confirm that we do not use too
  // much stack space gathering statistics.  Some threads that gather statistics
  // may be using small stack sizes and this ensures they are unlikely to stack
  // overflow.
  //
  // Running out of stack space will manifest as a segmentation fault.
  const size_t max_stack_depth = std::max<size_t>(
         64 * 1024
      ,
      PTHREAD_STACK_MIN);

  struct Args {
    bool plaintext;
    std::string output;
  };

  Args args;

  // We use raw pthreads to have control of the stack size.
  pthread_t stats_thread;
  pthread_attr_t thread_attributes;

  ASSERT_EQ(pthread_attr_init(&thread_attributes), 0);
  ASSERT_EQ(pthread_attr_setstacksize(&thread_attributes, max_stack_depth), 0);

  auto get_stats = +[](void* arg) {
    Args* args = static_cast<Args*>(arg);

    if (args->plaintext) {
      args->output = MallocExtension::GetStats();
    } else {
      args->output = GetStatsInPbTxt();
    }
    return static_cast<void*>(nullptr);
  };

  for (auto plaintext : {false, true}) {
    SCOPED_TRACE(absl::StrCat("plaintext: ", plaintext));

    args.plaintext = plaintext;
    args.output.clear();
    ASSERT_EQ(
        pthread_create(&stats_thread, &thread_attributes, get_stats, &args), 0);
    ASSERT_EQ(pthread_join(stats_thread, nullptr), 0);
#if !(defined(ABSL_HAVE_ADDRESS_SANITIZER) ||   \
      defined(ABSL_HAVE_HWADDRESS_SANITIZER) || \
      defined(ABSL_HAVE_LEAK_SANITIZER) ||      \
      defined(ABSL_HAVE_MEMORY_SANITIZER) ||    \
      defined(ABSL_HAVE_THREAD_SANITIZER))
    // We won't have data if we are running under a sanitizer, but everything
    // should run cleanly.
    EXPECT_FALSE(args.output.empty());
#endif
  }

  ASSERT_EQ(pthread_attr_destroy(&thread_attributes), 0);
}

TEST_F(GetStatsTest, RequiredBufferSizes) {
  if (&MallocExtension_Internal_GetStatsInPbtxt == nullptr) {
    GTEST_SKIP() << "Not linked against malloc";
  }

  const int kLargeBufferSize = 3 << 20;
  const int kSmallBufferSize = 16 << 10;
  std::string buf;
  buf.resize(kLargeBufferSize);

  const int actual_large =
      MallocExtension_Internal_GetStatsInPbtxt(&buf[0], kLargeBufferSize);
  // This should be enough space.
  EXPECT_LE(actual_large, kLargeBufferSize);

  const int actual_small =
      MallocExtension_Internal_GetStatsInPbtxt(&buf[0], kSmallBufferSize);
  // But the small buffer will probably overflow.  Relax test if we don't have
  // per-CPU caches or HPAA.
  if (MallocExtension::PerCpuCachesActive() ||
      MallocExtension::GetNumericProperty("tcmalloc.page_algorithm")
              .value_or(0) == 1) {
    EXPECT_GT(actual_small, kSmallBufferSize);
  }

  // The required bytes should be similar.
  EXPECT_LE(std::abs(actual_large - actual_small), 8192);
}

TEST_F(GetStatsTest, Latency) {
  const absl::Time start_stats = absl::Now();
  const std::string stats = MallocExtension::GetStats();
  const absl::Duration stats_elapsed = absl::Now() - start_stats;

  const absl::Time start_pbtxt = absl::Now();
  const std::string pbtxt = GetStatsInPbTxt();
  const absl::Duration pbtxt_elapsed = absl::Now() - start_pbtxt;

  if (!tcmalloc_internal::kSanitizerPresent) {
    EXPECT_FALSE(stats.empty());
    EXPECT_FALSE(pbtxt.empty());
  }
  EXPECT_LT(stats_elapsed, absl::Seconds(1));
  EXPECT_LT(pbtxt_elapsed, absl::Seconds(1));
}

TEST_F(GetStatsTest, HugeRegionTimeseries) {
  if (tcmalloc_internal::kSanitizerPresent) {
    return;
  }

  const std::string initial = MallocExtension::GetStats();
  if (!absl::StrContains(initial, "HugePageAwareAllocator")) {
    return;
  }

  // Allocate enough >1-hugepage buffers (each ~2.1 MiB, donating ~1.9 MiB of
  // slack) to cross HugePageAwareAllocator's 64 MiB donated-slack threshold so
  // at least one HugeRegion is contributed and used.
  constexpr size_t kAllocSize = 2100 * 1024;
  constexpr int kNumAllocs = 40;
  std::vector<void*> ptrs;
  ptrs.reserve(kNumAllocs);
  for (int i = 0; i < kNumAllocs; ++i) {
    void* p = ::operator new(kAllocSize);
    ASSERT_NE(p, nullptr);
    ptrs.push_back(p);
  }
  for (int i = 0; i < kNumAllocs / 2; ++i) {
    sized_delete(ptrs[i], kAllocSize);
    ptrs[i] = nullptr;
  }

  const std::string text = MallocExtension::GetStats();
  EXPECT_THAT(text, HasSubstr("HugeRegionSet: recent usage range:"));
  EXPECT_THAT(text, HasSubstr("HugeRegionSet: recent free backed range:"));
  EXPECT_THAT(text, HasSubstr("HugeRegionSet: Usage timeseries "));

  const std::string pbtxt = GetStatsInPbTxt();
  EXPECT_THAT(pbtxt, HasSubstr("huge_region_usage_stats {"));
  EXPECT_THAT(pbtxt, HasSubstr("huge_region_free_backed_stats {"));
  EXPECT_THAT(pbtxt, HasSubstr("huge_region_usage_history {"));
  EXPECT_THAT(pbtxt, HasSubstr("huge_region_free_backed_history {"));
  EXPECT_THAT(pbtxt, HasSubstr("huge_region_activity_history {"));

  for (void* p : ptrs) {
    if (p != nullptr) {
      sized_delete(p, kAllocSize);
    }
  }
}

}  // namespace
}  // namespace tcmalloc

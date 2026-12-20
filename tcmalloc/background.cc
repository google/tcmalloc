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

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <limits>

#include "absl/base/attributes.h"
#include "absl/base/call_once.h"
#include "absl/base/const_init.h"
#include "absl/base/thread_annotations.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "tcmalloc/central_freelist.h"
#include "tcmalloc/central_freelist_options.h"
#include "tcmalloc/common.h"
#include "tcmalloc/cpu_cache.h"
#include "tcmalloc/internal/logging.h"
#include "tcmalloc/internal/percpu.h"
#include "tcmalloc/internal_malloc_extension.h"
#include "tcmalloc/malloc_extension.h"
#include "tcmalloc/parameters.h"
#include "tcmalloc/static_vars.h"
#include "tcmalloc/stats.h"

namespace tcmalloc {
namespace tcmalloc_internal {
namespace {

ABSL_CONST_INIT absl::Mutex background_mutex(absl::kConstInit);

bool BackgroundProcessActionsDisabled(void*) {
  return !Parameters::background_process_actions_enabled();
}

}  // namespace
}  // namespace tcmalloc_internal
}  // namespace tcmalloc

extern "C" {

void MallocExtension_Internal_SetBackgroundProcessActionsEnabled(bool value) {
  absl::MutexLock l(tcmalloc::tcmalloc_internal::background_mutex);
  tcmalloc::tcmalloc_internal::Parameters::
      set_background_process_actions_enabled(value);
}

}  // extern "C"

// Release memory to the system at a constant rate.
void MallocExtension_Internal_ProcessBackgroundActions() {
  using ::tcmalloc::tcmalloc_internal::Parameters;
  using ::tcmalloc::tcmalloc_internal::tc_globals;

  tcmalloc::MallocExtension::MarkThreadIdle();

  absl::Time prev_time = absl::Now();
  absl::Time last_drain = prev_time;
  absl::Time last_shuffle = prev_time;
  absl::Time last_size_class_resize = prev_time;
  absl::Time last_size_class_max_capacity_resize = prev_time;
  absl::Time last_hpaa_hugepage_check = prev_time;
  absl::Time last_cfl_subspan_subrelease = prev_time;

#ifndef TCMALLOC_INTERNAL_SMALL_BUT_SLOW
  absl::Time last_transfer_cache_plunder_check = prev_time;
  absl::Time last_transfer_cache_resize_check = prev_time;
#endif

  // We use a separate release rate smoother from the one used by
  // ReleaseMemoryToSystem because a) we want to maintain a constant background
  // release rate, regardless of whether the user is releasing memory; and b) we
  // want to separately account for pages released by ProcessBackgroundActions.
  tcmalloc::tcmalloc_internal::ConstantRatePageAllocatorReleaser releaser;

  // We guard actions under background_mutex to ensure concurrent invocations
  // are serialized and SetBackgroundProcessActionsEnabled(false) waits for any
  // in-flight iteration to complete.
  absl::MutexLock l(tcmalloc::tcmalloc_internal::background_mutex);
  // TODO(b/527641380): ScopedBackgroundProcessActionsEnabled does not work as
  // intended if actions are temporarily disabled and re-enabled, as the
  // background thread exits this loop and terminates permanently.
  while (tcmalloc::MallocExtension::GetBackgroundProcessActionsEnabled()) {
    const absl::Duration sleep_time =
        tcmalloc::MallocExtension::GetBackgroundProcessSleepInterval();

    // Drain inactive per-cpu caches once per cpu_cache_shuffle_period.
    //
    // We use a longer 30 sleep cycle drain period to make sure that caches
    // are indeed idle. Drain drains entire cache, as opposed to cache shuffle
    // for instance that only shrinks a cache by a few objects at a time. So, we
    // might have larger performance degradation if we use a shorter drain
    // interval and drain caches that weren't supposed to.
    const absl::Duration cpu_cache_drain_period = 30 * sleep_time;

    // Shuffle per-cpu caches once per cpu_cache_shuffle_period.
    const absl::Duration cpu_cache_shuffle_period = 5 * sleep_time;

    const absl::Duration size_class_resize_period =
        tc_globals.cpu_cache().size_class_resize_period();

    // See if we should resize max capacities and/or the entire slab
    // once per size_class_max_capacity_resize_period. This period is
    // coprime to cpu_cache_shuffle_period and cpu_cache_shuffle_period.
    const absl::Duration size_class_max_capacity_resize_period =
        29 * sleep_time;

#ifndef TCMALLOC_INTERNAL_SMALL_BUT_SLOW
    // We drain unused objects from the transfer caches once per
    // transfer_cache_plunder_period.
    const absl::Duration transfer_cache_plunder_period = 5 * sleep_time;
    // Resize transfer caches once per transfer_cache_resize_period.
    const absl::Duration transfer_cache_resize_period = 2 * sleep_time;
#endif

    // Iterate through hugepage trackers in TCMalloc's HugePageFiller. Apply
    // different treatments (e.g. usermode collapse, custom name sampled VMAs,
    // etc.) once every hpaa_hugepage_check_period.
    const absl::Duration hpaa_hugepage_check_period = 5 * sleep_time;
    const absl::Duration cfl_subspan_subrelease_period = 5 * sleep_time;

    absl::Time now = absl::Now();

    // We follow the cache hierarchy in TCMalloc from outermost (per-CPU) to
    // innermost (the page heap).  Freeing up objects at one layer can help
    // aid memory coalescing for inner caches.

    if (tcmalloc::MallocExtension::PerCpuCachesActive()) {
      // Accelerate fences as part of this operation by registering this
      // thread with rseq.  While this is not strictly required to succeed, we
      // do not expect an inconsistent state for rseq (some threads registered
      // and some threads unable to).
      TC_CHECK(tcmalloc::tcmalloc_internal::subtle::percpu::IsFast());

      // Try to drain per-cpu caches once every cpu_cache_drain_period
      // when enabled.
      if (now - last_drain >= cpu_cache_drain_period) {
        tc_globals.cpu_cache().TryDrainingCaches();
        last_drain = now;
      }

      if (tc_globals.cpu_cache().capacity_pi() ==
          tcmalloc::tcmalloc_internal::CapacityControlMode::kPI) {
        if (now - last_size_class_resize >= size_class_resize_period) {
          std::array<float, tcmalloc::tcmalloc_internal::kNumClasses>
              max_uncapped_desire;
          tc_globals.cpu_cache().ResizeSizeClassesPI(max_uncapped_desire);
          last_size_class_resize = now;

          // NOTE: If resize_size_class_max_capacity() is false, we will also
          // not attempt to resize the slab in PI mode, as there is nothing to
          // drive the increased demand.
          if (Parameters::resize_size_class_max_capacity() &&
              now - last_size_class_max_capacity_resize >=
                  size_class_max_capacity_resize_period) {
            tc_globals.cpu_cache().ResizeSizeClassMaxCapacitiesPI(
                max_uncapped_desire,
                Parameters::per_cpu_caches_dynamic_slab_enabled());
            last_size_class_max_capacity_resize = now;
          }
        }
      } else {
        TC_ASSERT_EQ(
            tc_globals.cpu_cache().capacity_pi(),
            tcmalloc::tcmalloc_internal::CapacityControlMode::kClassic);
        if (now - last_shuffle >= cpu_cache_shuffle_period) {
          tc_globals.cpu_cache().ShuffleCpuCaches();
          last_shuffle = now;
        }

        if (now - last_size_class_resize >= size_class_resize_period) {
          tc_globals.cpu_cache().ResizeSizeClassesClassic();
          last_size_class_resize = now;
        }

        // See if we want to grow the slab and/or resize max capacities.
        if (now - last_size_class_max_capacity_resize >=
            size_class_max_capacity_resize_period) {
          if (Parameters::resize_size_class_max_capacity()) {
            tc_globals.cpu_cache().ResizeSizeClassMaxCapacitiesClassic();
          }
          if (Parameters::per_cpu_caches_dynamic_slab_enabled()) {
            tc_globals.cpu_cache().ResizeSlabIfNeeded();
          }
          last_size_class_max_capacity_resize = now;
        }
      }

      tc_globals.cpu_cache().ClearTouchedCpus();
    }

      tc_globals.sharded_transfer_cache().Plunder();

#ifndef TCMALLOC_INTERNAL_SMALL_BUT_SLOW
      // Try to plunder and reclaim unused objects from transfer caches.
      if (now - last_transfer_cache_plunder_check >=
          transfer_cache_plunder_period) {
        tc_globals.transfer_cache().TryPlunder();
        last_transfer_cache_plunder_check = now;
      }

      if (now - last_transfer_cache_resize_check >=
          transfer_cache_resize_period) {
        tc_globals.transfer_cache().TryResizingCaches();
        last_transfer_cache_resize_check = now;
      }
#endif

      if (now - last_hpaa_hugepage_check >= hpaa_hugepage_check_period) {
        tc_globals.page_allocator().TreatHugepageTrackers(
            Parameters::usermode_hugepage_collapse(), /*pageflags=*/nullptr,
            /*residency=*/nullptr);
        last_hpaa_hugepage_check = now;
      }

      // If time goes backwards, we would like to cap the release rate at 0.
      //
      // TODO(b/495452446): Improve test coverage and possibly move to working
      // integer space entirely.
      double calculated_bytes =
          static_cast<size_t>(Parameters::background_release_rate()) *
          absl::ToDoubleSeconds(now - prev_time);
      constexpr double kMaxSsize =
          static_cast<double>(std::numeric_limits<ssize_t>::max());

      // Clamp in floating point before converting.
      ssize_t bytes_to_release = 0;
      if (calculated_bytes >= kMaxSsize) {
        bytes_to_release = std::numeric_limits<ssize_t>::max();
      } else if (calculated_bytes > 0) {
        bytes_to_release = static_cast<ssize_t>(calculated_bytes);
      }

      // If release rate is set to 0, do not release memory to system. However,
      // if we want to release free and backed hugepages from HugeRegion,
      // ReleaseMemoryToSystem should be able to release those pages to the
      // system even with bytes_to_release = 0.
      if (bytes_to_release > 0 ||
          Parameters::release_pages_from_huge_region()) {
        releaser.Release(bytes_to_release,
                         /*reason=*/tcmalloc::tcmalloc_internal::
                             PageReleaseReason::kProcessBackgroundActions);
      }

      const size_t background_release_rate =
          static_cast<size_t>(Parameters::background_release_rate());
      if (Parameters::cfl_subspan_subrelease() ==
              tcmalloc::tcmalloc_internal::central_freelist_internal::
                  CflSubspanSubrelease::kEnabled &&
          Parameters::hpaa_subrelease() && background_release_rate > 0 &&
          now - last_cfl_subspan_subrelease >= cfl_subspan_subrelease_period) {
        const absl::Duration elapsed = std::min(
            now - last_cfl_subspan_subrelease, cfl_subspan_subrelease_period);
        const double cfl_calculated_bytes =
            background_release_rate * absl::ToDoubleSeconds(elapsed);
        size_t cfl_bytes_budget = 0;
        if (cfl_calculated_bytes >= kMaxSsize) {
          cfl_bytes_budget =
              static_cast<size_t>(std::numeric_limits<ssize_t>::max());
        } else if (cfl_calculated_bytes > 0) {
          cfl_bytes_budget = static_cast<size_t>(cfl_calculated_bytes);
        }
        constexpr size_t kMaxSpansPerClassPerCycle = 64;
        size_t cfl_released_bytes = 0;
        for (int size_class = 1;
             size_class < tcmalloc::tcmalloc_internal::kNumClasses &&
             cfl_released_bytes < cfl_bytes_budget;
             ++size_class) {
          cfl_released_bytes += tc_globals.central_freelist(size_class)
                                    .SubreleaseStrandedSpans(
                                        kMaxSpansPerClassPerCycle,
                                        cfl_bytes_budget - cfl_released_bytes);
        }
        last_cfl_subspan_subrelease = now;
      }

      prev_time = now;

      tcmalloc::tcmalloc_internal::background_mutex.AwaitWithTimeout(
          absl::Condition(
              &tcmalloc::tcmalloc_internal::BackgroundProcessActionsDisabled,
              nullptr),
          sleep_time);
  }
}

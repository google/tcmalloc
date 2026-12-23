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

#include "tcmalloc/static_vars.h"

#include <stddef.h>

#include <atomic>
#include <cstring>

#include "absl/base/attributes.h"
#include "absl/base/call_once.h"
#include "absl/base/internal/spinlock.h"
#include "absl/base/optimization.h"
#include "absl/types/span.h"
#include "tcmalloc/arena.h"
#include "tcmalloc/common.h"
#include "tcmalloc/experiment.h"
#include "tcmalloc/experiment_config.h"
#include "tcmalloc/guarded_page_allocator.h"
#include "tcmalloc/internal/cache_topology.h"
#include "tcmalloc/internal/config.h"
#include "tcmalloc/internal/environment.h"
#include "tcmalloc/internal/logging.h"
#include "tcmalloc/internal/mincore.h"
#include "tcmalloc/internal/numa.h"
#include "tcmalloc/internal/parameter_accessors.h"
#include "tcmalloc/internal/percpu.h"
#include "tcmalloc/internal/percpu_state.h"
#include "tcmalloc/internal/size_class_info.h"
#include "tcmalloc/internal/sysinfo.h"
#include "tcmalloc/malloc_extension.h"
#include "tcmalloc/page_allocator.h"
#include "tcmalloc/parameters.h"
#include "tcmalloc/sizemap.h"
#include "tcmalloc/span.h"
#include "tcmalloc/transfer_cache.h"

GOOGLE_MALLOC_SECTION_BEGIN
namespace tcmalloc {
namespace tcmalloc_internal {
#ifndef TCMALLOC_INTERNAL_LEGACY_LOCKING2
alignas(ABSL_CACHELINE_SIZE)
#endif
    ABSL_CONST_INIT absl::base_internal::SpinLock
    pageheap_lock(absl::base_internal::SCHEDULE_KERNEL_ONLY);

// We expect tc_globals to be in a zero-initialized section (.bss). This is
// important to keep binary size smaller. But there is no easy way to enforce
// this during compilation. ABSL_ATTRIBUTE_SECTION_VARIABLE(.bss) does it,
// but it places the variable in .bss section, while we want it to be in
// google_malloc_bss. And compiler does not like
// ABSL_ATTRIBUTE_SECTION_VARIABLE(google_malloc_bss). So instead,
// we check this in arena_test.cc (a random test) by declaring another
// global Static variable with ABSL_ATTRIBUTE_SECTION_VARIABLE(.bss).
TCMALLOC_ATTRIBUTE_NO_DESTROY ABSL_CONST_INIT Static tc_globals
    TCMALLOC_SMALL_MODEL;

size_t Static::metadata_bytes() {
  const size_t internal_dependencies_size = sizeof(pageheap_lock) +
                                            sizeof(CacheTopology::Instance()) +
                                            sizeof(PerCpuState::state());

  const size_t allocated =
      arena().allocated() + AddressRegionFactory::InternalBytesAllocated();
  return sizeof(*this) + allocated + internal_dependencies_size;
}

size_t Static::pagemap_residence() {
  // Determine residence of the root node of the pagemap.
  return MInCore::residence(&pagemap_, sizeof(pagemap_));
}

namespace {

bool GetBoolEnvVar(const char* name) {
  const char* e = thread_safe_getenv(name);
  if (e != nullptr) {
    if (e[0] == '\0' || (e[0] == '0' && e[1] == '\0')) {
      return false;
    }
    if (e[0] == '1' && e[1] == '\0') {
      return true;
    }
    TC_BUG("bad env var '%s'", e);
  }

  return false;
}

bool DeferPerCpuCaches() {
  return GetBoolEnvVar("TCMALLOC_DEFER_PER_CPU_CACHES");
}

bool NonFlexibleSizeClasses() {
  ABSL_CONST_INIT static absl::once_flag flag;
  ABSL_CONST_INIT static bool v = false;
  absl::base_internal::LowLevelCallOnce(
      &flag, []() { v = GetBoolEnvVar("TCMALLOC_NON_FLEXIBLE_SIZE_CLASSES"); });
  return v;
}

}  // namespace

SizeClassConfiguration Static::size_class_configuration() {
  if (IsExperimentActive(Experiment::TEST_ONLY_TCMALLOC_POW2_SIZECLASS)) {
    return SizeClassConfiguration::kPow2Only;
  }
  if (NonFlexibleSizeClasses()) {
    return SizeClassConfiguration::kReuseRelaxedBelow64;
  }
  return SizeClassConfiguration::kFlexibleNoReuse;
}

void Static::ActivateCpuCacheIfNecessary() {
  InitIfNecessary();
  if (CpuCacheActive()) {
    return;
  }
  if (!Parameters::per_cpu_caches() || !subtle::percpu::IsFast()) {
    return;
  }

  AllocationGuardSpinLockHolder l(init_lock_);
  if (!CpuCacheActive()) {
    cpu_cache().Activate();
    cpu_cache_active_.store(true, std::memory_order_release);
  }
}

ABSL_ATTRIBUTE_COLD ABSL_ATTRIBUTE_NOINLINE void Static::SlowInitIfNecessary() {
  AllocationGuardSpinLockHolder init_l(init_lock_);

  // double-checked locking
  if (IsInited()) {
    return;
  }

  {
    PageHeapSpinLockHolder l;

    numa_topology_.Init();
    TC_CHECK(sizemap_.Init(SizeMap::CurrentClasses().classes));
    system_allocator_.Init(numa_topology_, kMinMmapAlloc);
    sampledallocation_allocator_.Init(arena_);
    span_allocator_.Init(arena_);
    threadcache_allocator_.Init(arena_);
    linked_sample_allocator_.Init(arena_);
    sampled_allocation_recorder_.Init(sampledallocation_allocator_);
    peak_heap_tracker_.Init(sampledallocation_allocator_);

    // Verify we can determine the number of CPUs now, since we will need it
    // later for per-CPU caches and initializing the cache topology.
    if (ABSL_PREDICT_FALSE(!NumCPUsMaybe().has_value())) {
      TCMalloc_Internal_SetPerCpuCachesEnabledNoBuildRequirement(false);
    }
    (void)subtle::percpu::IsFast();
    PerCpuState::state().Init();
    CacheTopology::Instance().Init();
    cpu_cache().Init();

    Parameters::InitializeFromExperiments();

    // Do a bit of sanitizing: make sure central_cache is aligned properly
    TC_CHECK_EQ((sizeof(transfer_cache_) % ABSL_CACHELINE_SIZE), 0);
    transfer_cache_.Init();
    // The constructor of the sharded transfer cache leaves it in a disabled
    // state.
    sharded_transfer_cache_.Init();
    new (page_allocator_.memory) PageAllocator;
    guardedpage_allocator_.Init(/*max_allocated_pages=*/64,
                                /*total_pages=*/128);
  }

  if (!DeferPerCpuCaches() && Parameters::per_cpu_caches() &&
      subtle::percpu::IsFast()) {
    cpu_cache().Activate();
    cpu_cache_active_.store(true, std::memory_order_release);
  }

  // Publish only after activation, so that threads racing to make their first
  // allocation wait on init_lock_ rather than starting on per-thread caches.
  inited_.store(true, std::memory_order_release);
}

}  // namespace tcmalloc_internal
}  // namespace tcmalloc
GOOGLE_MALLOC_SECTION_END

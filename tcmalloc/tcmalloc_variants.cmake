# Copyright 2026 The TCMalloc Authors
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     https://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

# CMake variant helper for TCMalloc
function(tcmalloc_cc_library_variants)
  cmake_parse_arguments(TCMALLOC "ALWAYSLINK" "NAME;ALIAS" "SRCS;HDRS;COPTS;LINKOPTS;DEPS" ${ARGN})
  set(EXTRA_ARGS)
  if(TCMALLOC_ALWAYSLINK)
    set(EXTRA_ARGS ALWAYSLINK)
  endif()
  tcmalloc_cc_library(NAME ${TCMALLOC_NAME}_8k_pages
    ALIAS ${TCMALLOC_ALIAS}_8k_pages
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS} -DTCMALLOC_INTERNAL_8K_PAGES
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS}
  )
  tcmalloc_cc_library(NAME ${TCMALLOC_NAME}_deprecated_perthread
    ALIAS ${TCMALLOC_ALIAS}_deprecated_perthread
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS} -DTCMALLOC_INTERNAL_8K_PAGES -DTCMALLOC_DEPRECATED_PERTHREAD
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS}
  )
  tcmalloc_cc_library(NAME ${TCMALLOC_NAME}_large_pages
    ALIAS ${TCMALLOC_ALIAS}_large_pages
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS} -DTCMALLOC_INTERNAL_32K_PAGES
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS}
  )
  tcmalloc_cc_library(NAME ${TCMALLOC_NAME}_256k_pages
    ALIAS ${TCMALLOC_ALIAS}_256k_pages
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS} -DTCMALLOC_INTERNAL_256K_PAGES
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS}
  )
  tcmalloc_cc_library(NAME ${TCMALLOC_NAME}_small_but_slow
    ALIAS ${TCMALLOC_ALIAS}_small_but_slow
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS} -DTCMALLOC_INTERNAL_SMALL_BUT_SLOW
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS}
  )
  tcmalloc_cc_library(NAME ${TCMALLOC_NAME}_numa_aware
    ALIAS ${TCMALLOC_ALIAS}_numa_aware
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS} -DTCMALLOC_INTERNAL_8K_PAGES -DTCMALLOC_INTERNAL_NUMA_AWARE
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS}
  )
  tcmalloc_cc_library(NAME ${TCMALLOC_NAME}_256k_pages_numa_aware
    ALIAS ${TCMALLOC_ALIAS}_256k_pages_numa_aware
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS} -DTCMALLOC_INTERNAL_256K_PAGES -DTCMALLOC_INTERNAL_NUMA_AWARE
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS}
  )
  tcmalloc_cc_library(NAME ${TCMALLOC_NAME}_latency_injection
    ALIAS ${TCMALLOC_ALIAS}_latency_injection
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS} -DTCMALLOC_INTERNAL_8K_PAGES -DTCMALLOC_INTERNAL_LATENCY_INJECTION
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS}
  )
  tcmalloc_cc_library(NAME ${TCMALLOC_NAME}_legacy_locking2
    ALIAS ${TCMALLOC_ALIAS}_legacy_locking2
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS} -DTCMALLOC_INTERNAL_8K_PAGES -DTCMALLOC_INTERNAL_LEGACY_LOCKING2
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS}
  )
  tcmalloc_cc_library(NAME ${TCMALLOC_NAME}_no_write_prefetch
    ALIAS ${TCMALLOC_ALIAS}_no_write_prefetch
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS} -DTCMALLOC_INTERNAL_8K_PAGES -DTCMALLOC_INTERNAL_WRITE_PREFETCH=0
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS}
  )
endfunction()

function(tcmalloc_cc_test_variants)
  cmake_parse_arguments(TCMALLOC "" "NAME;ALIAS;TIMEOUT" "SRCS;HDRS;COPTS;LINKOPTS;DEPS;ENV;ARGS" ${ARGN})
  set(EXTRA_ARGS)
  if(TCMALLOC_TIMEOUT)
    set(EXTRA_ARGS TIMEOUT ${TCMALLOC_TIMEOUT})
  endif()
  if(TCMALLOC_ARGS)
    list(APPEND EXTRA_ARGS ARGS ${TCMALLOC_ARGS})
  endif()
  tcmalloc_cc_test(NAME ${TCMALLOC_NAME}_8k_pages
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
    ENV ${TCMALLOC_ENV}
  )
  tcmalloc_cc_test(NAME ${TCMALLOC_NAME}_32k_pages
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS} -DTCMALLOC_INTERNAL_32K_PAGES
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc_large_pages tcmalloc::common_large_pages
    ENV ${TCMALLOC_ENV}
  )
  tcmalloc_cc_test(NAME ${TCMALLOC_NAME}_256k_pages
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS} -DTCMALLOC_INTERNAL_256K_PAGES
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc_256k_pages tcmalloc::common_256k_pages
    ENV ${TCMALLOC_ENV}
  )
  tcmalloc_cc_test(NAME ${TCMALLOC_NAME}_small_but_slow
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS} -DTCMALLOC_INTERNAL_SMALL_BUT_SLOW
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc_small_but_slow tcmalloc::common_small_but_slow
    ENV ${TCMALLOC_ENV}
  )
  tcmalloc_cc_test(NAME ${TCMALLOC_NAME}_256k_pages_pow2
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS} -DTCMALLOC_INTERNAL_256K_PAGES
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc_256k_pages tcmalloc::common_256k_pages
    ENV ${TCMALLOC_ENV} "BORG_EXPERIMENTS=TEST_ONLY_TCMALLOC_POW2_SIZECLASS"
  )
  tcmalloc_cc_test(NAME ${TCMALLOC_NAME}_256k_pages_sharded_transfer_cache
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS} -DTCMALLOC_INTERNAL_256K_PAGES
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc_256k_pages tcmalloc::common_256k_pages
    ENV ${TCMALLOC_ENV} "BORG_EXPERIMENTS=TEST_ONLY_TCMALLOC_SHARDED_TRANSFER_CACHE"
  )
  tcmalloc_cc_test(NAME ${TCMALLOC_NAME}_numa_aware
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS} -DTCMALLOC_INTERNAL_NUMA_AWARE
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc_numa_aware tcmalloc::common_numa_aware tcmalloc::want_numa_aware
    ENV ${TCMALLOC_ENV}
  )
  tcmalloc_cc_test(NAME ${TCMALLOC_NAME}_numa_aware_enabled_runtime
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS} -DTCMALLOC_INTERNAL_NUMA_AWARE
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc_numa_aware tcmalloc::common_numa_aware
    ENV ${TCMALLOC_ENV} "TCMALLOC_NUMA_AWARE=1"
  )
  tcmalloc_cc_test(NAME ${TCMALLOC_NAME}_partitioned_enabled_runtime
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
    ENV ${TCMALLOC_ENV} "TCMALLOC_HEAP_PARTITIONING=true"
  )
  tcmalloc_cc_test(NAME ${TCMALLOC_NAME}_partitioned_light_runtime
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
    ENV ${TCMALLOC_ENV} "TCMALLOC_HEAP_PARTITIONING=light"
  )
  tcmalloc_cc_test(NAME ${TCMALLOC_NAME}_numa_aware_disabled
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS} -DTCMALLOC_INTERNAL_NUMA_AWARE
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc_numa_aware tcmalloc::common_numa_aware tcmalloc::want_numa_aware
    ENV ${TCMALLOC_ENV} "TCMALLOC_NUMA_AWARE=0"
  )
  tcmalloc_cc_test(NAME ${TCMALLOC_NAME}_256k_pages_numa_aware
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS} -DTCMALLOC_INTERNAL_256K_PAGES -DTCMALLOC_INTERNAL_NUMA_AWARE
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc_256k_pages_numa_aware tcmalloc::common_256k_pages_numa_aware tcmalloc::want_numa_aware
    ENV ${TCMALLOC_ENV}
  )
  tcmalloc_cc_test(NAME ${TCMALLOC_NAME}_256k_pages_pow2_sharded_transfer_cache
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS} -DTCMALLOC_INTERNAL_256K_PAGES
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc_256k_pages tcmalloc::common_256k_pages
    ENV ${TCMALLOC_ENV} "BORG_EXPERIMENTS=TEST_ONLY_TCMALLOC_POW2_SIZECLASS,TEST_ONLY_TCMALLOC_SHARDED_TRANSFER_CACHE"
  )
  tcmalloc_cc_test(NAME ${TCMALLOC_NAME}_hpaa
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages tcmalloc::want_hpaa
    ENV ${TCMALLOC_ENV}
  )
  tcmalloc_cc_test(NAME ${TCMALLOC_NAME}_deprecated_perthread
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS} -DTCMALLOC_DEPRECATED_PERTHREAD
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc_deprecated_perthread tcmalloc::common_deprecated_perthread
    ENV ${TCMALLOC_ENV}
  )
  tcmalloc_cc_test(NAME ${TCMALLOC_NAME}_flat_cpu_caches
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
    ENV ${TCMALLOC_ENV} "PERCPU_VCPU_MODE=flat"
  )
  tcmalloc_cc_test(NAME ${TCMALLOC_NAME}_real_cpu_caches
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
    ENV ${TCMALLOC_ENV} "PERCPU_VCPU_MODE=none"
  )
  tcmalloc_cc_test(NAME ${TCMALLOC_NAME}_no_glibc_rseq
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
    ENV ${TCMALLOC_ENV} "GLIBC_TUNABLES=glibc.pthread.rseq=0"
  )
  tcmalloc_cc_test(NAME ${TCMALLOC_NAME}_mm_vcpu_cpu_caches
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
    ENV ${TCMALLOC_ENV} "BORG_EXPERIMENTS=TEST_ONLY_MM_VCPU" "GLIBC_TUNABLES=glibc.pthread.rseq=0"
  )
  tcmalloc_cc_test(NAME ${TCMALLOC_NAME}_latency_injection
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS} -DTCMALLOC_INTERNAL_8K_PAGES -DTCMALLOC_INTERNAL_LATENCY_INJECTION
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc_latency_injection tcmalloc::common_latency_injection
    ENV ${TCMALLOC_ENV}
  )
  tcmalloc_cc_test(NAME ${TCMALLOC_NAME}_legacy_locking2
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS} -DTCMALLOC_INTERNAL_8K_PAGES -DTCMALLOC_INTERNAL_LEGACY_LOCKING2
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc_legacy_locking2 tcmalloc::common_legacy_locking2
    ENV ${TCMALLOC_ENV}
  )
  tcmalloc_cc_test(NAME ${TCMALLOC_NAME}_no_write_prefetch
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS} -DTCMALLOC_INTERNAL_8K_PAGES -DTCMALLOC_INTERNAL_WRITE_PREFETCH=0
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc_no_write_prefetch tcmalloc::common_no_write_prefetch
    ENV ${TCMALLOC_ENV}
  )
  tcmalloc_cc_test(NAME ${TCMALLOC_NAME}_tcmalloc_non_flexible_size_classes
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
    ENV ${TCMALLOC_ENV} "TCMALLOC_NON_FLEXIBLE_SIZE_CLASSES=1"
  )
  tcmalloc_cc_test(NAME ${TCMALLOC_NAME}_defer_per_cpu_caches
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
    ENV ${TCMALLOC_ENV} "TCMALLOC_DEFER_PER_CPU_CACHES=1"
  )
  tcmalloc_cc_test(NAME ${TCMALLOC_NAME}_pgho_experiment
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
    ENV ${TCMALLOC_ENV} "BORG_EXPERIMENTS=TCMALLOC_PGHO_EXPERIMENT"
  )
  tcmalloc_cc_test(NAME ${TCMALLOC_NAME}_tcmalloc_cfl_hugepage_occupancy_prioritization
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
    ENV ${TCMALLOC_ENV} "BORG_EXPERIMENTS=TCMALLOC_SONIC_CFL_HUGEPAGE_OCCUPANCY_PRIORITIZATION"
  )
  tcmalloc_cc_test(NAME ${TCMALLOC_NAME}_tcmalloc_demand_cycle_60s
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
    ENV ${TCMALLOC_ENV} "BORG_DISABLE_EXPERIMENTS=TCMALLOC_SONIC_DEMAND_CYCLE_60S"
  )
  tcmalloc_cc_test(NAME ${TCMALLOC_NAME}_tcmalloc_enable_unfiltered_collapse
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
    ENV ${TCMALLOC_ENV} "BORG_EXPERIMENTS=TCMALLOC_SONIC_ENABLE_UNFILTERED_COLLAPSE"
  )
  tcmalloc_cc_test(NAME ${TCMALLOC_NAME}_tcmalloc_filler_prefer_released_over_donated
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
    ENV ${TCMALLOC_ENV} "BORG_DISABLE_EXPERIMENTS=TCMALLOC_SONIC_FILLER_PREFER_RELEASED_OVER_DONATED"
  )
  tcmalloc_cc_test(NAME ${TCMALLOC_NAME}_tcmalloc_fix_max_capacity_bug_ablation
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
    ENV ${TCMALLOC_ENV} "BORG_EXPERIMENTS=TCMALLOC_SONIC_FIX_MAX_CAPACITY_BUG_ABLATION"
  )
  tcmalloc_cc_test(NAME ${TCMALLOC_NAME}_tcmalloc_min_free_bytes_to_break_hugepage_dense_128k
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
    ENV ${TCMALLOC_ENV} "BORG_EXPERIMENTS=TCMALLOC_SONIC_MIN_FREE_BYTES_TO_BREAK_HUGEPAGE_DENSE_128K"
  )
  tcmalloc_cc_test(NAME ${TCMALLOC_NAME}_tcmalloc_min_free_bytes_to_break_hugepage_dense_128k_sparse_64k
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
    ENV ${TCMALLOC_ENV} "BORG_DISABLE_EXPERIMENTS=TCMALLOC_SONIC_MIN_FREE_BYTES_TO_BREAK_HUGEPAGE_DENSE_128K_SPARSE_64K"
  )
  tcmalloc_cc_test(NAME ${TCMALLOC_NAME}_tcmalloc_min_free_bytes_to_break_hugepage_dense_64k_sparse_64k
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
    ENV ${TCMALLOC_ENV} "BORG_EXPERIMENTS=TCMALLOC_SONIC_MIN_FREE_BYTES_TO_BREAK_HUGEPAGE_DENSE_64K_SPARSE_64K"
  )
  tcmalloc_cc_test(NAME ${TCMALLOC_NAME}_tcmalloc_pgho_cold_hint_ablation
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
    ENV ${TCMALLOC_ENV} "BORG_EXPERIMENTS=TCMALLOC_SONIC_PGHO_COLD_HINT_ABLATION"
  )
  tcmalloc_cc_test(NAME ${TCMALLOC_NAME}_tcmalloc_prefer_backed_filler_pages
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
    ENV ${TCMALLOC_ENV} "BORG_EXPERIMENTS=TCMALLOC_SONIC_PREFER_BACKED_FILLER_PAGES"
  )
  tcmalloc_cc_test(NAME ${TCMALLOC_NAME}_tcmalloc_preserve_donated_on_collapse
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
    ENV ${TCMALLOC_ENV} "BORG_EXPERIMENTS=TCMALLOC_SONIC_PRESERVE_DONATED_ON_COLLAPSE"
  )
  tcmalloc_cc_test(NAME ${TCMALLOC_NAME}_tcmalloc_round_enormous_allocs_to_hugepage
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
    ENV ${TCMALLOC_ENV} "BORG_EXPERIMENTS=TCMALLOC_SONIC_ROUND_ENORMOUS_ALLOCS_TO_HUGEPAGE"
  )
  tcmalloc_cc_test(NAME ${TCMALLOC_NAME}_tcmalloc_span_bitmap_ablation
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
    ENV ${TCMALLOC_ENV} "BORG_EXPERIMENTS=TCMALLOC_SONIC_SPAN_BITMAP_ABLATION"
  )
  tcmalloc_cc_test(NAME ${TCMALLOC_NAME}_tcmalloc_subrelease_order_by_allocation_time
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
    ENV ${TCMALLOC_ENV} "BORG_EXPERIMENTS=TCMALLOC_SONIC_SUBRELEASE_ORDER_BY_ALLOCATION_TIME"
  )
  tcmalloc_cc_test(NAME ${TCMALLOC_NAME}_tcmalloc_subrelease_unbacked_pages_holdback
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
    ENV ${TCMALLOC_ENV} "BORG_EXPERIMENTS=TCMALLOC_SONIC_SUBRELEASE_UNBACKED_PAGES_HOLDBACK"
  )
  tcmalloc_cc_test(NAME ${TCMALLOC_NAME}_tcmalloc_capacity_pi
    ${EXTRA_ARGS}
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
    ENV ${TCMALLOC_ENV} "BORG_EXPERIMENTS=TEST_ONLY_TCMALLOC_CAPACITY_PI"
  )
endfunction()

function(tcmalloc_cc_binary_variants)
  cmake_parse_arguments(TCMALLOC "" "NAME;ALIAS" "SRCS;HDRS;COPTS;LINKOPTS;DEPS" ${ARGN})
  tcmalloc_cc_binary(NAME ${TCMALLOC_NAME}_8k_pages
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
  )
  tcmalloc_cc_binary(NAME ${TCMALLOC_NAME}_32k_pages
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS} -DTCMALLOC_INTERNAL_32K_PAGES
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc_large_pages tcmalloc::common_large_pages
  )
  tcmalloc_cc_binary(NAME ${TCMALLOC_NAME}_256k_pages
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS} -DTCMALLOC_INTERNAL_256K_PAGES
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc_256k_pages tcmalloc::common_256k_pages
  )
  tcmalloc_cc_binary(NAME ${TCMALLOC_NAME}_small_but_slow
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS} -DTCMALLOC_INTERNAL_SMALL_BUT_SLOW
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc_small_but_slow tcmalloc::common_small_but_slow
  )
  tcmalloc_cc_binary(NAME ${TCMALLOC_NAME}_256k_pages_pow2
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS} -DTCMALLOC_INTERNAL_256K_PAGES
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc_256k_pages tcmalloc::common_256k_pages
  )
  tcmalloc_cc_binary(NAME ${TCMALLOC_NAME}_256k_pages_sharded_transfer_cache
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS} -DTCMALLOC_INTERNAL_256K_PAGES
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc_256k_pages tcmalloc::common_256k_pages
  )
  tcmalloc_cc_binary(NAME ${TCMALLOC_NAME}_numa_aware
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS} -DTCMALLOC_INTERNAL_NUMA_AWARE
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc_numa_aware tcmalloc::common_numa_aware tcmalloc::want_numa_aware
  )
  tcmalloc_cc_binary(NAME ${TCMALLOC_NAME}_numa_aware_enabled_runtime
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS} -DTCMALLOC_INTERNAL_NUMA_AWARE
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc_numa_aware tcmalloc::common_numa_aware
  )
  tcmalloc_cc_binary(NAME ${TCMALLOC_NAME}_partitioned_enabled_runtime
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
  )
  tcmalloc_cc_binary(NAME ${TCMALLOC_NAME}_partitioned_light_runtime
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
  )
  tcmalloc_cc_binary(NAME ${TCMALLOC_NAME}_numa_aware_disabled
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS} -DTCMALLOC_INTERNAL_NUMA_AWARE
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc_numa_aware tcmalloc::common_numa_aware tcmalloc::want_numa_aware
  )
  tcmalloc_cc_binary(NAME ${TCMALLOC_NAME}_256k_pages_numa_aware
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS} -DTCMALLOC_INTERNAL_256K_PAGES -DTCMALLOC_INTERNAL_NUMA_AWARE
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc_256k_pages_numa_aware tcmalloc::common_256k_pages_numa_aware tcmalloc::want_numa_aware
  )
  tcmalloc_cc_binary(NAME ${TCMALLOC_NAME}_256k_pages_pow2_sharded_transfer_cache
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS} -DTCMALLOC_INTERNAL_256K_PAGES
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc_256k_pages tcmalloc::common_256k_pages
  )
  tcmalloc_cc_binary(NAME ${TCMALLOC_NAME}_hpaa
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages tcmalloc::want_hpaa
  )
  tcmalloc_cc_binary(NAME ${TCMALLOC_NAME}_deprecated_perthread
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS} -DTCMALLOC_DEPRECATED_PERTHREAD
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc_deprecated_perthread tcmalloc::common_deprecated_perthread
  )
  tcmalloc_cc_binary(NAME ${TCMALLOC_NAME}_flat_cpu_caches
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
  )
  tcmalloc_cc_binary(NAME ${TCMALLOC_NAME}_real_cpu_caches
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
  )
  tcmalloc_cc_binary(NAME ${TCMALLOC_NAME}_no_glibc_rseq
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
  )
  tcmalloc_cc_binary(NAME ${TCMALLOC_NAME}_mm_vcpu_cpu_caches
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
  )
  tcmalloc_cc_binary(NAME ${TCMALLOC_NAME}_latency_injection
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS} -DTCMALLOC_INTERNAL_8K_PAGES -DTCMALLOC_INTERNAL_LATENCY_INJECTION
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc_latency_injection tcmalloc::common_latency_injection
  )
  tcmalloc_cc_binary(NAME ${TCMALLOC_NAME}_legacy_locking2
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS} -DTCMALLOC_INTERNAL_8K_PAGES -DTCMALLOC_INTERNAL_LEGACY_LOCKING2
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc_legacy_locking2 tcmalloc::common_legacy_locking2
  )
  tcmalloc_cc_binary(NAME ${TCMALLOC_NAME}_no_write_prefetch
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS} -DTCMALLOC_INTERNAL_8K_PAGES -DTCMALLOC_INTERNAL_WRITE_PREFETCH=0
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc_no_write_prefetch tcmalloc::common_no_write_prefetch
  )
  tcmalloc_cc_binary(NAME ${TCMALLOC_NAME}_tcmalloc_non_flexible_size_classes
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
  )
  tcmalloc_cc_binary(NAME ${TCMALLOC_NAME}_defer_per_cpu_caches
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
  )
  tcmalloc_cc_binary(NAME ${TCMALLOC_NAME}_pgho_experiment
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
  )
  tcmalloc_cc_binary(NAME ${TCMALLOC_NAME}_tcmalloc_cfl_hugepage_occupancy_prioritization
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
  )
  tcmalloc_cc_binary(NAME ${TCMALLOC_NAME}_tcmalloc_demand_cycle_60s
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
  )
  tcmalloc_cc_binary(NAME ${TCMALLOC_NAME}_tcmalloc_enable_unfiltered_collapse
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
  )
  tcmalloc_cc_binary(NAME ${TCMALLOC_NAME}_tcmalloc_filler_prefer_released_over_donated
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
  )
  tcmalloc_cc_binary(NAME ${TCMALLOC_NAME}_tcmalloc_fix_max_capacity_bug_ablation
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
  )
  tcmalloc_cc_binary(NAME ${TCMALLOC_NAME}_tcmalloc_min_free_bytes_to_break_hugepage_dense_128k
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
  )
  tcmalloc_cc_binary(NAME ${TCMALLOC_NAME}_tcmalloc_min_free_bytes_to_break_hugepage_dense_128k_sparse_64k
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
  )
  tcmalloc_cc_binary(NAME ${TCMALLOC_NAME}_tcmalloc_min_free_bytes_to_break_hugepage_dense_64k_sparse_64k
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
  )
  tcmalloc_cc_binary(NAME ${TCMALLOC_NAME}_tcmalloc_pgho_cold_hint_ablation
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
  )
  tcmalloc_cc_binary(NAME ${TCMALLOC_NAME}_tcmalloc_prefer_backed_filler_pages
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
  )
  tcmalloc_cc_binary(NAME ${TCMALLOC_NAME}_tcmalloc_preserve_donated_on_collapse
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
  )
  tcmalloc_cc_binary(NAME ${TCMALLOC_NAME}_tcmalloc_round_enormous_allocs_to_hugepage
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
  )
  tcmalloc_cc_binary(NAME ${TCMALLOC_NAME}_tcmalloc_span_bitmap_ablation
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
  )
  tcmalloc_cc_binary(NAME ${TCMALLOC_NAME}_tcmalloc_subrelease_order_by_allocation_time
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
  )
  tcmalloc_cc_binary(NAME ${TCMALLOC_NAME}_tcmalloc_subrelease_unbacked_pages_holdback
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
  )
  tcmalloc_cc_binary(NAME ${TCMALLOC_NAME}_tcmalloc_capacity_pi
    SRCS ${TCMALLOC_SRCS}
    HDRS ${TCMALLOC_HDRS}
    COPTS ${TCMALLOC_COPTS}
    LINKOPTS ${TCMALLOC_LINKOPTS}
    DEPS ${TCMALLOC_DEPS} tcmalloc::tcmalloc tcmalloc::common_8k_pages
  )
endfunction()


# Copyright 2019 The TCMalloc Authors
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
#
# Description:
#
# tcmalloc is a fast malloc implementation.  See
# https://github.com/google/tcmalloc/tree/master/docs/design.md for a high-level description of
# how this malloc works.

load("@rules_cc//cc:cc_binary.bzl", "cc_binary")
load("@rules_cc//cc:cc_library.bzl", "cc_library")
load("@rules_cc//cc:cc_test.bzl", "cc_test")
load("//tcmalloc:copts.bzl", "TCMALLOC_DEFAULT_COPTS", "TCMALLOC_DEFAULT_CXXOPTS")
load(
    "//tcmalloc:variants.bzl",
    "create_tcmalloc_benchmark",
    "create_tcmalloc_benchmark_suite",
    "create_tcmalloc_libraries",
    "create_tcmalloc_testsuite",
)
load("//tcmalloc/internal:percpu.bzl", "create_percpu_tcmalloc_testsuite")

package(default_visibility = ["//visibility:private"])

licenses(["notice"])

exports_files(["LICENSE"])

config_setting(
    name = "llvm",
    flag_values = {
        "@bazel_tools//tools/cpp:compiler": "clang",
    },
    visibility = ["//tcmalloc:__subpackages__"],
)

cc_library(
    name = "experiment",
    srcs = ["experiment.cc"],
    hdrs = [
        "experiment.h",
        "experiment_config.h",
    ],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__subpackages__",
        "@do_not_use_for_gloop_visibility_only//gloop:__subpackages__",
    ],
    deps = [
        ":malloc_extension",
        "//tcmalloc/internal:config",
        "//tcmalloc/internal:environment",
        "@com_google_absl//absl/base",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/base:nullability",
        "@com_google_absl//absl/functional:function_ref",
        "@com_google_absl//absl/hash",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/types:optional",
        "@com_google_absl//absl/types:span",
    ],
)

# Dependencies required by :tcmalloc and its variants.  Since :common is built
# several different ways, it should not be included on this list.
tcmalloc_deps = [
    ":experiment",
    ":malloc_extension",
    ":malloc_tracing_extension",
    "@com_google_absl//absl/base",
    "@com_google_absl//absl/base:config",
    "@com_google_absl//absl/base:core_headers",
    "@com_google_absl//absl/base:dynamic_annotations",
    "@com_google_absl//absl/debugging:stacktrace",
    "@com_google_absl//absl/debugging:symbolize",
    "@com_google_absl//absl/memory",
    "@com_google_absl//absl/status",
    "@com_google_absl//absl/status:statusor",
    "@com_google_absl//absl/strings",
    "@com_google_absl//absl/strings:resize_and_overwrite",
    "@com_google_absl//absl/strings:str_format",
    "@com_google_absl//absl/numeric:bits",
    "//tcmalloc/internal:central_freelist_hooks",
    "//tcmalloc/internal:config",
    "//tcmalloc/internal:declarations",
    "//tcmalloc/internal:linked_list",
    "//tcmalloc/internal:logging",
    "//tcmalloc/internal:memory_tag",
    "//tcmalloc/internal:optimization",
    "//tcmalloc/internal:packed_ptr",
    "//tcmalloc/internal:page_allocation_status",
    "//tcmalloc/internal:percpu",
    "//tcmalloc/internal:prefetch",
    "//tcmalloc/internal:range_tracker",
    "//tcmalloc/internal:sampled_allocation",
    "//tcmalloc/internal:system_allocator",
]

# This library provides tcmalloc always
cc_library(
    name = "tcmalloc",
    srcs = [
        "libc_override.h",
        "tcmalloc.cc",
        "tcmalloc.h",
    ],
    copts = ["-DTCMALLOC_INTERNAL_8K_PAGES"] + TCMALLOC_DEFAULT_COPTS,
    linkstatic = 1,
    visibility = ["//visibility:public"],
    deps = tcmalloc_deps + [
        ":alloc_at_least",
        ":common_8k_pages",
        ":malloc_hook",
        "//tcmalloc/internal:allocation_guard",
        "//tcmalloc/internal:is_aligned_to",
        "//tcmalloc/internal:overflow",
        "//tcmalloc/internal:page_size",
        "@com_google_absl//absl/time",
        "@com_google_absl//absl/types:span",
    ],
    alwayslink = 1,
)

cc_library(
    name = "tcmalloc_internal_methods_only",
    testonly = True,
    srcs = [
        "tcmalloc.cc",
    ],
    hdrs = [
        "tcmalloc.h",
    ],
    copts = TCMALLOC_DEFAULT_COPTS + [
        "-DTCMALLOC_INTERNAL_METHODS_ONLY",
    ],
    linkstatic = 1,
    visibility = ["//tcmalloc:__subpackages__"],
    deps = tcmalloc_deps + [
        ":alloc_at_least",
        ":common_8k_pages",
        ":malloc_hook",
        "//tcmalloc/internal:allocation_guard",
        "//tcmalloc/internal:is_aligned_to",
        "//tcmalloc/internal:overflow",
        "//tcmalloc/internal:page_size",
        "@com_google_absl//absl/time",
        "@com_google_absl//absl/types:span",
    ],
    alwayslink = 1,
)

# Provides tcmalloc always; use per-thread mode.
cc_library(
    name = "tcmalloc_deprecated_perthread",
    srcs = [
        "libc_override.h",
        "tcmalloc.cc",
        "tcmalloc.h",
    ],
    copts = ["-DTCMALLOC_DEPRECATED_PERTHREAD"] + TCMALLOC_DEFAULT_COPTS,
    linkstatic = 1,
    visibility = [
        ":tcmalloc_tests",
    ],
    deps = tcmalloc_deps + [
        ":alloc_at_least",
        ":common_deprecated_perthread",
        ":malloc_hook",
        "//tcmalloc/internal:allocation_guard",
        "//tcmalloc/internal:is_aligned_to",
        "//tcmalloc/internal:overflow",
        "//tcmalloc/internal:page_size",
        "@com_google_absl//absl/time",
        "@com_google_absl//absl/types:span",
    ],
    alwayslink = 1,
)

create_tcmalloc_libraries(
    name = "common",
    srcs = [
        "allocation_sample.cc",
        "allocation_sampling.cc",
        "arena.cc",
        "arena.h",
        "background.cc",
        "central_freelist.h",
        "central_freelist_options.h",
        "common.cc",
        "common.h",
        "cpu_cache.cc",
        "cpu_cache.h",
        "deallocation_profiler.cc",
        "error_reporting.cc",
        "experimental_pow2_size_class.cc",
        "flexible_no_reuse_no_40_56_size_classes.cc",
        "flexible_no_reuse_size_classes.cc",
        "flexible_size_classes.cc",
        "global_stats.cc",
        "guarded_allocations.h",
        "guarded_page_allocator.cc",
        "guarded_page_allocator.h",
        "hinted_tracker_lists.h",
        "histogram.h",
        "huge_address_map.cc",
        "huge_allocator.cc",
        "huge_allocator.h",
        "huge_cache.cc",
        "huge_cache.h",
        "huge_page_aware_allocator.h",
        "huge_page_filler.h",
        "huge_page_options.h",
        "huge_page_subrelease.h",
        "huge_page_tracker.h",
        "huge_page_treatment.h",
        "huge_pages.h",
        "huge_region.h",
        "metadata_object_allocator.h",
        "page_allocator.cc",
        "page_allocator.h",
        "page_allocator_interface.cc",
        "page_allocator_interface.h",
        "pagemap.cc",
        "pagemap.h",
        "parameters.cc",
        "peak_heap_tracker.cc",
        "sampler.cc",
        "sampler.h",
        "segv_handler.cc",
        "segv_handler.h",
        "size_classes.cc",
        "sizemap.cc",
        "span.cc",
        "span.h",
        "span_stats.h",
        "stack_trace_table.cc",
        "stack_trace_table.h",
        "static_forwarder.h",
        "static_vars.cc",
        "static_vars.h",
        "stats.cc",
        "thread_cache.cc",
        "thread_cache.h",
        "transfer_cache.cc",
        "transfer_cache.h",
        "transfer_cache_internals.h",
        "transfer_cache_stats.h",
    ],
    hdrs = [
        "allocation_sample.h",
        "allocation_sampling.h",
        "arena.h",
        "central_freelist.h",
        "central_freelist_options.h",
        "common.h",
        "cpu_cache.h",
        "deallocation_profiler.h",
        "error_reporting.h",
        "global_stats.h",
        "guarded_allocations.h",
        "guarded_page_allocator.h",
        "hinted_tracker_lists.h",
        "histogram.h",
        "huge_address_map.h",
        "huge_allocator.h",
        "huge_cache.h",
        "huge_page_aware_allocator.h",
        "huge_page_filler.h",
        "huge_page_options.h",
        "huge_page_subrelease.h",
        "huge_page_tracker.h",
        "huge_page_treatment.h",
        "huge_pages.h",
        "huge_region.h",
        "metadata_object_allocator.h",
        "page_allocator.h",
        "page_allocator_interface.h",
        "pagemap.h",
        "pages.h",
        "parameters.h",
        "peak_heap_tracker.h",
        "sampler.h",
        "segv_handler.h",
        "sizemap.h",
        "span.h",
        "span_stats.h",
        "stack_trace_table.h",
        "static_forwarder.h",
        "static_vars.h",
        "stats.h",
        "tcmalloc_policy.h",
        "thread_cache.h",
        "transfer_cache.h",
        "transfer_cache_internals.h",
        "transfer_cache_stats.h",
    ],
    copts = TCMALLOC_DEFAULT_COPTS,
    linkstatic = 1,
    visibility = [":tcmalloc_tests"],
    deps = [
        ":experiment",
        ":malloc_extension",
        ":malloc_hook",
        ":malloc_tracing_extension",
        "//tcmalloc/internal:allocation_guard",
        "//tcmalloc/internal:atomic_stats_counter",
        "//tcmalloc/internal:bytes",
        "//tcmalloc/internal:cache_topology",
        "//tcmalloc/internal:central_freelist_hooks",
        "//tcmalloc/internal:clock",
        "//tcmalloc/internal:config",
        "//tcmalloc/internal:cpu_utils",
        "//tcmalloc/internal:delay_injection",
        "//tcmalloc/internal:environment",
        "//tcmalloc/internal:explicitly_constructed",
        "//tcmalloc/internal:exponential_biased",
        "//tcmalloc/internal:gwp_asan_state",
        "//tcmalloc/internal:hardware_pages",
        "//tcmalloc/internal:hook_list",
        "//tcmalloc/internal:is_aligned_to",
        "//tcmalloc/internal:linked_list",
        "//tcmalloc/internal:logging",
        "//tcmalloc/internal:memory_stats",
        "//tcmalloc/internal:memory_tag",
        "//tcmalloc/internal:metadata_allocator",
        "//tcmalloc/internal:min_max_tracker",
        "//tcmalloc/internal:mincore",
        "//tcmalloc/internal:numa",
        "//tcmalloc/internal:optimization",
        "//tcmalloc/internal:packed_ptr",
        "//tcmalloc/internal:page_allocation_status",
        "//tcmalloc/internal:page_allocator_hooks",
        "//tcmalloc/internal:page_size",
        "//tcmalloc/internal:pageflags",
        "//tcmalloc/internal:parameter_accessors",
        "//tcmalloc/internal:percpu",
        "//tcmalloc/internal:percpu_state",
        "//tcmalloc/internal:percpu_tcmalloc",
        "//tcmalloc/internal:prefetch",
        "//tcmalloc/internal:range_tracker",
        "//tcmalloc/internal:residency",
        "//tcmalloc/internal:sampled_allocation",
        "//tcmalloc/internal:sampled_allocation_recorder",
        "//tcmalloc/internal:size_class_info",
        "//tcmalloc/internal:stacktrace_filter",
        "//tcmalloc/internal:sysinfo",
        "//tcmalloc/internal:system_allocator",
        "//tcmalloc/internal:timeseries_tracker",
        "//tcmalloc/internal:top_k_buffer",
        "//tcmalloc/internal:util",
        "@com_google_absl//absl/algorithm:container",
        "@com_google_absl//absl/base",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/base:dynamic_annotations",
        "@com_google_absl//absl/base:malloc_internal",
        "@com_google_absl//absl/base:nullability",
        "@com_google_absl//absl/cleanup",
        "@com_google_absl//absl/container:fixed_array",
        "@com_google_absl//absl/container:flat_hash_map",
        "@com_google_absl//absl/debugging:stacktrace",
        "@com_google_absl//absl/functional:function_ref",
        "@com_google_absl//absl/hash",
        "@com_google_absl//absl/memory",
        "@com_google_absl//absl/numeric:bits",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/strings:str_format",
        "@com_google_absl//absl/synchronization",
        "@com_google_absl//absl/time",
        "@com_google_absl//absl/types:span",
    ],
    alwayslink = 1,
)

# If this is linked in, heap partitioning will be enabled by default.
cc_library(
    name = "tcmalloc_enable_heap_partitioning_default_on",
    srcs = ["enable_heap_partitioning_default_on.cc"],
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = ["@com_google_absl//absl/base:core_headers"],
    alwayslink = 1,
)

# TEMPORARY. WILL BE REMOVED.
# Add a dep to this if you want your binary to use hugepage-aware
# allocator.
cc_library(
    name = "want_hpaa",
    srcs = ["want_hpaa.cc"],
    copts = ["-g0"] + TCMALLOC_DEFAULT_COPTS,
    visibility = ["//visibility:public"],
    deps = [
        "//tcmalloc/internal:config",
        "@com_google_absl//absl/base:core_headers",
    ],
    alwayslink = 1,
)

cc_library(
    # TODO(b/199203282, b/296281171):  Remove this opt-out.
    name = "want_disable_huge_region_more_often",
    srcs = ["want_disable_huge_region_more_often.cc"],
    copts = ["-g0"] + TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc/testing:__pkg__",
    ],
    deps = ["@com_google_absl//absl/base:core_headers"],
    alwayslink = 1,
)

cc_library(
    name = "want_disable_cfl_subbucket_prioritization",
    srcs = ["want_disable_cfl_subbucket_prioritization.cc"],
    copts = ["-g0"] + TCMALLOC_DEFAULT_COPTS,
    visibility = ["//visibility:public"],
    deps = ["@com_google_absl//absl/base:core_headers"],
    alwayslink = 1,
)

cc_library(
    name = "want_disable_subrelease_unbacked_hugepages",
    srcs = ["want_disable_subrelease_unbacked_hugepages.cc"],
    copts = ["-g0"] + TCMALLOC_DEFAULT_COPTS,
    visibility = ["//visibility:public"],
    deps = ["@com_google_absl//absl/base:core_headers"],
    alwayslink = 1,
)

cc_library(
    name = "want_disable_release_stale_pages",
    srcs = ["want_disable_release_stale_pages.cc"],
    copts = ["-g0"] + TCMALLOC_DEFAULT_COPTS,
    visibility = ["//visibility:public"],
    deps = ["@com_google_absl//absl/base:core_headers"],
    alwayslink = 1,
)

# Add a dep to this if you want your binary to enable NUMA awareness by
# default.
cc_library(
    name = "want_numa_aware",
    srcs = ["want_numa_aware.cc"],
    copts = ["-g0"] + TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__pkg__",
        "//tcmalloc/internal:__pkg__",
        "//tcmalloc/testing:__pkg__",
    ],
    deps = [
        "//tcmalloc/internal:config",
        "@com_google_absl//absl/base:core_headers",
    ],
    alwayslink = 1,
)

# TCMalloc with large pages is usually faster but fragmentation is higher.  See
# https://github.com/google/tcmalloc/tree/master/docs/tuning.md for more details.
cc_library(
    name = "tcmalloc_large_pages",
    srcs = [
        "libc_override.h",
        "tcmalloc.cc",
        "tcmalloc.h",
    ],
    copts = ["-DTCMALLOC_INTERNAL_32K_PAGES"] + TCMALLOC_DEFAULT_COPTS,
    linkstatic = 1,
    visibility = ["//tcmalloc:__subpackages__"],
    deps = tcmalloc_deps + [
        ":alloc_at_least",
        ":common_large_pages",
        ":malloc_hook",
        "//tcmalloc/internal:allocation_guard",
        "//tcmalloc/internal:is_aligned_to",
        "//tcmalloc/internal:overflow",
        "//tcmalloc/internal:page_size",
        "@com_google_absl//absl/time",
        "@com_google_absl//absl/types:span",
    ],
    alwayslink = 1,
)

# TCMalloc with 256k pages is usually faster but fragmentation is higher.  See
# https://github.com/google/tcmalloc/tree/master/docs/tuning.md for more details.
cc_library(
    name = "tcmalloc_256k_pages",
    srcs = [
        "libc_override.h",
        "tcmalloc.cc",
        "tcmalloc.h",
    ],
    copts = ["-DTCMALLOC_INTERNAL_256K_PAGES"] + TCMALLOC_DEFAULT_COPTS,
    linkstatic = 1,
    visibility = ["//tcmalloc:__subpackages__"],
    deps = tcmalloc_deps + [
        ":alloc_at_least",
        ":common_256k_pages",
        ":malloc_hook",
        "//tcmalloc/internal:allocation_guard",
        "//tcmalloc/internal:is_aligned_to",
        "//tcmalloc/internal:overflow",
        "//tcmalloc/internal:page_size",
        "@com_google_absl//absl/time",
        "@com_google_absl//absl/types:span",
    ],
    alwayslink = 1,
)

cc_library(
    name = "tcmalloc_256k_pages_numa_aware",
    srcs = [
        "libc_override.h",
        "tcmalloc.cc",
        "tcmalloc.h",
    ],
    copts = [
        "-DTCMALLOC_INTERNAL_256K_PAGES",
        "-DTCMALLOC_INTERNAL_NUMA_AWARE",
    ] + TCMALLOC_DEFAULT_COPTS,
    linkstatic = 1,
    visibility = [
        ":tcmalloc_tests",
    ],
    deps = tcmalloc_deps + [
        ":alloc_at_least",
        ":common_256k_pages_numa_aware",
        ":malloc_hook",
        "//tcmalloc/internal:allocation_guard",
        "//tcmalloc/internal:is_aligned_to",
        "//tcmalloc/internal:overflow",
        "//tcmalloc/internal:page_size",
        "@com_google_absl//absl/time",
        "@com_google_absl//absl/types:span",
    ],
    alwayslink = 1,
)

# TCMalloc small-but-slow is a a version of TCMalloc that chooses to minimize
# fragmentation at a *severe* cost to performance.  It should be used by
# applications that have significant memory constraints, but don't need to
# frequently allocate/free objects.
#
# See https://github.com/google/tcmalloc/tree/master/docs/tuning.md for more details.
cc_library(
    name = "tcmalloc_small_but_slow",
    srcs = [
        "libc_override.h",
        "tcmalloc.cc",
        "tcmalloc.h",
    ],
    copts = ["-DTCMALLOC_INTERNAL_SMALL_BUT_SLOW"] + TCMALLOC_DEFAULT_COPTS,
    linkstatic = 1,
    visibility = ["//tcmalloc:__subpackages__"],
    deps = tcmalloc_deps + [
        ":alloc_at_least",
        ":common_small_but_slow",
        ":malloc_hook",
        "//tcmalloc/internal:allocation_guard",
        "//tcmalloc/internal:is_aligned_to",
        "//tcmalloc/internal:overflow",
        "//tcmalloc/internal:page_size",
        "@com_google_absl//absl/time",
        "@com_google_absl//absl/types:span",
    ],
    alwayslink = 1,
)

# TCMalloc with NUMA awareness compiled in. Note that by default NUMA awareness
# will still be disabled at runtime - this default can be changed by adding a
# dependency upon want_numa_aware, or overridden by setting the
# TCMALLOC_NUMA_AWARE environment variable.
cc_library(
    name = "tcmalloc_numa_aware",
    srcs = [
        "libc_override.h",
        "tcmalloc.cc",
        "tcmalloc.h",
    ],
    copts = ["-DTCMALLOC_INTERNAL_NUMA_AWARE"] + TCMALLOC_DEFAULT_COPTS,
    linkstatic = 1,
    visibility = ["//tcmalloc/testing:__pkg__"],
    deps = tcmalloc_deps + [
        ":alloc_at_least",
        ":common_numa_aware",
        ":malloc_hook",
        "//tcmalloc/internal:allocation_guard",
        "//tcmalloc/internal:is_aligned_to",
        "//tcmalloc/internal:overflow",
        "//tcmalloc/internal:page_size",
        "@com_google_absl//absl/time",
        "@com_google_absl//absl/types:span",
    ],
    alwayslink = 1,
)

cc_library(
    name = "tcmalloc_latency_injection",
    srcs = [
        "libc_override.h",
        "tcmalloc.cc",
        "tcmalloc.h",
    ],
    copts = [
        "-DTCMALLOC_INTERNAL_8K_PAGES",
        "-DTCMALLOC_INTERNAL_LATENCY_INJECTION",
    ] + TCMALLOC_DEFAULT_COPTS,
    linkstatic = 1,
    visibility = [":tcmalloc_tests"],
    deps = tcmalloc_deps + [
        ":alloc_at_least",
        ":common_latency_injection",
        ":malloc_hook",
        "//tcmalloc/internal:allocation_guard",
        "//tcmalloc/internal:delay_injection",
        "//tcmalloc/internal:is_aligned_to",
        "//tcmalloc/internal:overflow",
        "//tcmalloc/internal:page_size",
        "@com_google_absl//absl/time",
        "@com_google_absl//absl/types:span",
    ],
    alwayslink = 1,
)

cc_library(
    name = "tcmalloc_legacy_locking2",
    srcs = [
        "libc_override.h",
        "tcmalloc.cc",
        "tcmalloc.h",
    ],
    copts = [
        "-DTCMALLOC_INTERNAL_8K_PAGES",
        "-DTCMALLOC_INTERNAL_LEGACY_LOCKING2",
    ] + TCMALLOC_DEFAULT_COPTS,
    linkstatic = 1,
    visibility = [":tcmalloc_tests"],
    deps = tcmalloc_deps + [
        ":alloc_at_least",
        ":common_legacy_locking2",
        ":malloc_hook",
        "//tcmalloc/internal:allocation_guard",
        "//tcmalloc/internal:is_aligned_to",
        "//tcmalloc/internal:overflow",
        "//tcmalloc/internal:page_size",
        "@com_google_absl//absl/time",
        "@com_google_absl//absl/types:span",
    ],
    alwayslink = 1,
)

cc_library(
    name = "tcmalloc_no_write_prefetch",
    srcs = [
        "libc_override.h",
        "tcmalloc.cc",
        "tcmalloc.h",
    ],
    copts = [
        "-DTCMALLOC_INTERNAL_8K_PAGES",
        "-DTCMALLOC_INTERNAL_WRITE_PREFETCH=0",
    ] + TCMALLOC_DEFAULT_COPTS,
    linkstatic = 1,
    visibility = [":tcmalloc_tests"],
    deps = tcmalloc_deps + [
        ":alloc_at_least",
        ":common_no_write_prefetch",
        ":malloc_hook",
        "//tcmalloc/internal:allocation_guard",
        "//tcmalloc/internal:is_aligned_to",
        "//tcmalloc/internal:overflow",
        "//tcmalloc/internal:page_size",
        "@com_google_absl//absl/time",
        "@com_google_absl//absl/types:span",
    ],
    alwayslink = 1,
)

# Export some header files to //tcmalloc/testing/...
package_group(
    name = "tcmalloc_tests",
    packages = [
        "//tcmalloc/...",
    ],
)

cc_library(
    name = "mock_central_freelist",
    testonly = 1,
    srcs = ["mock_central_freelist.cc"],
    hdrs = ["mock_central_freelist.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        ":common_8k_pages",
        "//tcmalloc/internal:logging",
        "@com_google_absl//absl/base",
        "@com_google_absl//absl/types:span",
        "@com_google_googletest//:gtest",
    ],
)

create_tcmalloc_libraries(
    name = "mock_static_forwarder",
    testonly = 1,
    hdrs = ["mock_static_forwarder.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    variant_deps = [
        ":common",
    ],
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        "//tcmalloc/internal:central_freelist_hooks",
        "//tcmalloc/internal:config",
        "//tcmalloc/internal:hook_list",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/synchronization",
        "@com_google_absl//absl/time",
        "@com_google_absl//absl/types:span",
        "@com_google_googletest//:gtest",
    ],
)

cc_library(
    name = "mock_virtual_allocator",
    testonly = 1,
    hdrs = ["mock_virtual_allocator.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        ":common_8k_pages",
        "//tcmalloc/internal:config",
        "//tcmalloc/internal:logging",
        "//tcmalloc/internal:system_allocator",
        "@com_google_absl//absl/base:core_headers",
    ],
)

cc_library(
    name = "page_allocator_test_util",
    testonly = 1,
    srcs = [
        "page_allocator_test_util.h",
    ],
    hdrs = ["page_allocator_test_util.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        ":common_8k_pages",
        ":malloc_extension",
        "//tcmalloc/internal:config",
        "//tcmalloc/internal:logging",
        "@com_google_absl//absl/types:span",
    ],
)

cc_library(
    name = "mock_transfer_cache",
    testonly = 1,
    srcs = ["mock_transfer_cache.cc"],
    hdrs = ["mock_transfer_cache.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        ":common_8k_pages",
        ":mock_central_freelist",
        "//tcmalloc/internal:logging",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/container:flat_hash_map",
        "@com_google_absl//absl/random",
        "@com_google_absl//absl/random:distributions",
        "@com_google_absl//absl/types:span",
        "@com_google_googletest//:gtest",
    ],
)

cc_library(
    name = "mock_cpu_cache",
    testonly = 1,
    hdrs = ["mock_cpu_cache.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        ":common_8k_pages",
        ":mock_central_freelist",
        ":mock_transfer_cache",
        "//tcmalloc/internal:allocation_guard",
        "//tcmalloc/internal:clock",
        "//tcmalloc/internal:config",
        "//tcmalloc/internal:logging",
        "//tcmalloc/internal:numa",
        "//tcmalloc/internal:page_size",
        "//tcmalloc/internal:percpu_tcmalloc",
        "//tcmalloc/internal:sysinfo",
        "@com_google_absl//absl/base",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/numeric:bits",
        "@com_google_absl//absl/strings:string_view",
        "@com_google_googletest//:gtest",
    ],
)

cc_library(
    name = "mock_huge_page_static_forwarder",
    testonly = 1,
    srcs = ["mock_huge_page_static_forwarder.cc"],
    hdrs = ["mock_huge_page_static_forwarder.h"],
    deps = [
        ":common_8k_pages",
        "//tcmalloc/internal:clock",
        "//tcmalloc/internal:config",
        "//tcmalloc/internal:logging",
        "//tcmalloc/internal:memory_tag",
        "//tcmalloc/internal:packed_ptr",
        "//tcmalloc/internal:system_allocator",
        "@com_google_absl//absl/base",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/base:malloc_internal",
        "@com_google_absl//absl/container:flat_hash_map",
        "@com_google_absl//absl/hash",
        "@com_google_absl//absl/numeric:bits",
        "@com_google_absl//absl/strings:string_view",
        "@com_google_absl//absl/time",
    ],
)

cc_test(
    name = "huge_page_aware_allocator_fuzz",
    srcs = ["huge_page_aware_allocator_fuzz.cc"],
    args = ["--fuzztest_stack_limit_kb=2048"],
    copts = TCMALLOC_DEFAULT_COPTS + TCMALLOC_DEFAULT_CXXOPTS,
    deps = [
        ":common_8k_pages",
        ":mock_huge_page_static_forwarder",
        "//tcmalloc/internal:clock",
        "//tcmalloc/internal:fake_residency",
        "//tcmalloc/internal:logging",
        "//tcmalloc/internal:memory_tag",
        "//tcmalloc/internal:pageflags",
        "//tcmalloc/internal:range_tracker",
        "//tcmalloc/internal:residency",
        "//tcmalloc/internal:scoped_allow_allocation",
        "//tcmalloc/internal:system_allocator",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/log:check",
        "@com_google_absl//absl/numeric:bits",
        "@com_google_absl//absl/status",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/strings:str_format",
        "@com_google_absl//absl/time",
        "@com_google_fuzztest//fuzztest",
        "@com_google_fuzztest//fuzztest:fuzztest_gtest_main",
        "@com_google_googletest//:gtest",
    ],
)

cc_test(
    name = "huge_cache_fuzz",
    srcs = ["huge_cache_fuzz.cc"],
    copts = TCMALLOC_DEFAULT_COPTS + TCMALLOC_DEFAULT_CXXOPTS,
    deps = [
        ":common_8k_pages",
        ":mock_virtual_allocator",
        "//tcmalloc/internal:clock",
        "//tcmalloc/internal:config",
        "//tcmalloc/internal:logging",
        "//tcmalloc/internal:mock_metadata_allocator",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/container:flat_hash_set",
        "@com_google_absl//absl/log:check",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/strings:str_format",
        "@com_google_absl//absl/time",
        "@com_google_absl//absl/types:span",
        "@com_google_fuzztest//fuzztest",
        "@com_google_fuzztest//fuzztest:fuzztest_gtest_main",
        "@com_google_googletest//:gtest",
    ],
)

cc_test(
    name = "huge_region_fuzz",
    srcs = ["huge_region_fuzz.cc"],
    args = ["--fuzztest_stack_limit_kb=2048"],
    copts = TCMALLOC_DEFAULT_COPTS + TCMALLOC_DEFAULT_CXXOPTS,
    data = glob(["testdata/huge_region_fuzz/*"]),
    deps = [
        ":common_8k_pages",
        "//tcmalloc/internal:logging",
        "//tcmalloc/internal:system_allocator",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/container:flat_hash_set",
        "@com_google_absl//absl/log:check",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/strings:str_format",
        "@com_google_absl//absl/strings:string_view",
        "@com_google_absl//absl/types:span",
        "@com_google_fuzztest//fuzztest",
        "@com_google_fuzztest//fuzztest:fuzztest_gtest_main",
        "@com_google_googletest//:gtest",
    ],
)

cc_test(
    name = "huge_page_filler_fuzz",
    srcs = [
        "huge_page_filler_fuzz.cc",
        "testdata/huge_page_filler_fuzz/clusterfuzz_testcase_minimized_huge_page_filler_fuzz_5161409228701696_test.inc",
        "testdata/huge_page_filler_fuzz/clusterfuzz_testcase_minimized_huge_page_filler_fuzz_6053674183688192_test.inc",
        "testdata/huge_page_filler_fuzz/clusterfuzz_testcase_minimized_huge_page_filler_fuzz_6622985612820480.inc",
    ],
    args = [
        "--fuzztest_stack_limit_kb=2048",
    ],
    copts = TCMALLOC_DEFAULT_COPTS + TCMALLOC_DEFAULT_CXXOPTS,
    deps = [
        ":common_8k_pages",
        "//tcmalloc/internal:allocation_guard",
        "//tcmalloc/internal:clock",
        "//tcmalloc/internal:config",
        "//tcmalloc/internal:fake_residency",
        "//tcmalloc/internal:logging",
        "//tcmalloc/internal:memory_tag",
        "//tcmalloc/internal:pageflags",
        "//tcmalloc/internal:range_tracker",
        "//tcmalloc/internal:residency",
        "//tcmalloc/internal:scoped_allow_allocation",
        "//tcmalloc/internal:system_allocator",
        "@com_google_absl//absl/container:flat_hash_map",
        "@com_google_absl//absl/container:flat_hash_set",
        "@com_google_absl//absl/log:check",
        "@com_google_absl//absl/status",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/strings:str_format",
        "@com_google_absl//absl/strings:string_view",
        "@com_google_absl//absl/time",
        "@com_google_absl//absl/types:span",
        "@com_google_fuzztest//fuzztest",
        "@com_google_fuzztest//fuzztest:fuzztest_gtest_main",
        "@com_google_googletest//:gtest",
    ],
)

cc_test(
    name = "huge_page_treatment_fuzz",
    srcs = ["huge_page_treatment_fuzz.cc"],
    copts = TCMALLOC_DEFAULT_COPTS + TCMALLOC_DEFAULT_CXXOPTS,
    deps = [
        ":common_8k_pages",
        "//tcmalloc/internal:config",
        "//tcmalloc/internal:memory_tag",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/strings:string_view",
        "@com_google_absl//absl/time",
        "@com_google_absl//absl/types:span",
        "@com_google_fuzztest//fuzztest",
        "@com_google_fuzztest//fuzztest:fuzztest_gtest_main",
        "@com_google_googletest//:gtest",
    ],
)

cc_test(
    name = "span_fuzz",
    srcs = ["span_fuzz.cc"],
    copts = TCMALLOC_DEFAULT_COPTS + TCMALLOC_DEFAULT_CXXOPTS,
    deps = [
        ":common_8k_pages",
        "//tcmalloc/internal:config",
        "//tcmalloc/internal:logging",
        "//tcmalloc/internal:sampled_allocation",
        "//tcmalloc/testing:testutil",
        "@com_google_absl//absl/types:span",
        "@com_google_fuzztest//fuzztest",
        "@com_google_fuzztest//fuzztest:fuzztest_gtest_main",
        "@com_google_googletest//:gtest",
    ],
)

cc_test(
    name = "sizemap_fuzz",
    srcs = ["sizemap_fuzz.cc"],
    copts = TCMALLOC_DEFAULT_COPTS + TCMALLOC_DEFAULT_CXXOPTS,
    deps = [
        ":common_8k_pages",
        "//tcmalloc/internal:config",
        "//tcmalloc/internal:size_class_info",
        "@com_google_absl//absl/types:span",
        "@com_google_fuzztest//fuzztest",
        "@com_google_fuzztest//fuzztest:fuzztest_gtest_main",
        "@com_google_googletest//:gtest",
    ],
)

cc_test(
    name = "central_freelist_fuzz",
    srcs = ["central_freelist_fuzz.cc"],
    copts = TCMALLOC_DEFAULT_COPTS + TCMALLOC_DEFAULT_CXXOPTS,
    deps = [
        ":common_8k_pages",
        ":mock_static_forwarder_8k_pages",
        "//tcmalloc/internal:config",
        "//tcmalloc/internal:logging",
        "@com_google_absl//absl/log:check",
        "@com_google_absl//absl/strings:str_format",
        "@com_google_absl//absl/time",
        "@com_google_absl//absl/types:span",
        "@com_google_fuzztest//fuzztest",
        "@com_google_fuzztest//fuzztest:fuzztest_gtest_main",
        "@com_google_googletest//:gtest",
    ],
)

cc_test(
    name = "transfer_cache_fuzz",
    srcs = ["transfer_cache_fuzz.cc"],
    copts = TCMALLOC_DEFAULT_COPTS + TCMALLOC_DEFAULT_CXXOPTS,
    deps = [
        ":common_8k_pages",
        ":mock_central_freelist",
        ":mock_transfer_cache",
        "//tcmalloc/internal:config",
        "@com_google_absl//absl/log:check",
        "@com_google_absl//absl/strings:str_format",
        "@com_google_fuzztest//fuzztest",
        "@com_google_fuzztest//fuzztest:fuzztest_gtest_main",
        "@com_google_googletest//:gtest",
    ],
)

create_tcmalloc_testsuite(
    name = "arena_test",
    timeout = "moderate",
    srcs = ["arena_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    tags = [
    ],
    deps = [
        "//tcmalloc/internal:config",
        "@com_google_absl//absl/base",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_test(
    name = "transfer_cache_test",
    timeout = "moderate",
    srcs = ["transfer_cache_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    malloc = "//tcmalloc",
    shard_count = 3,
    deps = [
        ":common_8k_pages",
        ":mock_central_freelist",
        ":mock_transfer_cache",
        "//tcmalloc/internal:atomic_stats_counter",
        "//tcmalloc/internal:logging",
        "//tcmalloc/internal:percpu",
        "//tcmalloc/testing:testutil",
        "//tcmalloc/testing:thread_manager",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/strings:str_format",
        "@com_google_absl//absl/time",
        "@com_google_absl//absl/types:span",
        "@com_google_googletest//:gtest_main",
    ],
)

create_tcmalloc_benchmark(
    name = "transfer_cache_benchmark",
    srcs = ["transfer_cache_benchmark.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    malloc = "//tcmalloc",
    deps = [
        ":common_8k_pages",
        ":mock_central_freelist",
        ":mock_transfer_cache",
        "//tcmalloc/internal:config",
        "@com_github_google_benchmark//:benchmark",
        "@com_google_absl//absl/random",
        "@com_google_absl//absl/random:distributions",
        "@com_google_absl//absl/types:optional",
    ],
)

cc_test(
    name = "histogram_test",
    srcs = ["histogram_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        ":common_8k_pages",
        "//tcmalloc/internal:logging",
        "//tcmalloc/testing:testutil",
        "@com_google_absl//absl/time",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_test(
    name = "huge_cache_test",
    srcs = ["huge_cache_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        ":common_8k_pages",
        ":mock_virtual_allocator",
        "//tcmalloc/internal:clock",
        "//tcmalloc/internal:config",
        "//tcmalloc/internal:logging",
        "//tcmalloc/internal:mock_metadata_allocator",
        "//tcmalloc/internal:system_allocator",
        "@com_google_absl//absl/random",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/time",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_test(
    name = "huge_allocator_test",
    srcs = ["huge_allocator_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        ":common_8k_pages",
        ":mock_virtual_allocator",
        "//tcmalloc/internal:config",
        "//tcmalloc/internal:logging",
        "//tcmalloc/internal:mock_metadata_allocator",
        "@com_google_absl//absl/base",
        "@com_google_absl//absl/random",
        "@com_google_absl//absl/time",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_test(
    name = "huge_page_subrelease_test",
    srcs = ["huge_page_subrelease_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        ":common_8k_pages",
        "//tcmalloc/internal:clock",
        "//tcmalloc/internal:logging",
        "//tcmalloc/testing:testutil",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/time",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_test(
    name = "huge_page_tracker_test",
    timeout = "long",
    srcs = ["huge_page_tracker_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    linkstatic = 1,
    shard_count = 3,
    deps = [
        ":common_8k_pages",
        "//tcmalloc/internal:clock",
        "//tcmalloc/internal:config",
        "//tcmalloc/internal:logging",
        "//tcmalloc/internal:memory_tag",
        "//tcmalloc/internal:range_tracker",
        "//tcmalloc/internal:system_allocator",
        "//tcmalloc/testing:testutil",
        "@com_google_absl//absl/algorithm:container",
        "@com_google_absl//absl/base",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/container:flat_hash_map",
        "@com_google_absl//absl/container:flat_hash_set",
        "@com_google_absl//absl/flags:flag",
        "@com_google_absl//absl/random",
        "@com_google_absl//absl/status",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/strings:str_format",
        "@com_google_absl//absl/synchronization",
        "@com_google_absl//absl/time",
        "@com_google_googletest//:gtest_main",
    ],
)

create_tcmalloc_benchmark(
    name = "huge_page_filler_benchmark",
    srcs = ["huge_page_filler_benchmark.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        ":common_8k_pages",
        "//tcmalloc/internal:clock",
        "//tcmalloc/internal:config",
        "//tcmalloc/internal:fake_residency",
        "//tcmalloc/internal:logging",
        "//tcmalloc/internal:memory_tag",
        "//tcmalloc/internal:pageflags",
        "//tcmalloc/internal:range_tracker",
        "//tcmalloc/internal:residency",
        "@com_github_google_benchmark//:benchmark",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/strings:string_view",
        "@com_google_absl//absl/time",
    ],
)

cc_test(
    name = "huge_page_filler_test",
    timeout = "long",
    srcs = ["huge_page_filler_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    linkstatic = 1,
    shard_count = 3,
    deps = [
        ":common_8k_pages",
        "//tcmalloc/internal:clock",
        "//tcmalloc/internal:config",
        "//tcmalloc/internal:fake_clock",
        "//tcmalloc/internal:fake_residency",
        "//tcmalloc/internal:logging",
        "//tcmalloc/internal:memory_tag",
        "//tcmalloc/internal:pageflags",
        "//tcmalloc/internal:range_tracker",
        "//tcmalloc/internal:residency",
        "//tcmalloc/internal:system_allocator",
        "//tcmalloc/testing:testutil",
        "@com_github_google_benchmark//:benchmark",
        "@com_google_absl//absl/algorithm:container",
        "@com_google_absl//absl/base",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/container:flat_hash_map",
        "@com_google_absl//absl/container:flat_hash_set",
        "@com_google_absl//absl/flags:flag",
        "@com_google_absl//absl/random",
        "@com_google_absl//absl/status",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/strings:str_format",
        "@com_google_absl//absl/synchronization",
        "@com_google_absl//absl/time",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_test(
    name = "huge_page_treatment_test",
    timeout = "long",
    srcs = ["huge_page_treatment_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    linkstatic = 1,
    shard_count = 3,
    deps = [
        ":common_8k_pages",
        "//tcmalloc/internal:clock",
        "//tcmalloc/internal:config",
        "//tcmalloc/internal:memory_tag",
        "//tcmalloc/internal:numa",
        "//tcmalloc/internal:page_size",
        "//tcmalloc/internal:pageflags",
        "//tcmalloc/internal:residency",
        "//tcmalloc/internal:system_allocator",
        "//tcmalloc/testing:smaps",
        "@com_google_absl//absl/status",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/time",
        "@com_google_googletest//:gtest_main",
    ],
)

create_tcmalloc_benchmark(
    name = "huge_page_aware_allocator_benchmark",
    srcs = ["huge_page_aware_allocator_benchmark.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    malloc = "//tcmalloc",
    deps = [
        ":common_8k_pages",
        "//tcmalloc/internal:allocation_guard",
        "//tcmalloc/internal:config",
        "//tcmalloc/internal:logging",
        "//tcmalloc/internal:page_size",
        "//tcmalloc/internal:sysinfo",
        "@com_github_google_benchmark//:benchmark",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/flags:flag",
        "@com_google_absl//absl/random",
        "@com_google_absl//absl/synchronization",
    ],
)

cc_test(
    name = "huge_page_aware_allocator_test",
    srcs = ["huge_page_aware_allocator_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    linkstatic = 1,
    malloc = "//tcmalloc",
    deps = [
        ":common_8k_pages",
        ":malloc_extension",
        ":mock_huge_page_static_forwarder",
        ":page_allocator_test_util",
        "//tcmalloc/internal:config",
        "//tcmalloc/internal:fake_residency",
        "//tcmalloc/internal:logging",
        "//tcmalloc/internal:memory_tag",
        "//tcmalloc/internal:page_allocation_status",
        "//tcmalloc/internal:page_size",
        "//tcmalloc/internal:pageflags",
        "//tcmalloc/internal:system_allocator",
        "//tcmalloc/testing:testutil",
        "//tcmalloc/testing:thread_manager",
        "@com_github_google_benchmark//:benchmark",
        "@com_google_absl//absl/base",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/base:nullability",
        "@com_google_absl//absl/container:btree",
        "@com_google_absl//absl/container:flat_hash_map",
        "@com_google_absl//absl/random",
        "@com_google_absl//absl/random:bit_gen_ref",
        "@com_google_absl//absl/random:distributions",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/strings:str_format",
        "@com_google_absl//absl/synchronization",
        "@com_google_absl//absl/time",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_test(
    name = "huge_region_test",
    srcs = ["huge_region_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        ":common_8k_pages",
        "//tcmalloc/internal:clock",
        "//tcmalloc/internal:logging",
        "//tcmalloc/internal:memory_tag",
        "//tcmalloc/internal:system_allocator",
        "//tcmalloc/testing:thread_manager",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/container:fixed_array",
        "@com_google_absl//absl/random",
        "@com_google_absl//absl/strings:string_view",
        "@com_google_absl//absl/synchronization",
        "@com_google_absl//absl/time",
        "@com_google_absl//absl/types:span",
        "@com_google_googletest//:gtest_main",
    ],
)

create_tcmalloc_benchmark(
    name = "guarded_page_allocator_benchmark",
    srcs = ["guarded_page_allocator_benchmark.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    malloc = "//tcmalloc",
    deps = [
        ":common_8k_pages",
        ":malloc_extension",
        "//tcmalloc/internal:config",
        "//tcmalloc/internal:logging",
        "//tcmalloc/internal:page_size",
        "@com_github_google_benchmark//:benchmark",
    ],
)

cc_test(
    name = "guarded_page_allocator_test",
    srcs = ["guarded_page_allocator_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    malloc = "//tcmalloc",
    shard_count = 4,
    tags = [
        "nohwasan",
    ],
    deps = [
        ":common_8k_pages",
        ":malloc_extension",
        "//tcmalloc/internal:logging",
        "//tcmalloc/internal:page_size",
        "//tcmalloc/internal:sysinfo",
        "//tcmalloc/testing:testutil",
        "@com_google_absl//absl/base",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/container:flat_hash_set",
        "@com_google_absl//absl/numeric:bits",
        "@com_google_absl//absl/strings",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_test(
    name = "guarded_page_allocator_profile_test",
    srcs = ["guarded_page_allocator_profile_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    malloc = "//tcmalloc",
    tags = [
        "noasan",
        "nomsan",
        "notsan",
    ],
    deps = [
        ":common_8k_pages",
        ":malloc_extension",
        "//tcmalloc/testing:testutil",
        "@com_google_absl//absl/container:flat_hash_set",
        "@com_google_absl//absl/functional:function_ref",
        "@com_google_absl//absl/log:check",
        "@com_google_googletest//:gtest_main",
    ],
)

create_tcmalloc_testsuite(
    name = "pagemap_test",
    srcs = ["pagemap_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        "//tcmalloc/internal:config",
        "@com_google_absl//absl/random",
        "@com_google_googletest//:gtest_main",
    ],
)

create_tcmalloc_testsuite(
    name = "stack_trace_table_test",
    srcs = ["stack_trace_table_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        ":malloc_extension",
        ":malloc_hook",
        "//tcmalloc/internal:logging",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/strings:str_format",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_test(
    name = "malloc_extension_fuzz",
    srcs = ["malloc_extension_fuzz.cc"],
    copts = TCMALLOC_DEFAULT_COPTS + TCMALLOC_DEFAULT_CXXOPTS,
    data = glob(["testdata/malloc_extension_fuzz/*"]),
    malloc = "//tcmalloc",
    deps = [
        ":malloc_extension",
        "@com_google_absl//absl/strings:string_view",
        "@com_google_fuzztest//fuzztest",
        "@com_google_fuzztest//fuzztest:fuzztest_gtest_main",
        "@com_google_googletest//:gtest",
    ],
)

cc_test(
    name = "page_allocator_test",
    srcs = ["page_allocator_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    linkstatic = 1,
    deps = [
        ":common_8k_pages",
        ":malloc_extension",
        ":page_allocator_test_util",
        "//tcmalloc/internal:config",
        "//tcmalloc/internal:logging",
        "//tcmalloc/internal:memory_tag",
        "//tcmalloc/internal:page_allocator_hooks",
        "//tcmalloc/internal:pageflags",
        "//tcmalloc/testing:testutil",
        "@com_google_absl//absl/base",
        "@com_google_absl//absl/base:nullability",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_test(
    name = "page_allocator_test_partitioned",
    srcs = ["page_allocator_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    env = {"TCMALLOC_HEAP_PARTITIONING": "true"},
    linkstatic = 1,
    deps = [
        ":common_8k_pages",
        ":malloc_extension",
        ":page_allocator_test_util",
        "//tcmalloc/internal:config",
        "//tcmalloc/internal:logging",
        "//tcmalloc/internal:memory_tag",
        "//tcmalloc/internal:page_allocator_hooks",
        "//tcmalloc/internal:pageflags",
        "//tcmalloc/testing:testutil",
        "@com_google_absl//absl/base",
        "@com_google_absl//absl/base:nullability",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_test(
    name = "error_reporting_test",
    srcs = ["error_reporting_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        ":common_8k_pages",
        "//tcmalloc/internal:page_size",
        "//tcmalloc/internal:sampled_allocation",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_test(
    name = "segv_handler_test",
    srcs = ["segv_handler_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    malloc = "//tcmalloc",
    deps = [
        ":common_8k_pages",
        ":malloc_extension",
        "//tcmalloc/internal:logging",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_test(
    name = "thread_cache_test",
    size = "medium",
    srcs = ["thread_cache_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    linkstatic = 1,
    malloc = "//tcmalloc:tcmalloc_deprecated_perthread",
    tags = [
        "noasan",
        "nomsan",
        "notsan",
        "noubsan",
    ],
    deps = [
        ":malloc_extension",
        "//tcmalloc/internal:logging",
        "//tcmalloc/internal:parameter_accessors",
        "//tcmalloc/testing:smaps",
        "//tcmalloc/testing:testutil",
        "@com_github_google_benchmark//:benchmark",
        "@com_google_absl//absl/time",
        "@com_google_googletest//:gtest_main",
    ],
)

create_tcmalloc_testsuite(
    name = "size_classes_test",
    srcs = ["size_classes_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        "//tcmalloc/internal:config",
        "//tcmalloc/internal:size_class_info",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/random",
        "@com_google_absl//absl/types:span",
        "@com_google_googletest//:gtest_main",
    ],
)

create_tcmalloc_testsuite(
    name = "span_test",
    timeout = "long",
    srcs = ["span_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        "//tcmalloc/internal:logging",
        "@com_github_google_benchmark//:benchmark",
        "@com_google_absl//absl/base",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/container:flat_hash_map",
        "@com_google_absl//absl/container:flat_hash_set",
        "@com_google_absl//absl/random",
        "@com_google_absl//absl/types:span",
        "@com_google_googletest//:gtest_main",
    ],
)

create_tcmalloc_benchmark(
    name = "span_benchmark",
    srcs = ["span_benchmark.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    malloc = ":tcmalloc",
    deps = [
        ":common_8k_pages",
        "//tcmalloc/internal:allocation_guard",
        "//tcmalloc/internal:config",
        "//tcmalloc/internal:logging",
        "@com_github_google_benchmark//:benchmark",
        "@com_google_absl//absl/random",
        "@com_google_absl//absl/types:span",
    ],
)

cc_test(
    name = "stats_test",
    srcs = ["stats_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    malloc = "//tcmalloc",
    deps = [
        ":common_8k_pages",
        "//tcmalloc/internal:logging",
        "//tcmalloc/testing:testutil",
        "@com_google_absl//absl/base",
        "@com_google_absl//absl/time",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_test(
    name = "global_stats_test",
    srcs = ["global_stats_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    linkstatic = 1,
    malloc = "//tcmalloc:tcmalloc_deprecated_perthread",
    tags = [
        "noasan",
        "nomsan",
        "notsan",
        "noubsan",
    ],
    deps = [
        ":malloc_extension",
        "//tcmalloc/internal:parameter_accessors",
        "//tcmalloc/internal:percpu",
        "//tcmalloc/testing:testutil",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_test(
    name = "huge_address_map_test",
    srcs = ["huge_address_map_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        ":common_8k_pages",
        "//tcmalloc/internal:mock_metadata_allocator",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_library(
    name = "malloc_extension",
    srcs = ["malloc_extension.cc"],
    hdrs = [
        "internal_malloc_extension.h",
        "malloc_extension.h",
    ],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//visibility:public",
    ],
    deps = [
        ":malloc_hook",
        "@com_google_absl//absl/base",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/base:malloc_internal",
        "@com_google_absl//absl/base:nullability",
        "@com_google_absl//absl/functional:function_ref",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/time",
        "@com_google_absl//absl/types:optional",
        "@com_google_absl//absl/types:span",
    ],
)

cc_library(
    name = "malloc_tracing_extension",
    srcs = ["malloc_tracing_extension.cc"],
    hdrs = [
        "internal_malloc_tracing_extension.h",
        "malloc_tracing_extension.h",
    ],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        ":__subpackages__",
    ],
    deps = [
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/status",
        "@com_google_absl//absl/status:statusor",
    ],
)

cc_library(
    name = "new_extension",
    hdrs = ["new_extension.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deprecation = "Use :malloc_extension directly",
    visibility = [":__subpackages__"],
    deps = [
        ":malloc_extension",
        "@com_google_absl//absl/base:core_headers",
    ],
)

create_tcmalloc_testsuite(
    name = "new_extension_test",
    srcs = ["new_extension_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    shard_count = 6,
    deps = [
        ":malloc_extension",
        "//tcmalloc/internal:is_aligned_to",
        "//tcmalloc/internal:page_size",
        "//tcmalloc/testing:testutil",
        "@com_github_google_benchmark//:benchmark",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/numeric:bits",
        "@com_google_absl//absl/random",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_test(
    name = "experiment_config_test",
    srcs = ["experiment_config_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        ":experiment",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_test(
    name = "experiment_fuzz",
    srcs = ["experiment_fuzz.cc"],
    copts = TCMALLOC_DEFAULT_COPTS + TCMALLOC_DEFAULT_CXXOPTS,
    deps = [
        ":experiment",
        "@com_google_absl//absl/algorithm:container",
        "@com_google_absl//absl/strings",
        "@com_google_fuzztest//fuzztest",
        "@com_google_fuzztest//fuzztest:fuzztest_gtest_main",
        "@com_google_googletest//:gtest",
    ],
)

create_percpu_tcmalloc_testsuite(
    name = "cpu_cache_test",
    timeout = "long",
    srcs = ["cpu_cache_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    # Some experiments change expected size class capacities.
    env = {"BORG_EXPERIMENTS": ""},
    # There can be only one CpuCache due to slab offset caching in rseq.
    malloc = "//tcmalloc/internal:system_malloc",
    shard_count = 3,
    tags = ["noubsan"],
    deps = [
        ":common_8k_pages",
        ":mock_central_freelist",
        ":mock_cpu_cache",
        ":mock_transfer_cache",
        "//tcmalloc/internal:affinity",
        "//tcmalloc/internal:bytes",
        "//tcmalloc/internal:config",
        "//tcmalloc/internal:fake_clock",
        "//tcmalloc/internal:logging",
        "//tcmalloc/internal:optimization",
        "//tcmalloc/internal:percpu",
        "//tcmalloc/internal:percpu_tcmalloc",
        "//tcmalloc/internal:size_class_info",
        "//tcmalloc/internal:sysinfo",
        "//tcmalloc/testing:rseq_util",
        "//tcmalloc/testing:testutil",
        "//tcmalloc/testing:thread_manager",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/base:dynamic_annotations",
        "@com_google_absl//absl/container:btree",
        "@com_google_absl//absl/container:flat_hash_set",
        "@com_google_absl//absl/functional:function_ref",
        "@com_google_absl//absl/random",
        "@com_google_absl//absl/random:bit_gen_ref",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/strings:str_format",
        "@com_google_absl//absl/strings:string_view",
        "@com_google_absl//absl/synchronization",
        "@com_google_absl//absl/time",
        "@com_google_absl//absl/types:span",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_test(
    name = "cpu_cache_fuzz",
    srcs = ["cpu_cache_fuzz.cc"],
    copts = TCMALLOC_DEFAULT_COPTS + TCMALLOC_DEFAULT_CXXOPTS,
    # There can be only one CpuCache due to slab offset caching in rseq.
    malloc = "//tcmalloc/internal:system_malloc",
    tags = [
        "noubsan",  # matches cpu_cache_test and percpu_tcmalloc_fuzz
    ],
    deps = [
        ":common_8k_pages",
        ":mock_central_freelist",
        ":mock_cpu_cache",
        ":mock_transfer_cache",
        "//tcmalloc/internal:config",
        "//tcmalloc/internal:fake_clock",
        "//tcmalloc/internal:logging",
        "//tcmalloc/internal:percpu",
        "//tcmalloc/internal:percpu_tcmalloc",
        "//tcmalloc/internal:sysinfo",
        "//tcmalloc/testing:rseq_util",
        "//tcmalloc/testing:testutil",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/numeric:bits",
        "@com_google_absl//absl/strings:str_format",
        "@com_google_absl//absl/time",
        "@com_google_absl//absl/types:span",
        "@com_google_fuzztest//fuzztest",
        "@com_google_fuzztest//fuzztest:fuzztest_gtest_main",
        "@com_google_googletest//:gtest",
    ],
)

cc_test(
    name = "cpu_cache_activate_test",
    srcs = ["cpu_cache_activate_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    malloc = ":tcmalloc_deprecated_perthread",
    tags = ["noubsan"],
    deps = [
        ":common_deprecated_perthread",
        ":malloc_extension",
        "//tcmalloc/internal:percpu",
        "//tcmalloc/internal:sysinfo",
        "//tcmalloc/testing:rseq_util",
        "@com_github_google_benchmark//:benchmark",
        "@com_google_absl//absl/base",
        "@com_google_absl//absl/random",
        "@com_google_absl//absl/synchronization",
        "@com_google_absl//absl/time",
        "@com_google_googletest//:gtest_main",
    ],
)

create_tcmalloc_testsuite(
    name = "central_freelist_test",
    srcs = ["central_freelist_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    shard_count = 6,
    tags = [
    ],
    variant_deps = [
        ":mock_static_forwarder",
    ],
    deps = [
        "//tcmalloc/internal:logging",
        "//tcmalloc/internal:size_class_info",
        "//tcmalloc/testing:testutil",
        "//tcmalloc/testing:thread_manager",
        "@com_github_google_benchmark//:benchmark",
        "@com_google_absl//absl/algorithm:container",
        "@com_google_absl//absl/base",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/container:fixed_array",
        "@com_google_absl//absl/container:flat_hash_map",
        "@com_google_absl//absl/container:flat_hash_set",
        "@com_google_absl//absl/memory",
        "@com_google_absl//absl/numeric:bits",
        "@com_google_absl//absl/random",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/strings:str_format",
        "@com_google_absl//absl/synchronization",
        "@com_google_absl//absl/time",
        "@com_google_absl//absl/types:span",
        "@com_google_googletest//:gtest_main",
    ],
)

create_tcmalloc_benchmark_suite(
    name = "central_freelist_benchmark",
    srcs = ["central_freelist_benchmark.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        "//tcmalloc/internal:bytes",
        "//tcmalloc/internal:config",
        "//tcmalloc/internal:logging",
        "@com_github_google_benchmark//:benchmark",
        "@com_google_absl//absl/algorithm:container",
        "@com_google_absl//absl/base",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/container:flat_hash_map",
        "@com_google_absl//absl/random",
        "@com_google_absl//absl/synchronization",
        "@com_google_absl//absl/time",
        "@com_google_absl//absl/types:span",
    ],
)

cc_library(
    name = "profile_marshaler",
    srcs = ["profile_marshaler.cc"],
    hdrs = ["profile_marshaler.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = ["//visibility:public"],
    deps = [
        ":malloc_extension",
        "//tcmalloc/internal:profile_builder",
        "@com_google_absl//absl/status:statusor",
        "@com_google_protobuf//:protobuf",
    ],
)

cc_test(
    name = "profile_marshaler_test",
    srcs = ["profile_marshaler_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        ":malloc_extension",
        ":profile_marshaler",
        "//tcmalloc/internal:fake_profile",
        "//tcmalloc/internal:profile_cc_proto",
        "@com_google_absl//absl/memory",
        "@com_google_absl//absl/status:statusor",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/time",
        "@com_google_googletest//:gtest_main",
        "@com_google_protobuf//:protobuf",
        "@com_googlesource_code_re2//:re2",
    ],
)

create_tcmalloc_testsuite(
    name = "allocation_sample_test",
    srcs = ["allocation_sample_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        "//tcmalloc/internal:logging",
        "//tcmalloc/testing:thread_manager",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/random",
        "@com_google_absl//absl/random:bit_gen_ref",
        "@com_google_absl//absl/synchronization",
        "@com_google_absl//absl/time",
        "@com_google_googletest//:gtest_main",
    ],
)

create_tcmalloc_testsuite(
    name = "pages_test",
    srcs = ["pages_test.cc"],
    deps = [
        "@com_github_google_benchmark//:benchmark",
        "@com_google_googletest//:gtest_main",
    ],
)

create_tcmalloc_testsuite(
    name = "sizemap_test",
    srcs = ["sizemap_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        ":malloc_extension",
        "//tcmalloc/internal:parameter_accessors",
        "//tcmalloc/internal:size_class_info",
        "@com_google_googletest//:gtest_main",
    ],
)

create_tcmalloc_testsuite(
    name = "static_forwarder_test",
    srcs = ["static_forwarder_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        ":experiment",
        "//tcmalloc/internal:logging",
        "//tcmalloc/testing:testutil",
        "@com_google_absl//absl/algorithm:container",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/container:fixed_array",
        "@com_google_absl//absl/strings:str_format",
        "@com_google_absl//absl/types:span",
        "@com_google_fuzztest//fuzztest",
        "@com_google_fuzztest//fuzztest:fuzztest_gtest_main",
        "@com_google_googletest//:gtest",
    ],
)

cc_library(
    name = "malloc_hook_internal",
    srcs = ["malloc_hook.cc"],
    hdrs = ["malloc_hook.h"],
    textual_hdrs = ["malloc_hook_invoke.h"],
    deps = [
        "//tcmalloc/internal:config",
        "//tcmalloc/internal:hook_list",
        "@com_google_absl//absl/base",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/time",
        "@com_google_absl//absl/types:span",
    ],
)

cc_library(
    name = "malloc_hook_sanitizer",
    srcs = ["malloc_hook_sanitizer.cc"],
    linkstatic = 1,
    deps = [
        ":malloc_hook_internal",
        "//tcmalloc/internal:config",
        "//tcmalloc/internal:hook_list",
        "@com_google_absl//absl/base:config",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/time",
        "@com_google_absl//absl/types:span",
    ],
    alwayslink = 1,
)

cc_library(
    name = "malloc_hook",
    hdrs = ["malloc_hook.h"],
    textual_hdrs = ["malloc_hook_invoke.h"],
    visibility = [
        "//visibility:public",
    ],
    deps = [
        ":malloc_hook_internal",
        ":malloc_hook_sanitizer",
        "//tcmalloc/internal:config",
        "//tcmalloc/internal:hook_list",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/time",
        "@com_google_absl//absl/types:span",
    ],
)

cc_library(
    name = "alloc_at_least",
    srcs = ["alloc_at_least.cc"],
    hdrs = ["alloc_at_least.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        ":tcmalloc_tests",
    ],
    deps = ["@com_google_absl//absl/base:core_headers"],
)

cc_binary(
    name = "dump_cpu_slab_allocation",
    testonly = 1,
    srcs = ["dump_cpu_slab_allocation.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        ":common_8k_pages",
        ":mock_central_freelist",
        ":mock_transfer_cache",
        "//tcmalloc/internal:numa",
        "//tcmalloc/internal:percpu_tcmalloc",
        "@com_google_absl//absl/strings:string_view",
    ],
)

genrule(
    name = "gen_dump_cpu_slab_allocation",
    testonly = 1,
    outs = ["cpu_slab_allocation.txt"],
    cmd = "$(location :dump_cpu_slab_allocation) > \"$@\"",
    tools = [":dump_cpu_slab_allocation"],
)

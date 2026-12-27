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
# Internal libraries used for the implementation and testing of TCMalloc.

load("@com_google_protobuf//bazel:cc_proto_library.bzl", "cc_proto_library")
load("@com_google_protobuf//bazel:proto_library.bzl", "proto_library")
load("@rules_cc//cc:cc_binary.bzl", "cc_binary")
load("@rules_cc//cc:cc_library.bzl", "cc_library")
load("@rules_cc//cc:cc_test.bzl", "cc_test")
load("//tcmalloc:copts.bzl", "TCMALLOC_DEFAULT_COPTS", "TCMALLOC_DEFAULT_CXXOPTS")
load("//tcmalloc:variants.bzl", "create_tcmalloc_benchmark")
load(":percpu.bzl", "create_percpu_tcmalloc_testsuite")

package(default_visibility = ["//visibility:private"])

licenses(["notice"])

cc_library(
    name = "affinity",
    testonly = 1,
    srcs = ["affinity.cc"],
    hdrs = ["affinity.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":config",
        ":cpu_utils",
        ":logging",
        "@com_google_absl//absl/log",
        "@com_google_absl//absl/types:span",
    ],
)

cc_test(
    name = "affinity_test",
    srcs = ["affinity_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        ":affinity",
        ":cpu_utils",
        ":percpu",
        "@com_google_absl//absl/types:span",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_library(
    name = "allocation_guard",
    srcs = ["allocation_guard.cc"],
    hdrs = ["allocation_guard.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":config",
        "//tcmalloc:malloc_hook",
        "@com_google_absl//absl/base",
        "@com_google_absl//absl/base:core_headers",
    ],
)

cc_library(
    name = "scoped_allow_allocation",
    testonly = 1,
    hdrs = ["scoped_allow_allocation.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":allocation_guard",
    ],
)

cc_test(
    name = "allocation_guard_test",
    srcs = ["allocation_guard_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        ":allocation_guard",
        "@com_google_absl//absl/base",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_library(
    name = "atomic_danger",
    hdrs = ["atomic_danger.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = ["//visibility:private"],
    deps = [":config"],
)

cc_library(
    name = "atomic_stats_counter",
    hdrs = ["atomic_stats_counter.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":config",
        ":logging",
        "@com_google_absl//absl/base:core_headers",
    ],
)

cc_library(
    name = "central_freelist_hooks",
    srcs = ["central_freelist_hooks.cc"],
    hdrs = ["central_freelist_hooks.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = ["//tcmalloc:__subpackages__"],
    deps = [
        ":config",
        ":hook_list",
        ":logging",
        "@com_google_absl//absl/base",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/types:span",
    ],
)

cc_library(
    name = "page_allocator_hooks",
    srcs = ["page_allocator_hooks.cc"],
    hdrs = ["page_allocator_hooks.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = ["//tcmalloc:__subpackages__"],
    deps = [
        ":config",
        ":hook_list",
        ":logging",
        ":memory_tag",
        "@com_google_absl//absl/base",
        "@com_google_absl//absl/base:core_headers",
    ],
)

cc_library(
    name = "page_allocation_status",
    srcs = ["page_allocation_status.cc"],
    hdrs = ["page_allocation_status.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":parameter_accessors",
        ":range_tracker",
    ],
)

cc_library(
    name = "clock",
    hdrs = ["clock.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = ["//tcmalloc:__subpackages__"],
    deps = [
        ":config",
        ":logging",
        "@com_google_absl//absl/base",
        "@com_google_absl//absl/time",
    ],
)

cc_test(
    name = "clock_test",
    srcs = ["clock_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        ":clock",
        "@com_google_absl//absl/time",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_library(
    name = "config",
    hdrs = ["config.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        "@com_google_absl//absl/base:config",
        "@com_google_absl//absl/base:core_headers",
    ],
)

cc_test(
    name = "config_test",
    srcs = ["config_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        ":config",
        ":util",
        "@com_google_absl//absl/strings",
        "@com_google_googletest//:gtest_main",
        "@com_google_protobuf//:protobuf",
    ],
)

cc_library(
    name = "constant_divisor",
    hdrs = ["constant_divisor.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":config",
        ":logging",
        "@com_google_absl//absl/numeric:bits",
        "@com_google_absl//absl/numeric:int128",
    ],
)

cc_test(
    name = "constant_divisor_test",
    srcs = ["constant_divisor_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        ":constant_divisor",
        "@com_google_absl//absl/random",
        "@com_google_absl//absl/random:bit_gen_ref",
        "@com_google_absl//absl/random:distributions",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_test(
    name = "constant_divisor_fuzz",
    srcs = ["constant_divisor_fuzz.cc"],
    copts = TCMALLOC_DEFAULT_COPTS + TCMALLOC_DEFAULT_CXXOPTS,
    deps = [
        ":constant_divisor",
        "@com_google_fuzztest//fuzztest",
        "@com_google_fuzztest//fuzztest:fuzztest_gtest_main",
        "@com_google_googletest//:gtest",
    ],
)

cc_library(
    name = "bytes",
    hdrs = ["bytes.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":config",
        ":logging",
        ":optimization",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/strings",
    ],
)

cc_test(
    name = "bytes_test",
    srcs = ["bytes_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        ":bytes",
        "@com_github_google_benchmark//:benchmark",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_library(
    name = "hardware_pages",
    hdrs = ["hardware_pages.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":config",
        ":logging",
        ":optimization",
        ":page_size",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/strings:str_format",
    ],
)

cc_test(
    name = "hardware_pages_test",
    srcs = ["hardware_pages_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        ":hardware_pages",
        ":page_size",
        "@com_github_google_benchmark//:benchmark",
        "@com_google_absl//absl/flags:flag",
        "@com_google_absl//absl/strings",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_library(
    name = "declarations",
    hdrs = ["declarations.h"],
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
)

cc_library(
    name = "environment",
    srcs = ["environment.cc"],
    hdrs = ["environment.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":config",
        "@com_google_absl//absl/base:core_headers",
    ],
)

cc_test(
    name = "environment_test",
    srcs = ["environment_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        ":environment",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_library(
    name = "explicitly_constructed",
    hdrs = ["explicitly_constructed.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = ["//tcmalloc:__subpackages__"],
    deps = [
        ":config",
    ],
)

cc_library(
    name = "exponential_biased",
    hdrs = ["exponential_biased.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
)

cc_test(
    name = "exponential_biased_test",
    srcs = ["exponential_biased_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        ":exponential_biased",
        "//tcmalloc/testing:testutil",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_library(
    name = "fake_profile",
    hdrs = ["fake_profile.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        "//tcmalloc:malloc_extension",
        "@com_google_absl//absl/functional:function_ref",
        "@com_google_absl//absl/time",
    ],
)

cc_library(
    name = "fake_residency",
    testonly = 1,
    hdrs = ["fake_residency.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":config",
        ":page_size",
        ":residency",
        "@com_google_absl//absl/status",
    ],
)

cc_library(
    name = "gwp_asan_state",
    hdrs = ["gwp_asan_state.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":config",
        ":logging",
        "//tcmalloc:malloc_extension",
        "@com_google_absl//absl/types:span",
    ],
)

cc_test(
    name = "gwp_asan_state_test",
    srcs = ["gwp_asan_state_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        ":config",
        ":gwp_asan_state",
        "//tcmalloc:malloc_extension",
        "@com_google_absl//absl/types:span",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_library(
    name = "hook_list",
    srcs = ["hook_list.cc"],
    hdrs = ["hook_list.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__subpackages__",
        "@com_google_absl//absl/base:__pkg__",
    ],
    deps = [
        ":config",
        "@com_google_absl//absl/base",
        "@com_google_absl//absl/base:core_headers",
    ],
)

cc_library(
    name = "linked_list",
    hdrs = ["linked_list.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":config",
        ":logging",
        "@com_google_absl//absl/base:core_headers",
    ],
)

create_tcmalloc_benchmark(
    name = "linked_list_benchmark",
    srcs = ["linked_list_benchmark.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    malloc = "//tcmalloc",
    deps = [
        ":config",
        ":linked_list",
        ":logging",
        ":mock_span",
        "@com_github_google_benchmark//:benchmark",
        "@com_google_absl//absl/random",
    ],
)

cc_test(
    name = "linked_list_test",
    size = "small",
    srcs = ["linked_list_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    linkstatic = 1,
    deps = [
        ":linked_list",
        ":mock_span",
        "@com_google_absl//absl/container:flat_hash_set",
        "@com_google_absl//absl/random",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_library(
    name = "linux_syscall_support",
    hdrs = ["linux_syscall_support.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "@do_not_use_for_gloop_visibility_only//gloop/base:__subpackages__",
    ],
)

cc_library(
    name = "logging",
    srcs = ["logging.cc"],
    hdrs = ["logging.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__pkg__",
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":allocation_guard",
        ":config",
        ":environment",
        ":parameter_accessors",
        "//tcmalloc:malloc_extension",
        "//tcmalloc:malloc_hook",
        "@com_google_absl//absl/algorithm:container",
        "@com_google_absl//absl/base",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/debugging:stacktrace",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/strings:str_format",
        "@com_google_absl//absl/time",
        "@com_google_absl//absl/types:span",
    ],
)

cc_test(
    name = "logging_test",
    srcs = ["logging_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    data = [
    ],
    tags = ["nohwasan"],
    deps = [
        ":logging",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/strings:string_view",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_binary(
    name = "logging_test_helper",
    testonly = 1,
    srcs = ["logging_test_helper.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    malloc = "//tcmalloc",
    deps = [":memory_stats"],
)

cc_library(
    name = "memory_stats",
    srcs = ["memory_stats.cc"],
    hdrs = ["memory_stats.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":config",
        ":logging",
        ":util",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/functional:function_ref",
        "@com_google_absl//absl/strings",
    ],
)

cc_test(
    name = "memory_stats_test",
    srcs = ["memory_stats_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        ":memory_stats",
        ":page_size",
        "@com_google_absl//absl/functional:function_ref",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/strings:string_view",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_library(
    name = "memory_tag",
    srcs = ["memory_tag.cc"],
    hdrs = ["memory_tag.h"],
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":config",
        ":logging",
        ":optimization",
        "@com_google_absl//absl/strings:string_view",
    ],
)

cc_library(
    name = "mincore",
    srcs = ["mincore.cc"],
    hdrs = ["mincore.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    linkstatic = 1,
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":config",
        ":page_size",
        "@com_google_absl//absl/base:core_headers",
    ],
)

cc_library(
    name = "residency",
    srcs = ["residency.cc"],
    hdrs = ["residency.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    linkstatic = 1,
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":config",
        ":logging",
        ":page_size",
        ":range_tracker",
        ":util",
        "@com_google_absl//absl/algorithm:container",
        "@com_google_absl//absl/functional:function_ref",
        "@com_google_absl//absl/status",
    ],
)

cc_library(
    name = "pageflags",
    srcs = ["pageflags.cc"],
    hdrs = ["pageflags.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    linkstatic = 1,
    visibility = [
        "//tcmalloc:__pkg__",
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":config",
        ":is_aligned_to",
        ":logging",
        ":page_size",
        ":range_tracker",
        ":util",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/cleanup",
        "@com_google_absl//absl/status",
        "@com_google_absl//absl/strings",
    ],
)

cc_test(
    name = "pageflags_test",
    srcs = ["pageflags_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    linkstatic = 1,
    tags = [
    ],
    deps = [
        ":allocation_guard",
        ":page_size",
        ":pageflags",
        ":range_tracker",
        ":strerror",
        ":util",
        "@com_github_google_benchmark//:benchmark",
        "@com_google_absl//absl/flags:flag",
        "@com_google_absl//absl/log",
        "@com_google_absl//absl/log:check",
        "@com_google_absl//absl/random",
        "@com_google_absl//absl/random:distributions",
        "@com_google_absl//absl/status",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/strings:str_format",
        "@com_google_absl//absl/time",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_library(
    name = "metadata_allocator",
    hdrs = ["metadata_allocator.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":config",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/base:nullability",
    ],
)

cc_library(
    name = "mock_metadata_allocator",
    testonly = 1,
    hdrs = ["mock_metadata_allocator.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":metadata_allocator",
        "@com_google_absl//absl/base:core_headers",
    ],
)

create_tcmalloc_benchmark(
    name = "mincore_benchmark",
    srcs = ["mincore_benchmark.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        ":config",
        ":logging",
        ":page_size",
        "@com_github_google_benchmark//:benchmark",
    ],
)

cc_test(
    name = "mincore_test",
    srcs = ["mincore_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    linkstatic = 1,
    deps = [
        ":is_aligned_to",
        ":mincore",
        ":page_size",
        "@com_github_google_benchmark//:benchmark",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_test(
    name = "residency_test",
    srcs = ["residency_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    linkstatic = 1,
    deps = [
        ":allocation_guard",
        ":config",
        ":is_aligned_to",
        ":page_size",
        ":range_tracker",
        ":residency",
        ":util",
        "//tcmalloc/testing:smaps",
        "@com_github_google_benchmark//:benchmark",
        "@com_google_absl//absl/log:check",
        "@com_google_absl//absl/status",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/strings:string_view",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_library(
    name = "size_class_info",
    hdrs = ["size_class_info.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":bytes",
        ":config",
        "@com_google_absl//absl/types:span",
    ],
)

cc_library(
    name = "mock_span",
    testonly = 1,
    hdrs = ["mock_span.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        ":linked_list",
    ],
)

cc_library(
    name = "cache_topology",
    srcs = ["cache_topology.cc"],
    hdrs = ["cache_topology.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":config",
        ":cpu_utils",
        ":logging",
        ":sysinfo",
        ":util",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/strings",
    ],
)

cc_test(
    name = "cache_topology_test",
    srcs = ["cache_topology_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    linkstatic = 1,
    deps = [
        ":cache_topology",
        ":sysinfo",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_library(
    name = "numa",
    srcs = ["numa.cc"],
    hdrs = ["numa.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":config",
        ":cpu_utils",
        ":environment",
        ":logging",
        ":percpu",
        ":sysinfo",
        ":util",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/functional:function_ref",
    ],
)

cc_test(
    name = "numa_test",
    srcs = ["numa_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    linkstatic = 1,
    deps = [
        ":logging",
        ":numa",
        ":percpu",
        ":sysinfo",
        "//tcmalloc:want_numa_aware",
        "//tcmalloc/testing:rseq_util",
        "@com_google_absl//absl/random",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/types:optional",
        "@com_google_absl//absl/types:span",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_library(
    name = "optimization",
    hdrs = ["optimization.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":config",
        ":logging",
        "@com_google_absl//absl/base:core_headers",
    ],
)

cc_library(
    name = "overflow",
    hdrs = ["overflow.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":config",
        "@com_google_absl//absl/base:config",
    ],
)

cc_library(
    name = "packed_ptr",
    hdrs = ["packed_ptr.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":config",
        ":logging",
    ],
)

cc_test(
    name = "packed_ptr_test",
    srcs = ["packed_ptr_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        ":packed_ptr",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_library(
    name = "page_size",
    srcs = ["page_size.cc"],
    hdrs = ["page_size.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":config",
        "@com_google_absl//absl/base",
        "@com_google_absl//absl/base:core_headers",
    ],
)

cc_library(
    name = "parameter_accessors",
    hdrs = ["parameter_accessors.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        "//tcmalloc:malloc_extension",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/base:nullability",
        "@com_google_absl//absl/time",
    ],
)

cc_library(
    name = "percpu_state",
    srcs = ["percpu_state.cc"],
    hdrs = ["percpu_state.h"],
    copts = TCMALLOC_DEFAULT_COPTS + TCMALLOC_DEFAULT_CXXOPTS,
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":allocation_guard",
        ":config",
        "@com_google_absl//absl/base",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/base:nullability",
    ],
)

cc_test(
    name = "percpu_state_test",
    srcs = ["percpu_state_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    linkstatic = 1,
    malloc = ":system_malloc",
    deps = [
        ":allocation_guard",
        ":logging",
        ":percpu_state",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/base:nullability",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_library(
    name = "percpu",
    srcs = [
        "percpu.cc",
        "percpu_rseq_asm.S",
    ],
    hdrs = ["percpu.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    # See b/299621672 for details.
    linkstatic = 1,
    textual_hdrs = [
        "percpu_rseq_aarch64.S",
        "percpu_rseq_x86_64.S",
    ],
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":config",
        ":cpu_utils",
        ":linux_syscall_support",
        ":logging",
        ":optimization",
        ":sysinfo",
        ":util",
        "//tcmalloc:experiment",
        "@com_google_absl//absl/base",
        "@com_google_absl//absl/base:core_headers",
    ],
)

create_percpu_tcmalloc_testsuite(
    name = "percpu_test",
    srcs = ["percpu_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        ":logging",
        ":percpu",
        "//tcmalloc/testing:testutil",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/log:absl_check",
        "@com_google_absl//absl/time",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_test(
    name = "percpu_early_test",
    srcs = ["percpu_early_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    linkstatic = 1,
    tags = [
    ],
    deps = [
        ":percpu",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_library(
    name = "percpu_tcmalloc",
    hdrs = ["percpu_tcmalloc.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":delay_injection",
        ":is_aligned_to",
        ":logging",
        ":mincore",
        ":optimization",
        ":percpu",
        ":prefetch",
        ":sysinfo",
        "@com_google_absl//absl/base",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/base:dynamic_annotations",
        "@com_google_absl//absl/functional:function_ref",
        "@com_google_absl//absl/numeric:bits",
    ],
)

create_percpu_tcmalloc_testsuite(
    name = "percpu_tcmalloc_test",
    srcs = ["percpu_tcmalloc_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    tags = [
        "nohwasan",
        "noubsan",
    ],
    deps = [
        ":affinity",
        ":config",
        ":cpu_utils",
        ":logging",
        ":page_size",
        ":percpu",
        ":percpu_tcmalloc",
        ":sysinfo",
        ":util",
        "//tcmalloc:malloc_extension",
        "//tcmalloc/testing:run_benchmarks",
        "//tcmalloc/testing:testutil",
        "@com_github_google_benchmark//:benchmark",
        "@com_google_absl//absl/base",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/container:fixed_array",
        "@com_google_absl//absl/container:flat_hash_set",
        "@com_google_absl//absl/functional:function_ref",
        "@com_google_absl//absl/random",
        "@com_google_absl//absl/random:seed_sequences",
        "@com_google_absl//absl/synchronization",
        "@com_google_absl//absl/time",
        "@com_google_absl//absl/types:span",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_test(
    name = "percpu_tcmalloc_fuzz",
    srcs = ["percpu_tcmalloc_fuzz.cc"],
    copts = TCMALLOC_DEFAULT_COPTS + TCMALLOC_DEFAULT_CXXOPTS,
    linkstatic = 1,
    malloc = ":system_malloc",
    tags = [
        "nohwasan",
        "noubsan",
    ],
    deps = [
        ":affinity",
        ":config",
        ":logging",
        ":percpu",
        ":percpu_tcmalloc",
        ":sysinfo",
        "//tcmalloc:malloc_extension",
        "//tcmalloc/testing:testutil",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/container:flat_hash_set",
        "@com_google_absl//absl/functional:function_ref",
        "@com_google_absl//absl/log:check",
        "@com_google_absl//absl/strings:str_format",
        "@com_google_fuzztest//fuzztest",
        "@com_google_fuzztest//fuzztest:fuzztest_gtest_main",
        "@com_google_googletest//:gtest",
    ],
)

cc_library(
    name = "prefetch",
    hdrs = ["prefetch.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [":config"],
)

cc_test(
    name = "prefetch_test",
    srcs = ["prefetch_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        ":prefetch",
        "@com_google_googletest//:gtest_main",
    ],
)

proto_library(
    name = "profile_proto",
    srcs = ["profile.proto"],
)

cc_proto_library(
    name = "profile_cc_proto",
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [":profile_proto"],
)

cc_library(
    name = "compressibility",
    srcs = ["compressibility.cc"],
    hdrs = ["compressibility.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":page_size",
        ":residency",
        ":util",
        "@com_google_absl//absl/algorithm:container",
        "@com_google_absl//absl/container:fixed_array",
        "@com_google_absl//absl/random",
        "@com_google_absl//absl/status",
        "@com_google_absl//absl/status:statusor",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/types:span",
    ],
)

cc_test(
    name = "compressibility_test",
    srcs = ["compressibility_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    tags = ["nompu64"],  # tcmalloc:google3-only
    deps = [
        ":compressibility",
        ":page_size",
        ":range_tracker",
        ":residency",
        "@com_google_absl//absl/status:status_matchers",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/types:span",
        "@com_google_googletest//:gtest_main",
        "@do_not_use_for_gloop_visibility_only//gloop/util/gtl:c_memset",
    ],
)

cc_test(
    name = "compressibility_fuzz",
    srcs = ["compressibility_fuzz.cc"],
    copts = TCMALLOC_DEFAULT_COPTS + TCMALLOC_DEFAULT_CXXOPTS,
    tags = ["nompu64"],  # tcmalloc:google3-only
    deps = [
        ":compressibility",
        ":page_size",
        ":residency",
        "@com_google_absl//absl/types:span",
        "@com_google_fuzztest//fuzztest",
        "@com_google_fuzztest//fuzztest:fuzztest_gtest_main",
        "@com_google_googletest//:gtest",
    ],
)

cc_library(
    name = "profile_builder",
    srcs = ["profile_builder.cc"],
    hdrs = ["profile_builder.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":compressibility",
        ":logging",
        ":pageflags",
        ":residency",
        "//tcmalloc:malloc_extension",
        "//tcmalloc/internal:profile_cc_proto",
        "@com_google_absl//absl/base",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/container:btree",
        "@com_google_absl//absl/container:flat_hash_map",
        "@com_google_absl//absl/hash",
        "@com_google_absl//absl/random",
        "@com_google_absl//absl/status",
        "@com_google_absl//absl/status:statusor",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/time",
        "@com_google_absl//absl/types:span",
    ],
)

cc_test(
    name = "profile_builder_fuzz",
    srcs = ["profile_builder_fuzz.cc"],
    copts = TCMALLOC_DEFAULT_COPTS + TCMALLOC_DEFAULT_CXXOPTS,
    data = glob(["testdata/profile_builder_fuzz/*"]),
    deps = [
        ":profile_builder",
        "@com_google_absl//absl/strings:string_view",
        "@com_google_fuzztest//fuzztest",
        "@com_google_fuzztest//fuzztest:fuzztest_gtest_main",
        "@com_google_googletest//:gtest",
    ],
)

cc_test(
    name = "profile_builder_test",
    srcs = ["profile_builder_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    data = [
        "testdata/b180635896.so",
        "testdata/gnu-property.so",
    ],
    deps = [
        ":environment",
        ":fake_profile",
        ":fake_residency",
        ":page_size",
        ":pageflags",
        ":profile_builder",
        ":residency",
        "//tcmalloc:malloc_extension",
        "//tcmalloc/internal:profile_cc_proto",
        "//tcmalloc/testing:testutil",
        "@com_google_absl//absl/base",
        "@com_google_absl//absl/container:flat_hash_map",
        "@com_google_absl//absl/container:flat_hash_set",
        "@com_google_absl//absl/log:check",
        "@com_google_absl//absl/status",
        "@com_google_absl//absl/status:statusor",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/time",
        "@com_google_absl//absl/types:span",
        "@com_google_googletest//:gtest_main",
        "@com_googlesource_code_re2//:re2",
        "@do_not_use_for_gloop_visibility_only//gloop/util/gtl:c_memset",
    ],
)

cc_test(
    name = "profile_builder_no_tcmalloc_test",
    srcs = ["profile_builder_no_tcmalloc_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    malloc = ":system_malloc",
    tags = [
        "noubsan",
    ],
    deps = [
        ":profile_builder",
        "//tcmalloc:malloc_extension",
        "@com_google_absl//absl/status",
        "@com_google_absl//absl/status:status_matchers",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_library(
    name = "proc_maps",
    srcs = ["proc_maps.cc"],
    hdrs = ["proc_maps.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = ["//tcmalloc:__subpackages__"],
    deps = [
        ":config",
        ":logging",
        ":util",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/functional:function_ref",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/strings:str_format",
    ],
)

cc_test(
    name = "proc_maps_fuzz",
    srcs = ["proc_maps_fuzz.cc"],
    copts = TCMALLOC_DEFAULT_COPTS + TCMALLOC_DEFAULT_CXXOPTS,
    deps = [
        ":proc_maps",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/strings:str_format",
        "@com_google_absl//absl/strings:string_view",
        "@com_google_fuzztest//fuzztest",
        "@com_google_fuzztest//fuzztest:fuzztest_gtest_main",
        "@com_google_googletest//:gtest",
    ],
)

cc_library(
    name = "range_tracker",
    hdrs = ["range_tracker.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__pkg__",
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":config",
        ":logging",
        ":optimization",
        "@com_google_absl//absl/numeric:bits",
    ],
)

create_tcmalloc_benchmark(
    name = "range_tracker_benchmark",
    srcs = ["range_tracker_benchmark.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    malloc = "//tcmalloc",
    deps = [
        ":config",
        ":range_tracker",
        "@com_github_google_benchmark//:benchmark",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/random",
        "@com_google_absl//absl/random:distributions",
    ],
)

cc_test(
    name = "range_tracker_test",
    srcs = ["range_tracker_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    linkstatic = 1,
    deps = [
        ":range_tracker",
        "@com_google_absl//absl/container:fixed_array",
        "@com_google_absl//absl/random",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_test(
    name = "range_tracker_fuzz_test",
    srcs = ["range_tracker_fuzz.cc"],
    copts = TCMALLOC_DEFAULT_COPTS + TCMALLOC_DEFAULT_CXXOPTS,
    linkstatic = 1,
    shard_count = 5,
    deps = [
        ":range_tracker",
        "@com_google_absl//absl/types:span",
        "@com_google_fuzztest//fuzztest",
        "@com_google_fuzztest//fuzztest:fuzztest_gtest_main",
        "@com_google_googletest//:gtest",
    ],
)

cc_library(
    name = "sampled_allocation",
    hdrs = ["sampled_allocation.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = ["//tcmalloc:__subpackages__"],
    deps = [
        ":logging",
        ":sampled_allocation_recorder",
    ],
)

cc_test(
    name = "sampled_allocation_test",
    srcs = ["sampled_allocation_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        ":logging",
        ":sampled_allocation",
        "@com_google_absl//absl/base",
        "@com_google_absl//absl/debugging:stacktrace",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_library(
    name = "sampled_allocation_recorder",
    hdrs = ["sampled_allocation_recorder.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = ["//tcmalloc:__subpackages__"],
    deps = [
        ":allocation_guard",
        ":config",
        ":logging",
        "@com_google_absl//absl/base",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/functional:function_ref",
    ],
)

cc_test(
    name = "sampled_allocation_recorder_test",
    srcs = ["sampled_allocation_recorder_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        ":sampled_allocation_recorder",
        "//tcmalloc/testing:thread_manager",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/synchronization",
        "@com_google_absl//absl/time",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_library(
    name = "strerror",
    srcs = ["strerror.cc"],
    hdrs = ["strerror.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":config",
        "@com_google_absl//absl/strings:string_view",
    ],
)

cc_library(
    name = "stacktrace_filter",
    hdrs = ["stacktrace_filter.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":config",
        "@com_google_absl//absl/hash",
        "@com_google_absl//absl/types:span",
    ],
)

cc_test(
    name = "stacktrace_filter_test",
    timeout = "long",
    srcs = ["stacktrace_filter_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        ":stacktrace_filter",
        "@com_google_absl//absl/container:flat_hash_set",
        "@com_google_absl//absl/types:span",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_library(
    name = "system_allocator",
    srcs = ["system_allocator.cc"],
    hdrs = ["system_allocator.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":config",
        ":environment",
        ":exponential_biased",
        ":is_aligned_to",
        ":logging",
        ":memory_tag",
        ":numa",
        ":optimization",
        ":page_size",
        ":strerror",
        ":util",
        "//tcmalloc:experiment",
        "//tcmalloc:malloc_extension",
        "@com_google_absl//absl/base",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/numeric:bits",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/strings:str_format",
        "@com_google_absl//absl/strings:string_view",
        "@com_google_absl//absl/types:span",
    ],
)

cc_test(
    name = "system_allocator_test",
    srcs = ["system_allocator_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    tags = [
        "nomsan",
        "notsan",
    ],
    deps = [
        ":allocation_guard",
        ":config",
        ":exponential_biased",
        ":logging",
        ":numa",
        ":page_size",
        ":proc_maps",
        ":system_allocator",
        "//tcmalloc/testing:run_benchmarks",
        "//tcmalloc/testing:testutil",
        "@com_github_google_benchmark//:benchmark",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/strings:str_format",
        "@com_google_absl//absl/strings:string_view",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_test(
    name = "system_allocator_locale_test",
    srcs = ["system_allocator_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    env = {"LC_ALL": "en_US.UTF-8"},
    tags = [
        "nomsan",
        "notsan",
    ],
    deps = [
        ":allocation_guard",
        ":config",
        ":exponential_biased",
        ":logging",
        ":numa",
        ":page_size",
        ":proc_maps",
        ":system_allocator",
        "//tcmalloc/testing:run_benchmarks",
        "//tcmalloc/testing:testutil",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/strings:str_format",
        "@com_google_absl//absl/strings:string_view",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_test(
    name = "system_allocator_mlockall_test",
    srcs = ["system_allocator_mlockall_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    tags = [
        "nohwasan",
        "nomsan",
        "notsan",
    ],
    deps = [
        ":memory_tag",
        ":numa",
        ":pageflags",
        ":system_allocator",
        "@com_google_absl//absl/time",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_library(
    name = "sysinfo",
    srcs = ["sysinfo.cc"],
    hdrs = ["sysinfo.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__pkg__",
        "//tcmalloc:__subpackages__",
        "@do_not_use_for_gloop_visibility_only//gloop/base:__subpackages__",
        "@do_not_use_for_gloop_visibility_only//gloop/concurrent/rcu:__subpackages__",
    ],
    deps = [
        ":config",
        ":cpu_utils",
        ":logging",
        ":util",
        "@com_google_absl//absl/base",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/functional:function_ref",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/types:span",
        "@do_not_use_for_gloop_visibility_only//gloop/util/gtl:c_memmove",
    ],
)

cc_test(
    name = "sysinfo_fuzz",
    srcs = ["sysinfo_fuzz.cc"],
    copts = TCMALLOC_DEFAULT_COPTS + TCMALLOC_DEFAULT_CXXOPTS,
    deps = [
        ":cpu_utils",
        ":sysinfo",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/strings:string_view",
        "@com_google_fuzztest//fuzztest",
        "@com_google_fuzztest//fuzztest:fuzztest_gtest_main",
        "@com_google_googletest//:gtest",
    ],
)

cc_test(
    name = "sysinfo_test",
    srcs = ["sysinfo_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        ":allocation_guard",
        ":cpu_utils",
        ":sysinfo",
        "@com_google_absl//absl/base",
        "@com_google_absl//absl/random",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/types:optional",
        "@com_google_googletest//:gtest_main",
    ],
)

# An empty rule to force libc malloc instead of TCMalloc.
cc_library(
    name = "system_malloc",
    copts = TCMALLOC_DEFAULT_COPTS,
    linkstatic = 1,
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
)

cc_library(
    name = "min_max_tracker",
    hdrs = ["min_max_tracker.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":clock",
        ":config",
        ":logging",
        ":timeseries_tracker",
        "@com_google_absl//absl/strings:string_view",
        "@com_google_absl//absl/time",
    ],
)

cc_test(
    name = "min_max_tracker_test",
    srcs = ["min_max_tracker_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        ":clock",
        ":hardware_pages",
        ":min_max_tracker",
        "@com_google_absl//absl/time",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_library(
    name = "timeseries_tracker",
    hdrs = ["timeseries_tracker.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":clock",
        ":constant_divisor",
        ":logging",
        "@com_google_absl//absl/base:core_headers",
        "@com_google_absl//absl/functional:function_ref",
        "@com_google_absl//absl/time",
    ],
)

cc_test(
    name = "timeseries_tracker_test",
    srcs = ["timeseries_tracker_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        ":clock",
        ":timeseries_tracker",
        "@com_google_absl//absl/base",
        "@com_google_absl//absl/time",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_library(
    name = "top_k_buffer",
    hdrs = ["top_k_buffer.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":config",
        ":logging",
    ],
)

cc_test(
    name = "top_k_buffer_test",
    srcs = ["top_k_buffer_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    deps = [
        ":top_k_buffer",
        "@com_google_absl//absl/random",
        "@com_google_googletest//:gtest_main",
    ],
)

cc_library(
    name = "util",
    srcs = ["util.cc"],
    hdrs = ["util.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__pkg__",
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":config",
        ":logging",
        "@com_google_absl//absl/base:nullability",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/time",
        "@com_google_absl//absl/types:span",
    ],
)

cc_library(
    name = "cpu_utils",
    hdrs = ["cpu_utils.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":config",
        "@com_google_absl//absl/base:core_headers",
    ],
)

cc_test(
    name = "memory_stats_fuzz",
    srcs = ["memory_stats_fuzz.cc"],
    copts = TCMALLOC_DEFAULT_COPTS + TCMALLOC_DEFAULT_CXXOPTS,
    deps = [
        ":memory_stats",
        ":page_size",
        "@com_google_absl//absl/strings",
        "@com_google_fuzztest//fuzztest",
        "@com_google_fuzztest//fuzztest:fuzztest_gtest_main",
        "@com_google_googletest//:gtest",
    ],
)

cc_library(
    name = "delay_injection",
    srcs = ["delay_injection.cc"],
    hdrs = ["delay_injection.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = ["//tcmalloc:__subpackages__"],
    deps = [
        "@com_google_absl//absl/base",
        "@com_google_absl//absl/base:core_headers",
    ],
)

cc_test(
    name = "util_test",
    size = "medium",
    srcs = ["util_test.cc"],
    copts = TCMALLOC_DEFAULT_COPTS,
    tags = [
    ],
    deps = [
        ":page_size",
        ":util",
        "@com_google_absl//absl/flags:flag",
        "@com_google_absl//absl/log:check",
        "@com_google_absl//absl/strings",
        "@com_google_absl//absl/time",
        "@com_google_absl//absl/types:span",
        "@com_google_googletest//:gtest",
    ],
)

cc_library(
    name = "is_aligned_to",
    hdrs = ["is_aligned_to.h"],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__pkg__",
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":config",
        ":logging",
        "@com_google_absl//absl/numeric:bits",
    ],
)

cc_library(
    name = "fake_clock",
    testonly = 1,
    srcs = [
        "fake_clock.cc",
    ],
    hdrs = [
        "fake_clock.h",
    ],
    copts = TCMALLOC_DEFAULT_COPTS,
    visibility = [
        "//tcmalloc:__subpackages__",
    ],
    deps = [
        ":clock",
        "@com_google_absl//absl/time",
    ],
)

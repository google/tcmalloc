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
//
// tcmalloc is a fast malloc implementation.  See
// https://github.com/google/tcmalloc/tree/master/docs/design.md for a high-level description of
// how this malloc works.
//
// SYNCHRONIZATION
//  1. The thread-/cpu-specific lists are accessed without acquiring any locks.
//     This is safe because each such list is only accessed by one thread/cpu at
//     a time.
//  2. We have a lock per central free-list, and hold it while manipulating
//     the central free list for a particular size.
//  3. The central page allocator is protected by "pageheap_lock".
//  4. The pagemap (which maps from page-number to descriptor),
//     can be read without holding any locks, and written while holding
//     the "pageheap_lock".
//
//     This multi-threaded access to the pagemap is safe for fairly
//     subtle reasons.  We basically assume that when an object X is
//     allocated by thread A and deallocated by thread B, there must
//     have been appropriate synchronization in the handoff of object
//     X from thread A to thread B.
//
// PAGEMAP
// -------
// Page map contains a mapping from page id to Span.
//
// If Span s occupies pages [p..q],
//      pagemap[p] == s
//      pagemap[q] == s
//      pagemap[p+1..q-1] are undefined
//      pagemap[p-1] and pagemap[q+1] are defined:
//         NULL if the corresponding page is not yet in the address space.
//         Otherwise it points to a Span.  This span may be free
//         or allocated.  If free, it is in one of pageheap's freelist.

#include "tcmalloc/tcmalloc.h"

#include <errno.h>
#include <sched.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <algorithm>
#include <cstddef>
#include <limits>
#include <map>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "absl/base/attributes.h"
#include "absl/base/casts.h"
#include "absl/base/const_init.h"
#include "absl/base/internal/spinlock.h"
#include "absl/base/optimization.h"
#include "absl/base/thread_annotations.h"
#include "absl/debugging/stacktrace.h"
#include "absl/numeric/bits.h"
#include "absl/status/status.h"
#include "absl/status/statusor.h"
#include "absl/strings/resize_and_overwrite.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/strings/string_view.h"
#include "absl/time/clock.h"
#include "absl/types/span.h"
#include "tcmalloc/alloc_at_least.h"
#include "tcmalloc/allocation_sample.h"
#include "tcmalloc/allocation_sampling.h"
#include "tcmalloc/common.h"
#include "tcmalloc/cpu_cache.h"
#include "tcmalloc/deallocation_profiler.h"
#include "tcmalloc/error_reporting.h"
#include "tcmalloc/experiment.h"
#include "tcmalloc/global_stats.h"
#include "tcmalloc/guarded_allocations.h"
#include "tcmalloc/guarded_page_allocator.h"
#include "tcmalloc/internal/allocation_guard.h"
#include "tcmalloc/internal/config.h"
#include "tcmalloc/internal/is_aligned_to.h"
#include "tcmalloc/internal/logging.h"
#include "tcmalloc/internal/memory_tag.h"
#include "tcmalloc/internal/optimization.h"
#include "tcmalloc/internal/overflow.h"
#include "tcmalloc/internal/page_allocation_status.h"
#include "tcmalloc/internal/page_size.h"
#include "tcmalloc/internal/percpu.h"
#include "tcmalloc/internal/prefetch.h"
#include "tcmalloc/internal/range_tracker.h"
#include "tcmalloc/internal/sampled_allocation.h"
#include "tcmalloc/internal/system_allocator.h"
#include "tcmalloc/internal_malloc_extension.h"
#include "tcmalloc/malloc_extension.h"
#include "tcmalloc/malloc_hook.h"
#include "tcmalloc/malloc_hook_invoke.h"
#include "tcmalloc/malloc_tracing_extension.h"
#include "tcmalloc/metadata_object_allocator.h"
#include "tcmalloc/page_allocator.h"
#include "tcmalloc/page_allocator_interface.h"
#include "tcmalloc/pagemap.h"
#include "tcmalloc/pages.h"
#include "tcmalloc/parameters.h"
#include "tcmalloc/sampler.h"
#include "tcmalloc/segv_handler.h"
#include "tcmalloc/span.h"
#include "tcmalloc/stack_trace_table.h"
#include "tcmalloc/static_vars.h"
#include "tcmalloc/stats.h"
#include "tcmalloc/tcmalloc_policy.h"
#include "tcmalloc/thread_cache.h"
#include "tcmalloc/transfer_cache.h"

#if defined(TCMALLOC_HAVE_STRUCT_MALLINFO) || \
    defined(TCMALLOC_HAVE_STRUCT_MALLINFO2)
#include <malloc.h>
#endif

#if !defined(__x86_64__) && !defined(__aarch64__) && !defined(__riscv)
#error "Unsupported architecture."
#endif

#if defined(__ANDROID__) || defined(__APPLE__) || defined(__ros__) ||   \
    defined(_WIN32) || defined(__asmjs__) || defined(__EMSCRIPTEN__) || \
    defined(__Fuchsia__) || defined(__wasi__)
#error "Unsupported platform."
#endif

#ifndef __linux__
#error "Unsupported platform."
#endif

#ifndef ABSL_IS_LITTLE_ENDIAN
#error "TCMalloc only supports little endian architectures"
#endif

#if ABSL_HAVE_CPP_ATTRIBUTE(clang::always_inline)
// Supported since Clang 15
#define TCMALLOC_ALWAYS_INLINE_CALL [[clang::always_inline]]
#else
#define TCMALLOC_ALWAYS_INLINE_CALL
#endif

// We use this before out-of-line calls to slow paths so that compiler
// does not emit long conditional jump on the fast path.
//
// Without this compiler used to emit such jump for new sampling slow path:
//
// 0000000000516300 <TCMallocInternalNew>:
//   ...
//   51631b: 64 48 29 04 25 d0 fc ff ff    subq    %rax, %fs:-0x330
//   516324: 0f 82 b6 44 00 00             jb      0x51a7e0 <sampling slow path>
//   ...
//
// With this compiler emits a short jump on for the new new sampling slow path:
//
// 00000000005164c0 <TCMallocInternalNew>:
//   ...
//   5164db: 64 48 29 04 25 d0 fc ff ff    subq    %rax, %fs:-0x330
//   5164e4: 72 6c                         jb      0x516552 <_Znwm+0x92>
//   ...
//   ...
//   ...
//   516552: e9 e9 44 00 00                jmp     0x51aa40 <sampling slow path>
//
// The corresponding llvm issue:
// https://github.com/llvm/llvm-project/issues/80107
#define SLOW_PATH_BARRIER() asm("")

GOOGLE_MALLOC_SECTION_BEGIN
namespace tcmalloc {
namespace tcmalloc_internal {

// Gets a human readable description of the current state of the malloc data
// structures. Returns the actual written size.
// [buffer, buffer+result] will contain NUL-terminated output string.
//
// REQUIRES: buffer_length > 0.
extern "C" [[maybe_unused]] int MallocExtension_Internal_GetStatsInPbtxt(
    char* buffer, int buffer_length) {
  TC_ASSERT_GT(buffer_length, 0);
  Printer printer(buffer, buffer_length);

  // Print level one stats unless lots of space is available
  if (buffer_length < 10000) {
    DumpStatsInPbtxt(printer, 1);
  } else {
    DumpStatsInPbtxt(printer, 2);
  }

  size_t required = printer.SpaceRequired();

  if (buffer_length > required) {
    PageHeapSpinLockHolder l;
    required +=
        tc_globals.system_allocator().GetRegionFactory()->GetStatsInPbtxt(
            absl::Span<char>(buffer + required, buffer_length - required));
  }

  return required;
}

static void PrintStats(int level) {
  const int kBufferSize = 64 << 10;
  char* buffer = new char[kBufferSize];
  Printer printer(buffer, kBufferSize);
  DumpStats(printer, level);
  absl::string_view stats = printer.view();
  (void)write(STDERR_FILENO, stats.data(), stats.size());
  delete[] buffer;
}

extern "C" void MallocExtension_Internal_GetStats(std::string* ret) {
  size_t shift = std::max<size_t>(22, absl::bit_width(ret->capacity()) - 1);
  // Release any existing buffer in *ret up front (and leave *ret empty if all
  // retries truncate).
  *ret = std::string();
  for (; shift < 24; shift++) {
    const size_t size = 1 << shift;
    // Double the buffer size until we succeed in writing without truncation.
    //
    // Write into a loop-scoped string rather than resizing *ret in place:
    // absl::StringResizeAndOverwrite allocates the new buffer before freeing an
    // existing one, whereas destroying `s` at the end of a failed iteration
    // frees the 4 MiB buffer before the 8 MiB retry allocates.
    std::string s;
    bool success = false;
    absl::StringResizeAndOverwrite(
        s, size - 1,
        [&](char* buffer,
            size_t buffer_size) ABSL_ATTRIBUTE_ALWAYS_INLINE -> size_t {
          size_t written_size = TCMalloc_Internal_GetStats(buffer, buffer_size);
          if (written_size < buffer_size) {
            success = true;
            return written_size;
          }
          return 0;
        });
    if (success) {
      *ret = std::move(s);
      return;
    }
  }
}

extern "C" size_t TCMalloc_Internal_GetStats(char* buffer,
                                             size_t buffer_length) {
  Printer printer(buffer, buffer_length);
  if (buffer_length < 10000) {
    DumpStats(printer, 1);
  } else {
    DumpStats(printer, 2);
  }

  printer.printf("\nLow-level allocator stats:\n");
  auto& system_allocator = tc_globals.system_allocator();
  printer.printf("Memory Release Failures: %d\n",
                 system_allocator.release_errors());

  size_t n = printer.SpaceRequired();

  size_t bytes_remaining = buffer_length > n ? buffer_length - n : 0;
  if (bytes_remaining > 0) {
    n += system_allocator.GetRegionFactory()->GetStats(
        absl::Span<char>(buffer + n, bytes_remaining));
  }

  return n;
}

extern "C" const ProfileBase* MallocExtension_Internal_SnapshotCurrent(
    ProfileType type) {
  if (Parameters::profile_sampling_interval() <= 0) {
    return nullptr;
  }
  switch (type) {
    case ProfileType::kHeap:
      return DumpHeapProfile(tc_globals).release();
    case ProfileType::kPeakHeap:
      return tc_globals.peak_heap_tracker().DumpSample().release();
    default:
      return nullptr;
  }
}

extern "C" AllocationProfilingTokenBase*
MallocExtension_Internal_StartAllocationProfiling() {
  if (Parameters::profile_sampling_interval() <= 0) {
    return nullptr;
  }
  return new AllocationSample(&tc_globals.allocation_samples, absl::Now());
}

extern "C" tcmalloc_internal::AllocationProfilingTokenBase*
MallocExtension_Internal_StartLifetimeProfiling() {
  if (Parameters::profile_sampling_interval() <= 0) {
    return nullptr;
  }
  return new deallocationz::DeallocationSample(&tc_globals.deallocation_samples,
                                               deallocationz::Mode::kLifetimes);
}

extern "C" tcmalloc_internal::AllocationProfilingTokenBase*
MallocExtension_Internal_StartEventTracing() {
  if (Parameters::profile_sampling_interval() <= 0) {
    return nullptr;
  }
  return new deallocationz::DeallocationSample(
      &tc_globals.deallocation_samples, deallocationz::Mode::kEventTrace);
}

MallocExtension::Ownership GetOwnership(const void* ptr) {
  const PageId p = PageIdContainingTagged(ptr);
  return tc_globals.pagemap().GetDescriptor(p).valid()
             ? MallocExtension::Ownership::kOwned
             : MallocExtension::Ownership::kNotOwned;
}

extern "C" bool MallocExtension_Internal_GetNumericProperty(
    const char* name_data, size_t name_size, size_t* value) {
  return GetNumericProperty(name_data, name_size, value);
}

// Make sure the two definitions are in sync.
static_assert(static_cast<int>(tcmalloc::MallocExtension::LimitKind::kSoft) ==
              PageAllocator::kSoft);
static_assert(static_cast<int>(tcmalloc::MallocExtension::LimitKind::kHard) ==
              PageAllocator::kHard);

extern "C" size_t MallocExtension_Internal_GetMemoryLimit(
    tcmalloc::MallocExtension::LimitKind limit_kind) {
  tc_globals.InitIfNecessary();
  return tc_globals.page_allocator().limit(
      static_cast<PageAllocator::LimitKind>(limit_kind));
}

extern "C" void MallocExtension_Internal_SetMemoryLimit(
    size_t limit, tcmalloc::MallocExtension::LimitKind limit_kind) {
  tc_globals.InitIfNecessary();
  if (limit_kind == tcmalloc::MallocExtension::LimitKind::kHard) {
    Parameters::set_heap_size_hard_limit(limit);
  }
  tc_globals.page_allocator().set_limit(
      limit, static_cast<PageAllocator::LimitKind>(limit_kind));
}

extern "C" void MallocExtension_Internal_MarkThreadIdle() {
  ThreadCache::BecomeIdle();
}

extern "C" AddressRegionFactory* MallocExtension_Internal_GetRegionFactory() {
  PageHeapSpinLockHolder l;
  return tc_globals.system_allocator().GetRegionFactory();
}

extern "C" void MallocExtension_Internal_SetRegionFactory(
    AddressRegionFactory* factory) {
  PageHeapSpinLockHolder l;
  tc_globals.system_allocator().SetRegionFactory(factory);
}

// ReleaseMemoryToSystem drops the page heap lock while actually calling to
// kernel to release pages. To avoid confusing ourselves with
// releaser handling, lets do separate lock just for release.
ABSL_CONST_INIT static absl::base_internal::SpinLock release_lock(
    absl::base_internal::SCHEDULE_KERNEL_ONLY);

extern "C" size_t MallocExtension_Internal_ReleaseMemoryToSystem(
    size_t num_bytes) {
  ABSL_CONST_INIT static ConstantRatePageAllocatorReleaser releaser
      ABSL_GUARDED_BY(release_lock);

  tc_globals.InitIfNecessary();
  const AllocationGuardSpinLockHolder rh(release_lock);

  return releaser.Release(num_bytes,
                          /*reason=*/PageReleaseReason::kReleaseMemoryToSystem);
}

// Returns the page-allocator allocated byte size for a large allocation, or
// `size` unchanged if rounding to pages would overflow `size_t` (leaving
// failure to the allocation itself rather than wrapping to 0).
static inline size_t LargeAllocationSize(size_t size) {
  const Length pages = std::max<Length>(BytesToLengthCeil(size), Length(1));
  if (ABSL_PREDICT_FALSE(pages > kMaxValidPages)) {
    return size;
  }
  return tc_globals.page_allocator().AllocatedPages(pages).in_bytes();
}

// nallocx slow path.
// Moved to a separate function because size_class_with_alignment is not inlined
// which would cause nallocx to become non-leaf function with stack frame and
// stack spills. ABSL_ATTRIBUTE_ALWAYS_INLINE does not work on
// size_class_with_alignment, compiler barks that it can't inline the function
// somewhere.
static ABSL_ATTRIBUTE_NOINLINE size_t nallocx_slow(size_t size, int flags) {
  tc_globals.InitIfNecessary();
  size_t align = static_cast<size_t>(1ull << (flags & 0x3f));
  const auto [is_small, size_class] =
      tc_globals.sizemap().GetSizeClass(CppPolicy().AlignAs(align), size);
  if (ABSL_PREDICT_TRUE(is_small)) {
    TC_ASSERT_NE(size_class, 0);
    return tc_globals.sizemap().class_to_size(size_class);
  } else {
    return LargeAllocationSize(size);
  }
}

// The nallocx function allocates no memory, but it performs the same size
// computation as the malloc function, and returns the real size of the
// allocation that would result from the equivalent malloc function call.
// nallocx is a malloc extension originally implemented by jemalloc:
// http://www.unix.com/man-page/freebsd/3/nallocx/
extern "C" size_t nallocx(size_t size, int flags) noexcept {
  if (ABSL_PREDICT_FALSE(!tc_globals.IsInited() || flags != 0)) {
    return nallocx_slow(size, flags);
  }
  const auto [is_small, size_class] =
      tc_globals.sizemap().GetSizeClass(CppPolicy(), size);
  if (ABSL_PREDICT_TRUE(is_small)) {
    TC_ASSERT_NE(size_class, 0);
    return tc_globals.sizemap().class_to_size(size_class);
  } else {
    return LargeAllocationSize(size);
  }
}

extern "C" MallocExtension::Ownership MallocExtension_Internal_GetOwnership(
    const void* ptr) {
  return GetOwnership(ptr);
}

extern "C" void MallocExtension_Internal_GetProperties(
    tcmalloc::MallocExtension::PropertyMap* result) {
  TCMallocStats stats;
  // Include residency stats to avoid overestimating reported memory usage from
  // returned slabs, see b/372229857#comment10.
  ExtractTCMallocStats(stats, /*report_residence*/ true);

  const uint64_t virtual_memory_used = VirtualMemoryUsed(stats);
  const uint64_t physical_memory_used = PhysicalMemoryUsed(stats);
  const uint64_t bytes_in_use_by_app = InUseByApp(stats);

  result->clear();
  // Virtual Memory Used
  (*result)["generic.virtual_memory_used"].value = virtual_memory_used;
  // Physical Memory used
  (*result)["generic.physical_memory_used"].value = physical_memory_used;
  // Bytes in use By App
  (*result)["generic.current_allocated_bytes"].value = bytes_in_use_by_app;
  (*result)["generic.bytes_in_use_by_app"].value = bytes_in_use_by_app;
  (*result)["generic.heap_size"].value = HeapSizeBytes(stats.pageheap);
  (*result)["generic.peak_memory_usage"].value =
      static_cast<uint64_t>(stats.peak_stats.backed_bytes);
  (*result)["generic.realized_fragmentation"].value = static_cast<uint64_t>(
      100. * safe_div(stats.peak_stats.backed_bytes -
                          stats.peak_stats.sampled_application_bytes,
                      stats.peak_stats.sampled_application_bytes));
  // Page Heap Free
  (*result)["tcmalloc.page_heap_free"].value = stats.pageheap.free_bytes;
  (*result)["tcmalloc.pageheap_free_bytes"].value = stats.pageheap.free_bytes;
  // Metadata Bytes
  (*result)["tcmalloc.metadata_bytes"].value = stats.metadata_bytes +
                                               stats.arena.bytes_unavailable +
                                               stats.arena.bytes_unallocated;
  (*result)["tcmalloc.metadata_arena_unavailable_bytes"].value =
      stats.arena.bytes_unavailable;
  (*result)["tcmalloc.metadata_arena_unallocated_bytes"].value =
      stats.arena.bytes_unallocated;
  // Heaps in Use
  (*result)["tcmalloc.thread_cache_count"].value = stats.tc_stats.in_use;
  // Central Cache Free List
  (*result)["tcmalloc.central_cache_free"].value = stats.central_bytes;
  // Transfer Cache Free List
  (*result)["tcmalloc.transfer_cache_free"].value = stats.transfer_bytes;
  // Per CPU Cache Free List
  (*result)["tcmalloc.cpu_free"].value = stats.per_cpu_bytes;
  (*result)["tcmalloc.sharded_transfer_cache_free"].value =
      stats.sharded_transfer_bytes;
  (*result)["tcmalloc.per_cpu_caches_active"].value =
      tc_globals.CpuCacheActive();
  // Thread Cache Free List
  (*result)["tcmalloc.current_total_thread_cache_bytes"].value =
      stats.thread_bytes;
  (*result)["tcmalloc.thread_cache_free"].value = stats.thread_bytes;
  (*result)["tcmalloc.local_bytes"].value = LocalBytes(stats);

  (*result)["tcmalloc.max_total_thread_cache_bytes"].value =
      ThreadCache::overall_thread_cache_size();

  // Page Unmapped
  (*result)["tcmalloc.pageheap_unmapped_bytes"].value =
      stats.pageheap.unmapped_bytes;
  // Arena non-resident bytes aren't on the page heap, but they are unmapped.
  (*result)["tcmalloc.page_heap_unmapped"].value =
      stats.pageheap.unmapped_bytes + stats.arena.bytes_nonresident;
  (*result)["tcmalloc.sampled_internal_fragmentation"].value =
      tc_globals.sampled_internal_fragmentation_.value();

  (*result)["tcmalloc.external_fragmentation_bytes"].value =
      ExternalBytes(stats);
  (*result)["tcmalloc.required_bytes"].value = RequiredBytes(stats);
  (*result)["tcmalloc.slack_bytes"].value = SlackBytes(stats.pageheap);

  const uint64_t hard_limit =
      tc_globals.page_allocator().limit(PageAllocator::kHard);
  const uint64_t soft_limit =
      tc_globals.page_allocator().limit(PageAllocator::kSoft);
  (*result)["tcmalloc.hard_usage_limit_bytes"].value = hard_limit;
  (*result)["tcmalloc.desired_usage_limit_bytes"].value = soft_limit;
  (*result)["tcmalloc.soft_limit_hits"].value =
      tc_globals.page_allocator().limit_hits(PageAllocator::kSoft);
  (*result)["tcmalloc.hard_limit_hits"].value =
      tc_globals.page_allocator().limit_hits(PageAllocator::kHard);

  (*result)["tcmalloc.successful_shrinks_after_soft_limit_hit"].value =
      tc_globals.page_allocator().successful_shrinks_after_limit_hit(
          PageAllocator::kSoft);
  (*result)["tcmalloc.successful_shrinks_after_hard_limit_hit"].value =
      tc_globals.page_allocator().successful_shrinks_after_limit_hit(
          PageAllocator::kHard);

  (*result)["tcmalloc.num_released_total_bytes"].value =
      stats.num_released_total.in_bytes();
  (*result)["tcmalloc.num_released_release_memory_to_system_bytes"].value =
      stats.num_released_release_memory_to_system.in_bytes();
  (*result)["tcmalloc.num_released_process_background_actions_bytes"].value =
      stats.num_released_process_background_actions.in_bytes();
  (*result)["tcmalloc.num_released_soft_limit_exceeded_bytes"].value =
      stats.num_released_soft_limit_exceeded.in_bytes();
  (*result)["tcmalloc.num_released_hard_limit_exceeded_bytes"].value =
      stats.num_released_hard_limit_exceeded.in_bytes();
  (*result)["tcmalloc.security_partitioning_active"].value =
      kSecurityPartitions > 1
          ? static_cast<int>(Parameters::heap_partitioning_mode())
          : 0;
}

extern "C" size_t MallocExtension_Internal_ReleaseCpuMemory(int cpu) {
  if (ABSL_PREDICT_FALSE(!subtle::percpu::IsFast() || cpu < 0)) {
    return 0;
  }

  size_t bytes = 0;
  if (tc_globals.CpuCacheActive()) {
    bytes = tc_globals.cpu_cache().Drain(cpu);
  }
  return bytes;
}

//-------------------------------------------------------------------
// Helpers for the exported routines below
//-------------------------------------------------------------------

struct SizeAndSampled {
  size_t size;
  CompactSizeClass size_class;
  bool sampled;
};

inline SizeAndSampled GetLargeSizeAndSampled(const void* ptr, PageMeta meta) {
  if (meta.sampled()) {
    if (tc_globals.guardedpage_allocator().PointerIsMine(ptr)) {
      return SizeAndSampled{
          tc_globals.guardedpage_allocator().GetRequestedSize(ptr), 0, true};
    }
    return SizeAndSampled{
        meta.sampled_allocation()->sampled_stack.allocated_size, 0, true};
  } else {
    return SizeAndSampled{meta.size().in_bytes(), 0, false};
  }
}

inline size_t GetLargeSize(const void* ptr, PageMeta meta) {
  return GetLargeSizeAndSampled(ptr, meta).size;
}

inline SizeAndSampled GetSizeAndSampled(const void* ptr) {
  if (ABSL_PREDICT_FALSE(ptr == nullptr)) return SizeAndSampled{0, 0, false};
  const PageId p = PageIdContainingTagged(ptr);
  const PageMeta meta = tc_globals.pagemap().GetDescriptor(p);
  if (meta.sizeclass() != 0) {
    return SizeAndSampled{tc_globals.sizemap().class_to_size(meta.sizeclass()),
                          meta.sizeclass(), false};
  } else if (ABSL_PREDICT_FALSE(meta.freed())) {
    ReportDoubleFree(tc_globals, ptr);
  } else if (ABSL_PREDICT_FALSE(!meta.valid())) {
    ReportCorruptedFree(tc_globals, ptr);
  } else {
    return GetLargeSizeAndSampled(ptr, meta);
  }
}

inline size_t GetSize(const void* ptr) { return GetSizeAndSampled(ptr).size; }

// This slow path also handles delete hooks and non-per-cpu mode.
ABSL_ATTRIBUTE_NOINLINE static void FreeWithHooksOrPerThread(
    void* ptr, std::optional<size_t> size, size_t size_class) {
  MallocHook::InvokeDeleteHook({ptr, size,
                                tc_globals.sizemap().class_to_size(size_class),
                                HookMemoryMutable::kMutable});
  if (ABSL_PREDICT_TRUE(UsePerCpuCache(tc_globals))) {
    tc_globals.cpu_cache().DeallocateSlow(ptr, size_class);
  } else if (ThreadCache* cache = ThreadCache::GetCacheIfPresent();
             ABSL_PREDICT_TRUE(cache)) {
    cache->Deallocate(ptr, size_class);
  } else {
    // This thread doesn't have thread-cache yet or already. Delete directly
    // into central cache.
    tc_globals.transfer_cache().InsertRange(size_class,
                                            absl::Span<void*>(&ptr, 1));
  }
}

// In free fast-path we handle a number of conditions (delete hooks,
// full cpu cache, uncached per-cpu slab pointer, etc) by delegating work to
// slower function that handles all of these cases. This is done so that free
// fast-path only does tail calls, which allow compiler to avoid generating
// costly prologue/epilogue for fast-path.
ABSL_ATTRIBUTE_NOINLINE static void FreeSmallSlow(void* ptr,
                                                  std::optional<size_t> size,
                                                  size_t size_class) {
  if (ABSL_PREDICT_FALSE(Static::HaveHooks()) ||
      ABSL_PREDICT_FALSE(!UsePerCpuCache(tc_globals))) {
    return FreeWithHooksOrPerThread(ptr, size, size_class);
  }
  TCMALLOC_ALWAYS_INLINE_CALL tc_globals.cpu_cache().DeallocateSlowNoHooks(
      ptr, size_class);
}

static inline ABSL_ATTRIBUTE_ALWAYS_INLINE void FreeSmall(
    void* ptr, std::optional<size_t> size, size_t size_class) {
  if (!IsColdSizeClass(size_class)) {
    TC_ASSERT(IsNormalMemory(ptr), "ptr=%p", ptr);
  } else {
    TC_ASSERT_EQ(GetMemoryTag(ptr), MemoryTag::kSampledOrCold, "ptr=%p", ptr);
  }

  // DeallocateFast may fail if:
  //  - the cpu cache is full
  //  - the cpu cache is not initialized
  //  - hooks are installed
  //  - per-thread mode is enabled
  if (ABSL_PREDICT_FALSE(
          !tc_globals.cpu_cache().DeallocateFast(ptr, size_class))) {
    FreeSmallSlow(ptr, size, size_class);
  }
}

namespace {

ABSL_ATTRIBUTE_NOINLINE sized_ptr_t do_malloc_pages(size_t size, ssize_t weight,
                                                    DynamicPolicy policy) {
  // Page allocator does not deal well with num_pages = 0.
  Length num_pages = std::max<Length>(BytesToLengthCeil(size), Length(1));

  MemoryTag tag = MemoryTag::kNormal;
  if (ColdFeatureActive() && policy.is_cold() &&
      (Parameters::heap_partitioning_mode() != HeapPartitioningMode::kFull ||
       policy.security_partition() == 0)) {
    tag = MemoryTag::kSampledOrCold;
  } else if (tc_globals.active_partitions() > 1) {
    if (kSecurityPartitions > 1 && IsNew(policy.allocation_type()) &&
        Parameters::heap_partitioning_mode() == HeapPartitioningMode::kLight) {
      tag = MemoryTag::kNormalP1;
    } else {
      tag = MultiNormalTag(policy.partition());
    }
  }
  const Length align = BytesToLengthCeil(policy.align());
  if (ABSL_PREDICT_FALSE(align > kPagesPerHugePage)) {
    return {nullptr, 0};
  }
  PageAllocatorInterface::AllocationState alloc_res =
      tc_globals.page_allocator().NewAligned(
          num_pages, align, {1, AccessDensityPrediction::kSparse}, tag);
  if (!alloc_res) return {nullptr, 0};

  TC_ASSERT_GE(alloc_res.r.n, num_pages);
  // Set capacity to the exact size for a page allocation.  This needs to be
  // revisited if we introduce gwp-asan sampling / guarded allocations to
  // do_malloc_pages().
  sized_ptr_t res{alloc_res.r.start_addr(), alloc_res.r.in_bytes()};
  TC_ASSERT(!ColdFeatureActive() ||
            tag == GetMemoryTag(alloc_res.r.start_addr()));

  if (weight > 0) {
    auto ptr =
        SampleifyAllocation(tc_globals, policy, size, weight,
                            /*size_class=*/0, alloc_res.r, alloc_res.donated);
    TC_CHECK_EQ(res.p, ptr.p);
    TC_CHECK_EQ(res.n, ptr.n);
  } else {
    tc_globals.pagemap().SetLarge(alloc_res.r.p, alloc_res.r.n,
                                  alloc_res.donated);
  }

  return res;
}

static constexpr uintptr_t kBadDeallocationHighMask =
    ~((uintptr_t{1} << kAddressBits) - 1u);
static constexpr uintptr_t kBadAlignmentMask =
    static_cast<uintptr_t>(kAlignment) - 1u;
// kNormalTagMask covers both kNormal and kNormalP1 and rejects unassigned tags.
static constexpr uintptr_t kNormalMask =
    static_cast<uintptr_t>(MemoryTag::kNormal) << kTagShift;
static constexpr uintptr_t kSampledOrColdMask =
    static_cast<uintptr_t>(MemoryTag::kSampledOrCold) << kTagShift;
static_assert((static_cast<uintptr_t>(MemoryTag::kNormal) &
               static_cast<uintptr_t>(MemoryTag::kNormalP1)) != 0);

static constexpr uintptr_t kNormalOrBadDeallocationMask =
    kBadDeallocationHighMask | kNormalTagMask | kBadAlignmentMask;

static constexpr uintptr_t kTagOrBadDeallocationMask =
    kBadDeallocationHighMask | kTagMask | kBadAlignmentMask;

// Returns true if ptr is a well-formed normal pointer with a low tag.  The
// deallocation fast paths only accept high tags, so that they stay the same on
// kernels without low tags.  The slow paths handle these pointers.
[[nodiscard]] static inline bool IsNormalWithLowTag(const void* ptr) {
  const uintptr_t uptr = absl::bit_cast<uintptr_t>(ptr);
  return HasLowTag(uptr) &&
         (WithHighTag(uptr) & kNormalOrBadDeallocationMask) == kNormalMask;
}

// Handles freeing object that doesn't have size class, i.e. which
// is either large or sampled. We explicitly prevent inlining it to
// keep it out of fast-path. This helps avoid expensive
// prologue/epilogue for fast-path freeing functions.
ABSL_ATTRIBUTE_NOINLINE static void InvokeHooksAndFreePages(
    void* ptr, std::optional<size_t> size, DynamicPolicy policy) {
  const PageId p = PageIdContaining(ptr);

  // We use GetDescriptor rather than GetExistingDescriptor here, since `ptr`
  // could be potentially corrupted and this is off the fast path.  Most of the
  // cost of the lookup comes from pointer chasing, so the well-predicted
  // branches have minimal cost anyways.
  const PageMeta meta = tc_globals.pagemap().GetDescriptor(p);
  auto& gwp_asan = tc_globals.guardedpage_allocator();
  const bool is_gwp_asan_ptr = gwp_asan.PointerIsMine(ptr);
  // We have two potential failure modes here:
  // * !meta.valid(): We are freeing a pointer to a page which we have never
  //                  allocated as part of the first page of an allocation (an
  //                  interior pointer, it's corrupted, etc.) or our data
  //                  structures are corrupt.
  // * meta.freed():  We double-freed the allocation.
  if (ABSL_PREDICT_FALSE(meta.freed())) {
    if (is_gwp_asan_ptr) {
      gwp_asan.Deallocate(ptr);
    }
    ReportDoubleFree(tc_globals, ptr);
  } else if (ABSL_PREDICT_FALSE(!meta.valid())) {
    ReportCorruptedFree(tc_globals, ptr);
  }

  if (ABSL_PREDICT_FALSE(meta.sizeclass() != 0)) {
    // Spans with a size class are never sampled, guarded, or large, so any
    // pointer into one that reaches here is corrupted.
    if (absl::bit_cast<uintptr_t>(ptr) & kBadAlignmentMask) {
      ReportCorruptedFree(tc_globals, std::max(policy.align(), kAlignment),
                          ptr);
    }
    ReportCorruptedFree(tc_globals, ptr);
  }

  // Check for alignment before invoking hooks.
  //
  // We need to do special checks for GWP-ASan guarded allocations, since we may
  // right-align them to make it easier to find small buffer overruns.  This
  // causes our internal hook invocations to overrun and fail with SIGSEGV
  // rather than a cleaner error.
  bool valid_ptr = true;
  if (ABSL_PREDICT_FALSE(is_gwp_asan_ptr)) {
    valid_ptr = gwp_asan.PointerIsCorrectlyAligned(ptr);
  } else if (ABSL_PREDICT_FALSE(ptr != p.start_addr() ||
                                meta.sizeclass() != 0)) {
    valid_ptr = false;
  }

  // HookList::Invoke checks for an empty hook list, but only after its
  // DeleteInfo argument (and the lookup behind GetLargeSize) has been
  // materialized.  Check first so the no-hook path skips both.
  if (ABSL_PREDICT_TRUE(valid_ptr) &&
      ABSL_PREDICT_FALSE(!delete_hooks_.empty())) {
    MallocHook::InvokeDeleteHook(
        {ptr, size, GetLargeSize(ptr, meta), HookMemoryMutable::kMutable});
  }

  if (ABSL_PREDICT_FALSE(meta.sizeclass() != 0)) {
    if (size.has_value()) {
      auto [minimum_size, maximum_size] =
          tc_globals.sizemap().class_to_size_range(meta.sizeclass());
      ReportMismatchedDelete(tc_globals, ptr, *size, minimum_size,
                             maximum_size);
    }
    // Single object allocations are given size class 0.
    //
    // TODO(b/478294698): Decide whether to retain this check.
    ReportCorruptedFree(tc_globals, ptr);
  }

  const Length num_pages = meta.size();
  MaybeUnsampleAllocation(tc_globals, policy, ptr, size, p, meta);

  if (ABSL_PREDICT_FALSE(is_gwp_asan_ptr)) {
    tc_globals.pagemap().SetFreed(p);
    gwp_asan.Deallocate(ptr);
  } else {
    if (ABSL_PREDICT_FALSE(ptr != p.start_addr())) {
      ReportCorruptedFree(tc_globals, static_cast<std::align_val_t>(kPageSize),
                          ptr);
    }
    tc_globals.pagemap().SetFreed(p);
    PageAllocatorInterface::AllocationState a{
        Range(p, num_pages),
        meta.donated(),
    };
#ifndef TCMALLOC_INTERNAL_LEGACY_LOCKING2
    // In huge_page_filler.h, we static_assert that PageTracker's key elements
    // for deallocation are within the first two cachelines.
    void* pt = tc_globals.pagemap().GetHugepage(p);
    // Prefetch for writing, as we will issue stores to the PageTracker
    // instance.
    if (pt) {
      PrefetchW(pt);
      PrefetchW(reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(pt) +
                                        ABSL_CACHELINE_SIZE));
    }
    const MemoryTag tag = GetMemoryTag(ptr);
#endif
    PageHeapSpinLockHolder l;
#ifdef TCMALLOC_INTERNAL_LEGACY_LOCKING2
    const MemoryTag tag = GetMemoryTag(ptr);
#endif
    tc_globals.page_allocator().Delete(
        a, tag,
        {.objects_per_span = 1, .density = AccessDensityPrediction::kSparse});
  }
  // We expect to crash in GuardedPageAllocator::Delete or in
  // ReportCorruptedFree if the pointer was invalid.  We shouldn't make it here.
  TC_ASSERT(valid_ptr);
}

template <typename Policy>
bool CorrectSize(const void* ptr, size_t size, Policy policy);

bool CorrectAlignment(void* ptr, std::align_val_t alignment);

ABSL_ATTRIBUTE_NOINLINE static void do_unsized_free_irregular(
    void* ptr, DynamicPolicy policy) {
  const uintptr_t uptr = WithHighTag(absl::bit_cast<uintptr_t>(ptr));
  // Well-formed normal pointers are handled by the caller.  Any bad bits (bad
  // high bits, misalignment, or a tag other than kSampledOrCold and
  // kSampledOrColdP1, e.g. kGuarded for GWP-ASan allocations, which may be
  // right-aligned) send the pointer to InvokeHooksAndFreePages(), which handles
  // or rejects it.  Only aligned cold-tagged pointers can belong to small cold
  // spans; sampled and large cold allocations have sizeclass 0 and go there
  // too.  The caller also leaves well-formed normal pointers with low tags to
  // this function.
  if (ABSL_PREDICT_FALSE(
          (uptr & kTagOrBadDeallocationMask & ~kSampledOrColdTagBits) != 0 &&
          !IsNormalWithLowTag(ptr))) {
    SLOW_PATH_BARRIER();
    InvokeHooksAndFreePages(ptr, std::nullopt, policy);
    return;
  }

  const size_t size_class =
      tc_globals.pagemap().sizeclass(PageIdContaining(ptr));
  if (ABSL_PREDICT_TRUE(size_class != 0)) {
    FreeSmall(ptr, std::nullopt, size_class);
  } else {
    SLOW_PATH_BARRIER();
    InvokeHooksAndFreePages(ptr, std::nullopt, policy);
  }
}

template <typename Policy>
inline ABSL_ATTRIBUTE_ALWAYS_INLINE void do_free(void* ptr, Policy policy) {
  ReentrancyGuard guard;

  // TODO(b/404341539):  Improve the bound.
  TC_ASSERT(CorrectAlignment(ptr, static_cast<std::align_val_t>(1)));

  // We need to check for nullptr to avoid a PageMap walk that will not find a
  // leaf successfully (and segfault).  We overload this check because most
  // objects will be tagged kNormal/kNormalP1, allowing us to keep most
  // deallocations on the fast path with only 1 branch.
  //
  // For more rare cases (actual bugs, non-normal, etc.), we can go to a
  // slightly slower path to handle those, in order to look for clearly
  // erroneous pointers.
  const uintptr_t uptr = absl::bit_cast<uintptr_t>(ptr);
  if (ABSL_PREDICT_FALSE((uptr & kNormalOrBadDeallocationMask) !=
                         kNormalMask)) {
    if (ABSL_PREDICT_TRUE(ptr == nullptr)) {
      return;
    }

    do_unsized_free_irregular(ptr, DynamicPolicy(policy));
    return;
  }
  TC_ASSERT_NE(ptr, nullptr);

  // ptr must be a result of a previous malloc/memalign/... call, and
  // therefore static initialization must have already occurred.
  TC_ASSERT(tc_globals.IsInited());

  size_t size_class = tc_globals.pagemap().sizeclass(PageIdContaining(ptr));
  if (ABSL_PREDICT_TRUE(size_class != 0)) {
    FreeSmall(ptr, std::nullopt, size_class);
  } else {
    SLOW_PATH_BARRIER();
    InvokeHooksAndFreePages(ptr, std::nullopt, DynamicPolicy(policy));
  }
}

// Slow path of do_free_with_size() for pointers rejected by the fast path.
// `ptr` is non-null and is one of:
//
//   Valid:
//   - Sampled allocation (any size, either partition): kSampledOrCold or
//     kSampledOrColdP1 tag, span-aligned, size class 0; must be unsampled.
//   - GWP-ASan guarded allocation: kGuarded tag, and may be right-aligned
//     (low bits set).
//   - Large cold allocation (> kMaxSize): kSampledOrCold tag, span-aligned,
//     size class 0.
//   - Normal allocation with a low tag, see HasLowTag().
//   (Small cold objects never get here.  If not page aligned, they pass
//   the address check; if page aligned, the pagemap gives a cold size class.)
//
//   Invalid:
//   - Misaligned (kBadAlignmentMask bits set) and not kGuarded.
//   - Corrupted high bits (kBadDeallocationHighMask) or an illegal tag.
//   - Wild or double-freed pointer with a kSampledOrCold, kSampledOrColdP1 or
//     kGuarded tag.
//
// Routing:
//   - kGuarded, kSampledOrCold or kSampledOrColdP1 tag:
//     InvokeHooksAndFreePages().  It validates
//     against the pagemap (null span -> corrupted, invalid span -> double
//     free, misaligned and not in a sampled span -> alignment, ptr != span
//     start -> corrupted, size mismatch -> mismatched delete).  Misaligned
//     pointers into sampled spans are reported with the allocation stack.
//   - Bad high bits: ReportCorruptedFree().
//   - size > kMaxSize: InvokeHooksAndFreePages(), which reports.
//   - Otherwise (small and misaligned): ReportCorruptedFree(kAlignment).
template <typename Policy>
ABSL_ATTRIBUTE_NOINLINE static void handle_sampled_or_illformed_ptrs(
    void* ptr, size_t size, Policy policy) {
  TC_ASSERT_NE(ptr, nullptr);
  if (IsNormalWithLowTag(ptr)) {
    // Same as fast_free_with_size(), which only works with high tags.
    TC_ASSERT(CorrectSize(ptr, size, policy));
    const auto [is_small, size_class] = tc_globals.sizemap().GetSizeClass(
        policy.AccessAsHot().InSamePartitionAs(ptr), size);
    if (ABSL_PREDICT_TRUE(is_small)) {
      return FreeSmall(ptr, size, size_class);
    }
    return InvokeHooksAndFreePages(ptr, size, DynamicPolicy(policy));
  }

  auto tag = GetMemoryTag(ptr);
  const uintptr_t uptr = WithHighTag(absl::bit_cast<uintptr_t>(ptr));
  TC_ASSERT((uptr & (kBadAlignmentMask | kBadDeallocationHighMask)) != 0 ||
            (tag != MemoryTag::kNormal && tag != MemoryTag::kNormalP1));

  if (ABSL_PREDICT_TRUE(tag == MemoryTag::kGuarded ||
                        IsSampledOrColdMemory(ptr))) {
    return InvokeHooksAndFreePages(ptr, size, DynamicPolicy(policy));
  }
  // At this point, the pointer is purely illformed: wrong alignment, corrupted
  // high bits, or illegal tags.
  if (ABSL_PREDICT_FALSE((uptr & (kBadDeallocationHighMask | kNormalTagMask)) !=
                         kNormalMask)) {
    ReportCorruptedFree(tc_globals, ptr);
  }

  TC_ASSERT(CorrectSize(ptr, size, policy));

  const auto [is_small, _] = tc_globals.sizemap().GetSizeClass(policy, size);
  if (ABSL_PREDICT_FALSE(!is_small)) {
    // We couldn't calculate the size class, which means size > kMaxSize.
    TC_ASSERT(size > kMaxSize ||
              policy.align() > std::align_val_t{alignof(std::max_align_t)});
    static_assert(kMaxSize >= kPageSize, "kMaxSize must be at least kPageSize");
    return InvokeHooksAndFreePages(ptr, size, DynamicPolicy(policy));
  }

  // >kMaxSize objects may be sampled and this is handled by
  // InvokeHooksAndFreePages.  By failing there, we can provide a richer error
  // report by consulting our sampled object information and include the
  // deallocation stack.
  //
  // If we get here, the object is small and this is the last line of defense
  // to report the error.
  TC_ASSERT_EQ((uptr & kBadAlignmentMask) != 0, true);
  return ReportCorruptedFree(tc_globals, std::max(policy.align(), kAlignment),
                             ptr);
}

template <typename Policy>
static void fast_free_with_size(void* ptr, size_t size, Policy policy);

template <typename Policy>
inline ABSL_ATTRIBUTE_ALWAYS_INLINE void do_free_with_size(void* ptr,
                                                           size_t size,
                                                           Policy policy) {
  ReentrancyGuard guard;

  TC_ASSERT(CorrectAlignment(ptr, policy.align()));

  // This is an optimized path that may be taken if the binary is compiled
  // with -fsized-delete. We attempt to discover the size class cheaply
  // without any cache misses by doing a plain computation that
  // maps from size to size-class.
  //
  // The optimized path doesn't work with non-normal objects (sampled, cold),
  // whose deletions trigger more operations and require to visit metadata.
  const uintptr_t uptr = absl::bit_cast<uintptr_t>(ptr);

  if (ABSL_PREDICT_FALSE((uptr & kNormalOrBadDeallocationMask) !=
                         kNormalMask)) {
    if (ABSL_PREDICT_FALSE(ptr == nullptr)) {
      return;
    }
    // Sampled spans share the tag with cold objects, but they are always
    // span-aligned (GWP-ASan allocations, which may be right-aligned, have
    // their own kGuarded tag).  So a kSampledOrCold pointer that is not page
    // aligned must be a cold object and can skip the pagemap lookup.  Page
    // aligned pointers still consult it: sampled spans and large cold objects
    // have size class 0 and need the slow path.
    bool is_small_cold =
        (WithHighTag(uptr) & kTagOrBadDeallocationMask) == kSampledOrColdMask &&
        ((uptr & (kPageSize - 1)) != 0 ||
         IsColdSizeClass(
             tc_globals.pagemap().sizeclass(PageIdContaining(ptr))));
    if (ABSL_PREDICT_FALSE(!is_small_cold)) {
      // Sampled, guarded, large cold, and ill-formed pointers take the
      // outlined slow path.
      SLOW_PATH_BARRIER();
      return handle_sampled_or_illformed_ptrs(ptr, size, policy);
    } else {
      // Clone the callsite here to enable constant propagation of
      // is_small_cold.
      return fast_free_with_size(ptr, size, policy.AccessAsCold());
    }
  }
  fast_free_with_size(ptr, size, policy.AccessAsHot());
}

template <typename Policy>
inline
// The slow path (e.g. handling sampled allocation) has very deep stack
// and can create out of stack issues when building in dbg mode because
// of use of -O0 (b/492232880). Force inlining of the fast path code into
// the shared caller can greatly increases the slowpath's stack usage (
// more assert related variables, and additional forced inlinings etc).
#ifdef NDEBUG
    ABSL_ATTRIBUTE_ALWAYS_INLINE
#endif
    static void fast_free_with_size(void* ptr, size_t size, Policy policy) {
  // Mismatched-size-delete error detection for sampled memory is performed in
  // the slow path above in all builds.
  TC_ASSERT(CorrectSize(ptr, size, policy));

  // At this point, since ptr's tag bit is 1, it means that it
  // cannot be nullptr either. Thus all code below may rely on ptr != nullptr.
  TC_ASSERT_NE(ptr, nullptr);

  // TODO: b/470136917 - Investigate if we can beautify (i.e., avoiding the code
  // duplication) this code without losing performance.

  // AllocHint/Partition-id  -->  Tag(SizeClass) space
  // (with Security Partition off)
  //  H/0  ────────────────╮
  //  H/1  ────────────────+───> kNormalP0
  //
  //  C/0  ────────────────╮
  //  C/1  ────────────────+───> kCold

  // AllocHint/Partition-id  -->  Tag(SizeClass) space
  // (with Security Partition on)
  // H/0 ────────────────>kNormalP0
  // H/1 ───┐
  //        │
  // C/1 ───+────────────> kNormalP1
  // C/0 ────────────────> kCold
  //
  // NUMA on (kSecurityPartition == 1):
  // H/[0|1] ────────────────+──────────────> kNormalP0 (for numa node 0)
  //                         │
  //                         └──────────────> kNormalP1 (for numa node 1)
  // C/[0|1] ───────────────────────────────> kCold

  // 'policy.is_cold()' means the ptr has kCold tag. To make the delete
  // operation correctly maps to the cold size class, partition 0 needs
  // to be used. If partition 1 used, it will be wrongly mapped to NormalP1
  // classes (see above diagrams). Additional note: partition number specified
  // at allocation time is not recorded in the tag for cold objects and
  // 'PartitionFromPointerFast' will return wrong results for them (and
  // therefore there is assertion failure if used for kCold ptrs)
  if (policy.is_cold() || PartitionFromPointerFast(ptr) == 0) {
    const auto [is_small, size_class] = tc_globals.sizemap().GetSizeClass(
        policy.template InPartition<0>(), size);
    if (ABSL_PREDICT_TRUE(is_small)) {
      FreeSmall(ptr, size, size_class);
      return;
    }
  } else {
    const auto [is_small, size_class] = tc_globals.sizemap().GetSizeClass(
        policy.template InPartition<1>(), size);
    if (ABSL_PREDICT_TRUE(is_small)) {
      FreeSmall(ptr, size, size_class);
      return;
    }
  }
  // We couldn't calculate the size class, which means size > kMaxSize.
  TC_ASSERT(size > kMaxSize ||
            policy.align() > std::align_val_t{alignof(std::max_align_t)});
  static_assert(kMaxSize >= kPageSize, "kMaxSize must be at least kPageSize");
  SLOW_PATH_BARRIER();
  return InvokeHooksAndFreePages(ptr, size, DynamicPolicy(policy));
}

// Checks that an asserted object size for <ptr> is valid.
template <typename Policy>
bool CorrectSize(const void* ptr, const size_t provided_size, Policy policy) {
  if (ptr == nullptr) return true;

  // Lookup actual size/span information for ptr.
  const PageId p = PageIdContainingTagged(ptr);
  const PageMeta meta = tc_globals.pagemap().GetDescriptor(p);
  const CompactSizeClass size_class = meta.sizeclass();
  size_t minimum_size, maximum_size;

  if (ABSL_PREDICT_TRUE(size_class != 0)) {
    std::tie(minimum_size, maximum_size) =
        tc_globals.sizemap().class_to_size_range(size_class);
  } else if (ABSL_PREDICT_FALSE(meta.freed())) {
    ReportDoubleFree(tc_globals, ptr);
  } else if (ABSL_PREDICT_FALSE(!meta.valid())) {
    ReportCorruptedFree(tc_globals, ptr);
  } else {
    if (tc_globals.guardedpage_allocator().PointerIsMine(ptr)) {
      minimum_size = maximum_size =
          tc_globals.guardedpage_allocator().GetRequestedSize(ptr);
    } else {
      maximum_size = meta.size().in_bytes();
      minimum_size = MinLargeAllocationSize(meta.size());
      if (ABSL_PREDICT_FALSE(static_cast<size_t>(policy.align()) > kPageSize) &&
          maximum_size == kPageSize) {
        // If the allocation has extreme alignment requirements, we will
        // allocate at least 1 page even if the actual size is 0.  We are
        // relying on the deallocation time-provided alignment being accurate,
        // but this can only produce false negatives (alignment too large)
        // rather than false positives.
        minimum_size = 0;
      }
    }
  }

  TC_ASSERT_LE(minimum_size, maximum_size);

  // Recompute the provided size and how it maps onto a size class.
  const hot_cold_t access_hint =
      ABSL_PREDICT_FALSE(IsColdSizeClass(size_class) || policy.is_cold())
          ? hot_cold_t{0}
          : hot_cold_t{255};
  auto [is_small, provided_size_class] = tc_globals.sizemap().GetSizeClass(
      policy.InSamePartitionAs(ptr).AccessAs(access_hint), provided_size);
  if (ABSL_PREDICT_FALSE(!is_small)) {
    provided_size_class = 0;
  }

  if (ABSL_PREDICT_TRUE(provided_size_class == size_class)) {
    if (ABSL_PREDICT_TRUE(is_small)) {
      // Size class-ful allocation successfully matched.
      TC_ASSERT_GT(size_class, 0);
      return true;
    }

    TC_ASSERT_EQ(size_class, 0);
  } else {
    ReportMismatchedDelete(tc_globals, ptr, provided_size, minimum_size,
                           maximum_size);
    return false;
  }

  if (ABSL_PREDICT_TRUE(provided_size >= minimum_size &&
                        provided_size <= maximum_size)) {
    return true;
  }

  ReportMismatchedDelete(tc_globals, ptr, provided_size, minimum_size,
                         maximum_size);
  return false;
}

// Checks that an asserted object <ptr> has <align> alignment.
//
// TODO(b/404341539): Verify that alignment is correct.
bool CorrectAlignment(void* ptr, std::align_val_t alignment) {
  size_t align = static_cast<size_t>(alignment);
  TC_ASSERT(absl::has_single_bit(align));

  if (ptr == nullptr) {
    return true;
  }

  const PageId p = PageIdContainingTagged(ptr);
  const PageMeta meta = tc_globals.pagemap().GetDescriptor(p);
  const CompactSizeClass size_class = meta.sizeclass();
  if (size_class != 0) {
    size_t size = tc_globals.sizemap().class_to_size(size_class);
    // Extract least significant bit from size, since that provides a lower
    // bound on the possible alignment.  No size class-ful size can have more
    // than a page of alignment, though.
    align = std::max(align, std::min(size & -size, kPageSize));
  } else if (tc_globals.guardedpage_allocator().PointerIsMine(ptr)) {
    // Let GWP-ASan handle alignment and double-free checks.
  } else if (ABSL_PREDICT_FALSE(meta.freed())) {
    ReportDoubleFree(tc_globals, ptr);
  } else if (ABSL_PREDICT_FALSE(!meta.valid())) {
    ReportCorruptedFree(tc_globals, ptr);
  } else {
    align = std::max(align, kPageSize);
  }

  if (ABSL_PREDICT_FALSE(!IsAlignedTo(ptr, align))) {
    ReportCorruptedFree(tc_globals, static_cast<std::align_val_t>(align), ptr);
    return false;
  }
  return true;
}

// Helpers for use by exported routines below or inside debugallocation.cc:

inline void do_malloc_stats() { PrintStats(1); }

inline int do_malloc_trim(size_t pad) {
  // We ignore pad for now and just do a best effort release of pages.
  static_cast<void>(pad);
  return MallocExtension_Internal_ReleaseMemoryToSystem(0) != 0 ? 1 : 0;
}

inline int do_mallopt(int cmd, int value) {
  return 1;  // Indicates error
}

#ifdef TCMALLOC_HAVE_STRUCT_MALLINFO
inline struct mallinfo do_mallinfo() {
  TCMallocStats stats;
  ExtractTCMallocStats(stats, false);

  // Just some of the fields are filled in.
  struct mallinfo info;
  memset(&info, 0, sizeof(info));

  // Unfortunately, the struct contains "int" field, so some of the
  // size values will be truncated.
  info.arena = static_cast<int>(stats.pageheap.system_bytes);
  info.fsmblks = static_cast<int>(stats.thread_bytes + stats.central_bytes +
                                  stats.transfer_bytes);
  info.fordblks = static_cast<int>(stats.pageheap.free_bytes +
                                   stats.pageheap.unmapped_bytes);
  info.uordblks = static_cast<int>(InUseByApp(stats));

  return info;
}
#endif  // TCMALLOC_HAVE_STRUCT_MALLINFO

#ifdef TCMALLOC_HAVE_STRUCT_MALLINFO2
inline struct mallinfo2 do_mallinfo2() {
  TCMallocStats stats;
  ExtractTCMallocStats(stats, false);

  // Just some of the fields are filled in.
  struct mallinfo2 info;
  memset(&info, 0, sizeof(info));

  info.arena = static_cast<size_t>(stats.pageheap.system_bytes);
  info.fsmblks = static_cast<size_t>(stats.thread_bytes + stats.central_bytes +
                                     stats.transfer_bytes);
  info.fordblks = static_cast<size_t>(stats.pageheap.free_bytes +
                                      stats.pageheap.unmapped_bytes);
  info.uordblks = static_cast<size_t>(InUseByApp(stats));

  return info;
}
#endif

}  // namespace
}  // namespace tcmalloc_internal
}  // namespace tcmalloc

using tcmalloc::TokenId;
using tcmalloc::tcmalloc_internal::CppArrayPolicy;
using tcmalloc::tcmalloc_internal::CppPolicy;
#ifdef TCMALLOC_HAVE_STRUCT_MALLINFO
using tcmalloc::tcmalloc_internal::do_mallinfo;
#endif
#ifdef TCMALLOC_HAVE_STRUCT_MALLINFO2
using tcmalloc::tcmalloc_internal::do_mallinfo2;
#endif
using tcmalloc::tcmalloc_internal::do_malloc_stats;
using tcmalloc::tcmalloc_internal::do_malloc_trim;
using tcmalloc::tcmalloc_internal::do_mallopt;
using tcmalloc::tcmalloc_internal::GetThreadSampler;
using tcmalloc::tcmalloc_internal::kBadDeallocationHighMask;
using tcmalloc::tcmalloc_internal::MallocPolicy;
using tcmalloc::tcmalloc_internal::ReportCorruptedFree;
using tcmalloc::tcmalloc_internal::tc_globals;
using tcmalloc::tcmalloc_internal::UsePerCpuCache;

namespace tcmalloc {
namespace tcmalloc_internal {

ABSL_ATTRIBUTE_NOINLINE static sized_ptr_t
alloc_small_sampled_hooks_or_perthread(size_t size, size_t size_class,
                                       DynamicPolicy policy, ssize_t weight) {
  if (ABSL_PREDICT_FALSE(size_class == 0)) {
    // This happens on the first call then the size class table is not inited.
    TC_ASSERT(tc_globals.IsInited());
    auto ret = tc_globals.sizemap().GetSizeClass(policy, size);
    size_class = ret.size_class;
    TC_CHECK(ret.is_small);
  }
  __sized_ptr_t ptr;
  if (ABSL_PREDICT_FALSE(weight > 0)) {
    ptr = SampleifyAllocation(tc_globals, policy, size, weight, size_class,
                              Range(), /*donated=*/false);
  } else {
    if (ABSL_PREDICT_TRUE(UsePerCpuCache(tc_globals))) {
      ptr.p = tc_globals.cpu_cache().AllocateSlow(size_class, size);
    } else {
      ptr.p = ThreadCache::GetCache()->Allocate(size_class);
    }
    ptr.n = tc_globals.sizemap().class_to_size(size_class);
  }
  if (ABSL_PREDICT_FALSE(ptr.p == nullptr)) {
    return {nullptr, 0};
  }
  if (policy.invoke_hooks()) {
    // Size returning tcmallocs call NewHooks with capacity as requested_size.
    // The callee of the hook has no other way of knowing that writes to [size,
    // ptr.n) are valid.
    MallocHook::InvokeNewHook({ptr.p, policy.size_returning() ? ptr.n : size,
                               ptr.n, HookMemoryMutable::kMutable});
  }
  return ptr;
}

// Slow path implementation.
// This function is used by `fast_alloc` if the allocation requires page sized
// allocations or some complex logic is required such as initialization,
// invoking new/delete hooks, sampling, etc.
//
// TODO(b/130771275):  This function is marked as static, rather than appearing
// in the anonymous namespace, to workaround incomplete heapz filtering.
template <typename Policy>
ABSL_ATTRIBUTE_NOINLINE static
    typename Policy::pointer_type slow_alloc_small(size_t size,
                                                   uint32_t size_class,
                                                   Policy policy) {
  ssize_t weight = GetThreadSampler().RecordedAllocationFast(size);
  if (ABSL_PREDICT_FALSE(weight != 0) ||
      ABSL_PREDICT_FALSE(tcmalloc::tcmalloc_internal::Static::HaveHooks()) ||
      ABSL_PREDICT_FALSE(!UsePerCpuCache(tc_globals))) {
    __sized_ptr_t res = alloc_small_sampled_hooks_or_perthread(
        size, size_class, DynamicPolicy(policy), weight);
    if (ABSL_PREDICT_FALSE(res.p == nullptr)) return policy.handle_oom(size);
    return Policy::as_pointer(res.p, res.n);
  }

  void* res;
  TCMALLOC_ALWAYS_INLINE_CALL res =
      tc_globals.cpu_cache().AllocateSlowNoHooks(size_class, size);
  if (ABSL_PREDICT_FALSE(res == nullptr)) return policy.handle_oom(size);
  return Policy::to_pointer(res, size_class);
}

template <typename Policy>
ABSL_ATTRIBUTE_NOINLINE static typename Policy::pointer_type slow_alloc_large(
    size_t size, Policy policy) {
  ssize_t weight = GetThreadSampler().RecordAllocation(size);
  __sized_ptr_t res = do_malloc_pages(size, weight, DynamicPolicy(policy));
  if (ABSL_PREDICT_FALSE(res.p == nullptr)) return policy.handle_oom(size);

  if (Policy::invoke_hooks()) {
    // Size returning tcmallocs call NewHooks with capacity as requested_size.
    // The callee of the hook has no other way of knowing that writes to [size,
    // ptr.n) are valid.
    MallocHook::InvokeNewHook({res.p, Policy::size_returning() ? res.n : size,
                               res.n, HookMemoryMutable::kMutable});
  }
  return Policy::as_pointer(res.p, res.n);
}

template <typename Policy, typename Pointer = typename Policy::pointer_type>
static inline Pointer ABSL_ATTRIBUTE_ALWAYS_INLINE fast_alloc(size_t size,
                                                              Policy policy) {
  ReentrancyGuard guard;

  // If size is larger than kMaxSize, it's not fast-path anymore. In
  // such case, GetSizeClass will return false, and we'll delegate to the slow
  // path. If malloc is not yet initialized, we may end up with size_class == 0
  // (regardless of size), but in this case should also delegate to the slow
  // path by the fast path check further down.
  const auto [is_small, size_class] =
      tc_globals.sizemap().GetSizeClass(policy, size);
  if (ABSL_PREDICT_FALSE(!is_small)) {
    SLOW_PATH_BARRIER();
#if defined(NDEBUG) && !defined(TCMALLOC_INTERNAL_WITH_ASSERTIONS)
    TCMALLOC_MUSTTAIL
#endif
    return slow_alloc_large(size, policy);
  }

  // TryRecordAllocationFast() returns true if no extra logic is required, e.g.:
  // - this allocation does not need to be sampled
  // - no new/delete hooks need to be invoked
  // - no need to initialize thread globals, data or caches.
  // The method updates 'bytes until next sample' thread sampler counters.
  if (ABSL_PREDICT_FALSE(!GetThreadSampler().TryRecordAllocationFast(size))) {
    SLOW_PATH_BARRIER();
    return slow_alloc_small(size, size_class, policy);
  }

  // Fast path implementation for allocating small size memory.
  // This code should only be reached if all of the below conditions are met:
  // - the size does not exceed the maximum size (size class > 0)
  // - cpu / thread cache data has been initialized.
  // - the allocation is not subject to sampling / gwp-asan.
  // - no new/delete hook is installed and required to be called.
  void* ret = tc_globals.cpu_cache().AllocateFast(size_class, size);
  if (ABSL_PREDICT_FALSE(ret == nullptr)) {
    SLOW_PATH_BARRIER();
    return slow_alloc_small(size, size_class, policy);
  }

  TC_ASSERT_NE(ret, nullptr);
  return Policy::to_pointer(ret, size_class);
}

}  // namespace tcmalloc_internal
}  // namespace tcmalloc

extern "C" void MallocHook_HooksChanged() {
  // A hook has been added, so we need to move off of the fast path.
  tc_globals.cpu_cache().MaybeForceSlowPath();
}

using tcmalloc::tcmalloc_internal::GetOwnership;
using tcmalloc::tcmalloc_internal::GetSize;

extern "C" size_t TCMalloc_Internal_GetAllocatedSize(const void* ptr) {
  TC_ASSERT(!ptr || GetOwnership(ptr) !=
                        tcmalloc::MallocExtension::Ownership::kNotOwned);
  return GetSize(ptr);
}

extern "C" size_t TCMalloc_Internal_GetEstimatedAllocatedSize(size_t size) {
  if (ABSL_PREDICT_FALSE(!tc_globals.IsInited())) {
    return tcmalloc::tcmalloc_internal::nallocx_slow(size, 0);
  }
  const auto [is_small, size_class] =
      tc_globals.sizemap().GetSizeClass(CppPolicy(), size);
  if (ABSL_PREDICT_TRUE(is_small)) {
    TC_ASSERT_NE(size_class, 0);
    return tc_globals.sizemap().class_to_size(size_class);
  } else {
    return tcmalloc::tcmalloc_internal::LargeAllocationSize(size);
  }
}

extern "C" void TCMalloc_Internal_MarkThreadBusy() {
  tc_globals.InitIfNecessary();

  if (UsePerCpuCache(tc_globals)) {
    return;
  }

  // Force creation of the cache.
  (void)tcmalloc::tcmalloc_internal::ThreadCache::GetCache();
}

extern "C" bool TCMalloc_Internal_GetPageAllocationStatus(
    const void* ptr,
    tcmalloc::tcmalloc_internal::PageAllocationStatus* absl_nonnull status) {
  if (ptr == nullptr || status == nullptr) {
    return false;
  }
  if (ABSL_PREDICT_FALSE(!tc_globals.IsInited())) {
    return false;
  }
  tcmalloc::tcmalloc_internal::HugePage hp =
      tcmalloc::tcmalloc_internal::HugePageContaining(ptr);
  if (hp.start_addr() != ptr) {
    return false;
  }
  if (!tc_globals.pagemap().HasLeaf(hp.first_page())) {
    return false;
  }
  std::optional<tcmalloc::tcmalloc_internal::HugePageAllocationStatus>
      hp_status;
  if (tcmalloc::tcmalloc_internal::PageBitmap pages;
      tc_globals.guardedpage_allocator().GetPageAllocationStatus(hp, pages)) {
    hp_status = tcmalloc::tcmalloc_internal::HugePageAllocationStatus{
        .allocated = pages,
        .suballocator = tcmalloc::tcmalloc_internal::PageSuballocator::kGuarded,
    };
  } else {
    auto tag = tcmalloc::tcmalloc_internal::GetMemoryTag(ptr);
    tcmalloc::tcmalloc_internal::PageHeapSpinLockHolder l;
    hp_status = tc_globals.page_allocator().GetPageAllocationStatus(hp, tag);
  }
  if (!hp_status.has_value()) {
    return false;
  }
  // Scale from TCMalloc pages to 4K pages.
  status->allocated = tcmalloc::tcmalloc_internal::Scale<512>(
      hp_status->allocated,
      tcmalloc::tcmalloc_internal::kPagesPerHugePage.raw_num(),
      tcmalloc::tcmalloc_internal::ReductionOp::kAny);
  status->suballocator = hp_status->suballocator;
  return true;
}

#ifndef TCMALLOC_INTERNAL_METHODS_ONLY
extern "C" size_t MallocExtension_Internal_GetAllocatedSize(const void* ptr) {
  return TCMalloc_Internal_GetAllocatedSize(ptr);
}

extern "C" size_t MallocExtension_Internal_GetEstimatedAllocatedSize(
    size_t size) {
  return TCMalloc_Internal_GetEstimatedAllocatedSize(size);
}

extern "C" void MallocExtension_Internal_MarkThreadBusy() {
  TCMalloc_Internal_MarkThreadBusy();
}
#endif  // !TCMALLOC_INTERNAL_METHODS_ONLY

absl::StatusOr<tcmalloc::malloc_tracing_extension::AllocatedAddressRanges>
MallocTracingExtension_Internal_GetAllocatedAddressRanges() {
  tcmalloc::malloc_tracing_extension::AllocatedAddressRanges
      allocated_address_ranges;
  constexpr float kAllocatedSpansSizeReserveFactor = 1.2;
  constexpr int kMaxAttempts = 10;
  int estimated_span_count =
      tc_globals.span_allocator().stats().total +
      tc_globals.sampledallocation_allocator().stats().total;
  for (int i = 0; i < kMaxAttempts; i++) {
    // We need to avoid allocation events during GetAllocatedSpans, as that may
    // cause a deadlock on pageheap_lock. To this end, we ensure that the result
    // vector already has a capacity greater than the current total span count.
    allocated_address_ranges.spans.reserve(estimated_span_count *
                                           kAllocatedSpansSizeReserveFactor);
    int actual_span_count =
        tc_globals.pagemap().GetAllocatedSpans(allocated_address_ranges.spans);
    if (allocated_address_ranges.spans.size() == actual_span_count) {
      return allocated_address_ranges;
    }
    estimated_span_count = actual_span_count;
    allocated_address_ranges.spans.clear();
  }
  return absl::InternalError(
      "Could not fetch all Spans due to insufficient reserved capacity in the "
      "output vector.");
}

tcmalloc::tcmalloc_internal::MadvisePreference TCMalloc_Internal_GetMadvise() {
  return tc_globals.system_allocator().madvise_preference();
}

void TCMalloc_Internal_SetMadvise(
    tcmalloc::tcmalloc_internal::MadvisePreference v) {
  tc_globals.system_allocator().set_madvise_preference(v);
}

//-------------------------------------------------------------------
// Exported routines
//-------------------------------------------------------------------

using tcmalloc::tcmalloc_internal::AddOverflow;
using tcmalloc::tcmalloc_internal::CorrectAlignment;
using tcmalloc::tcmalloc_internal::CorrectSize;
using tcmalloc::tcmalloc_internal::do_free;
using tcmalloc::tcmalloc_internal::do_free_with_size;
using tcmalloc::tcmalloc_internal::GetPageSize;
using tcmalloc::tcmalloc_internal::GetSizeAndSampled;
using tcmalloc::tcmalloc_internal::kMaxSize;
using tcmalloc::tcmalloc_internal::MultiplyOverflow;

// depends on TCMALLOC_HAVE_STRUCT_MALLINFO, so needs to come after that.
#ifndef TCMALLOC_INTERNAL_METHODS_ONLY
#include "tcmalloc/libc_override.h"
#else
#define TCMALLOC_ALIAS(tc_fn) \
  __attribute__((alias(#tc_fn), visibility("default")))
#endif  //  !TCMALLOC_INTERNAL_METHODS_ONLY

#define TCMALLOC_INTERNAL_CACHELINE_ALIGNED \
  ABSL_ATTRIBUTE_FUNC_ALIGN(ABSL_CACHELINE_SIZE)

extern "C" TCMALLOC_INTERNAL_CACHELINE_ALIGNED void* TCMallocInternalMalloc(
    size_t size) noexcept {
  return fast_alloc(size, MallocPolicy());
}

extern "C" TCMALLOC_INTERNAL_CACHELINE_ALIGNED void* TCMallocInternalNew(
    size_t size) {
  return fast_alloc(size, CppPolicy());
}

extern "C" TCMALLOC_INTERNAL_CACHELINE_ALIGNED void* TCMallocInternalNewNothrow(
    size_t size, const std::nothrow_t&) noexcept {
  return fast_alloc(size, CppPolicy().Nothrow());
}

extern "C" TCMALLOC_INTERNAL_CACHELINE_ALIGNED __sized_ptr_t
TCMallocInternalSizeReturningNew(size_t size) {
  return fast_alloc(size, CppPolicy().SizeReturning());
}

extern "C" TCMALLOC_INTERNAL_CACHELINE_ALIGNED __sized_ptr_t
TCMallocInternalSizeReturningNewAligned(size_t size,
                                        std::align_val_t alignment) {
  return fast_alloc(size, CppPolicy().AlignAs(alignment).SizeReturning());
}

#ifndef TCMALLOC_INTERNAL_METHODS_ONLY
// Below we provide 'strong' implementations for size returning operator new
// operations. This is an early implementation of P0901. In the future:
// - libc++ implements a customized `__allocate_at_least()` which calls
//   `__size_returning_new(...)`
// - libc++ provides a weak default `__size_returning_new(...)` which is
//   implemented in terms of `{::operator new(...), n}`
// - tcmalloc provides strong implementations of `__size_returning_new`

extern "C" ABSL_ATTRIBUTE_SECTION(google_malloc)
    TCMALLOC_INTERNAL_CACHELINE_ALIGNED __sized_ptr_t
    __size_returning_new(size_t size)
        TCMALLOC_ALIAS(TCMallocInternalSizeReturningNew);

extern "C" ABSL_ATTRIBUTE_SECTION(google_malloc)
    TCMALLOC_INTERNAL_CACHELINE_ALIGNED __sized_ptr_t
    __size_returning_new_aligned(size_t size, std::align_val_t alignment)
        TCMALLOC_ALIAS(TCMallocInternalSizeReturningNewAligned);

extern "C" ABSL_ATTRIBUTE_SECTION(google_malloc)
    TCMALLOC_INTERNAL_CACHELINE_ALIGNED ABSL_ATTRIBUTE_HOT __sized_ptr_t
    __size_returning_new_hot_cold(size_t size, __hot_cold_t hot_cold) {
  return fast_alloc(size, CppPolicy().AccessAs(hot_cold).SizeReturning());
}

extern "C" ABSL_ATTRIBUTE_SECTION(google_malloc)
    TCMALLOC_INTERNAL_CACHELINE_ALIGNED ABSL_ATTRIBUTE_HOT __sized_ptr_t
    __size_returning_new_aligned_hot_cold(size_t size,
                                          std::align_val_t alignment,
                                          __hot_cold_t hot_cold) {
  return fast_alloc(
      size, CppPolicy().AlignAs(alignment).AccessAs(hot_cold).SizeReturning());
}
#endif  // !TCMALLOC_INTERNAL_METHODS_ONLY

extern "C" TCMALLOC_INTERNAL_CACHELINE_ALIGNED void* TCMallocInternalMemalign(
    size_t align, size_t size) noexcept {
  return fast_alloc(size, MallocPolicy().AlignAs(align));
}

extern "C" TCMALLOC_INTERNAL_CACHELINE_ALIGNED void* TCMallocInternalNewAligned(
    size_t size, std::align_val_t alignment) {
  return fast_alloc(size, CppPolicy().AlignAs(alignment));
}

extern "C" TCMALLOC_INTERNAL_CACHELINE_ALIGNED void*
TCMallocInternalNewAlignedNothrow(size_t size, std::align_val_t alignment,
                                  const std::nothrow_t&) noexcept {
  return fast_alloc(size, CppPolicy().Nothrow().AlignAs(alignment));
}

extern "C" TCMALLOC_INTERNAL_CACHELINE_ALIGNED ABSL_ATTRIBUTE_HOT void*
TCMallocInternalNewHotCold(size_t size, tcmalloc::hot_cold_t hot_cold) {
  return fast_alloc(size, CppPolicy().AccessAs(hot_cold));
}

extern "C" TCMALLOC_INTERNAL_CACHELINE_ALIGNED ABSL_ATTRIBUTE_HOT void*
TCMallocInternalNewAlignedHotCold(size_t size, std::align_val_t alignment,
                                  tcmalloc::hot_cold_t hot_cold) {
  return fast_alloc(size, CppPolicy().AlignAs(alignment).AccessAs(hot_cold));
}

extern "C" TCMALLOC_INTERNAL_CACHELINE_ALIGNED ABSL_ATTRIBUTE_HOT void*
TCMallocInternalNewHotColdNothrow(size_t size, const std::nothrow_t&,
                                  tcmalloc::hot_cold_t hot_cold) noexcept {
  return fast_alloc(size, CppPolicy().Nothrow().AccessAs(hot_cold));
}

extern "C" TCMALLOC_INTERNAL_CACHELINE_ALIGNED ABSL_ATTRIBUTE_HOT void*
TCMallocInternalNewAlignedHotColdNothrow(
    size_t size, std::align_val_t alignment, const std::nothrow_t&,
    tcmalloc::hot_cold_t hot_cold) noexcept {
  return fast_alloc(
      size, CppPolicy().AlignAs(alignment).Nothrow().AccessAs(hot_cold));
}

extern "C" TCMALLOC_INTERNAL_CACHELINE_ALIGNED void* TCMallocInternalCalloc(
    size_t n, size_t elem_size) noexcept {
  size_t size;
  if (ABSL_PREDICT_FALSE(MultiplyOverflow(n, elem_size, &size))) {
    return MallocPolicy::handle_oom(std::numeric_limits<size_t>::max());
  }
  void* result = fast_alloc(size, MallocPolicy());
  if (ABSL_PREDICT_TRUE(result != nullptr)) {
    memset(result, 0, size);
  }
  return result;
}

static inline ABSL_ATTRIBUTE_ALWAYS_INLINE void* do_realloc(void* old_ptr,
                                                            size_t new_size,
                                                            TokenId token_id) {
  // ptr must be a result of a previous malloc/memalign/... call, and
  // therefore static initialization must have already occurred.
  TC_ASSERT(tc_globals.IsInited());
  // Get the size of the old entry
  const auto [old_size, old_size_class, was_sampled] =
      GetSizeAndSampled(old_ptr);

  // Sampled allocations are reallocated and copied even if not strictly
  // necessary. This is problematic for very large allocations, since some old
  // programs rely on realloc to be very efficient (e.g. call realloc to the
  // same size repeatedly assuming it will do nothing). Very large allocations
  // are both all sampled and expensive to allocate and copy, so don't
  // reallocate them if not necessary. The use of kMaxSize here as a notion of
  // "very large" is somewhat arbitrary.
  const bool will_sample =
      new_size <= kMaxSize && GetThreadSampler().WillRecordAllocation(new_size);

  // We could avoid doing this calculation in some scenarios by using if
  // statements to check old_size with new_size, but we chose to unconditionally
  // calculate the actual size for readability purposes.
  bool changes_correct_size;
  {
    const auto [is_small, new_size_class] = tc_globals.sizemap().GetSizeClass(
        MallocPolicy().InSamePartitionAs(old_ptr), new_size);
    if (is_small) {
      changes_correct_size = new_size_class != old_size_class;
    } else {
      size_t actual_new_size =
          tcmalloc::tcmalloc_internal::LargeAllocationSize(new_size);
      changes_correct_size = old_size_class != 0 || actual_new_size != old_size;
    }
  }

  if (changes_correct_size || was_sampled || will_sample ||
      tc_globals.guardedpage_allocator().PointerIsMine(old_ptr)) {
    // Need to reallocate.
    void* new_ptr = fast_alloc(
        new_size,
        MallocPolicy().InPartitionWithToken(
            tcmalloc::tcmalloc_internal::PartitionFromPointer(old_ptr),
            token_id));
    if (new_ptr == nullptr) {
      return nullptr;
    }
    memcpy(new_ptr, old_ptr, ((old_size < new_size) ? old_size : new_size));
    // We could use a variant of do_free() that leverages the fact
    // that we already know the sizeclass of old_ptr.  The benefit
    // would be small, so don't bother.
    do_free(old_ptr, MallocPolicy());
    return new_ptr;
  } else {
    // We guard here since callers to
    // `TCMallocInternalRealloc`/`TCMallocInternalReallocArray` and the above
    // conditional will check for reentrancy inside of `fast_alloc` and
    // `do_free`.
    tcmalloc::tcmalloc_internal::ReentrancyGuard guard;

    // We still need to call hooks to report the updated size:
    tcmalloc::MallocHook::InvokeDeleteHook(
        {const_cast<void*>(old_ptr), std::nullopt, old_size,
         tcmalloc::HookMemoryMutable::kImmutable});
    tcmalloc::MallocHook::InvokeNewHook(
        {const_cast<void*>(old_ptr), new_size, old_size,
         tcmalloc::HookMemoryMutable::kImmutable});
    // Assert that free_sized will work correctly.
    TC_ASSERT(CorrectSize(old_ptr, new_size, MallocPolicy()));
    return old_ptr;
  }
}

extern "C" TCMALLOC_INTERNAL_CACHELINE_ALIGNED void* TCMallocInternalRealloc(
    void* ptr, size_t size) noexcept {
  if (ABSL_PREDICT_FALSE(ptr == nullptr)) {
    return fast_alloc(size, MallocPolicy());
  }
  const uintptr_t uptr = absl::bit_cast<uintptr_t>(ptr);
  if (ABSL_PREDICT_FALSE(uptr & kBadDeallocationHighMask)) {
    ReportCorruptedFree(tc_globals, ptr);
  }
  if (ABSL_PREDICT_FALSE(size == 0)) {
    do_free(ptr, MallocPolicy());
    return nullptr;
  }
  return do_realloc(ptr, size, TokenId::kNoAllocToken);
}

extern "C" TCMALLOC_INTERNAL_CACHELINE_ALIGNED void*
TCMallocInternalReallocArray(void* ptr, size_t n, size_t elem_size) noexcept {
  size_t size;
  if (ABSL_PREDICT_FALSE(MultiplyOverflow(n, elem_size, &size))) {
    return MallocPolicy::handle_oom(std::numeric_limits<size_t>::max());
  }
  if (ABSL_PREDICT_FALSE(ptr == nullptr)) {
    return fast_alloc(size, MallocPolicy());
  }
  if (ABSL_PREDICT_FALSE(size == 0)) {
    do_free(ptr, MallocPolicy());
    return nullptr;
  }
  return do_realloc(ptr, size, TokenId::kNoAllocToken);
}

#ifndef TCMALLOC_INTERNAL_METHODS_ONLY
extern "C" ABSL_ATTRIBUTE_SECTION(google_malloc)
    TCMALLOC_INTERNAL_CACHELINE_ALIGNED __sized_ptr_t
    tcmalloc_size_returning_operator_new_nothrow(size_t size) noexcept {
  return fast_alloc(size, CppPolicy().Nothrow().SizeReturning());
}

extern "C" ABSL_ATTRIBUTE_SECTION(google_malloc)
    TCMALLOC_INTERNAL_CACHELINE_ALIGNED __sized_ptr_t
    tcmalloc_size_returning_operator_new_aligned_nothrow(
        size_t size, std::align_val_t alignment) noexcept {
  return fast_alloc(size,
                    CppPolicy().AlignAs(alignment).Nothrow().SizeReturning());
}

extern "C" ABSL_ATTRIBUTE_SECTION(google_malloc)
    TCMALLOC_INTERNAL_CACHELINE_ALIGNED ABSL_ATTRIBUTE_HOT __sized_ptr_t
    tcmalloc_size_returning_operator_new_hot_cold_nothrow(
        size_t size, __hot_cold_t hot_cold) noexcept {
  return fast_alloc(size,
                    CppPolicy().AccessAs(hot_cold).Nothrow().SizeReturning());
}

extern "C" ABSL_ATTRIBUTE_SECTION(google_malloc)
    TCMALLOC_INTERNAL_CACHELINE_ALIGNED ABSL_ATTRIBUTE_HOT __sized_ptr_t
    tcmalloc_size_returning_operator_new_aligned_hot_cold_nothrow(
        size_t size, std::align_val_t alignment,
        __hot_cold_t hot_cold) noexcept {
  return fast_alloc(size, CppPolicy()
                              .AlignAs(alignment)
                              .AccessAs(hot_cold)
                              .Nothrow()
                              .SizeReturning());
}
#endif  // !TCMALLOC_INTERNAL_METHODS_ONLY

extern "C" TCMALLOC_INTERNAL_CACHELINE_ALIGNED void TCMallocInternalFree(
    void* ptr) noexcept {
  do_free(ptr, MallocPolicy());
}

extern "C" TCMALLOC_INTERNAL_CACHELINE_ALIGNED void TCMallocInternalFreeSized(
    void* ptr, size_t size) noexcept {
  do_free_with_size(ptr, size, MallocPolicy());
}

extern "C" TCMALLOC_INTERNAL_CACHELINE_ALIGNED void
TCMallocInternalFreeAlignedSized(void* ptr, size_t align,
                                 size_t size) noexcept {
  do_free_with_size(ptr, size, MallocPolicy().AlignAs(align));
}

extern "C" void TCMallocInternalCfree(void* ptr) noexcept
    TCMALLOC_ALIAS(TCMallocInternalFree);

extern "C" TCMALLOC_INTERNAL_CACHELINE_ALIGNED void TCMallocInternalSdallocx(
    void* ptr, size_t size, int flags) noexcept {
  if (ABSL_PREDICT_FALSE(flags != 0)) {
    TC_ASSERT_EQ(flags & ~0x3f, 0);
    size_t alignment = static_cast<size_t>(1ull << (flags & 0x3f));

    return do_free_with_size(ptr, size, MallocPolicy().AlignAs(alignment));
  } else {
    return do_free_with_size(ptr, size, MallocPolicy());
  }
}

extern "C" void TCMallocInternalDelete(void* p) noexcept {
  return do_free(p, CppPolicy());
}

extern "C" void TCMallocInternalDeleteAligned(
    void* p, std::align_val_t alignment) noexcept {
  // Note: The aligned delete/delete[] implementations differ slightly from
  // their respective aliased implementations to take advantage of checking the
  // passed-in alignment.
  TC_ASSERT(CorrectAlignment(p, alignment));
  return do_free(p, CppPolicy().AlignAs(alignment));
}

extern "C" TCMALLOC_INTERNAL_CACHELINE_ALIGNED void TCMallocInternalDeleteSized(
    void* p, size_t size) noexcept {
  do_free_with_size(p, size, CppPolicy());
}

extern "C" TCMALLOC_INTERNAL_CACHELINE_ALIGNED void
TCMallocInternalDeleteSizedAligned(void* p, size_t t,
                                   std::align_val_t alignment) noexcept {
  return do_free_with_size(p, t, CppPolicy().AlignAs(alignment));
}

extern "C" void TCMallocInternalDeleteArraySized(void* p, size_t size) noexcept
    TCMALLOC_ALIAS(TCMallocInternalDeleteSized);

extern "C" void TCMallocInternalDeleteArraySizedAligned(
    void* p, size_t t, std::align_val_t alignment) noexcept
    TCMALLOC_ALIAS(TCMallocInternalDeleteSizedAligned);

// Standard C++ library implementations define and use this
// (via ::operator delete(ptr, nothrow)).
// But it's really the same as normal delete, so we just do the same thing.
extern "C" void TCMallocInternalDeleteNothrow(void* p,
                                              const std::nothrow_t&) noexcept
    TCMALLOC_ALIAS(TCMallocInternalDelete);

extern "C" void TCMallocInternalDeleteAlignedNothrow(
    void* p, std::align_val_t alignment, const std::nothrow_t&) noexcept
    TCMALLOC_ALIAS(TCMallocInternalDeleteAligned);

extern "C" TCMALLOC_INTERNAL_CACHELINE_ALIGNED void* TCMallocInternalNewArray(
    size_t size) {
  return fast_alloc(size, CppArrayPolicy());
}

extern "C" TCMALLOC_INTERNAL_CACHELINE_ALIGNED void*
TCMallocInternalNewArrayAligned(size_t size, std::align_val_t alignment) {
  return fast_alloc(size, CppArrayPolicy().AlignAs(alignment));
}

extern "C" TCMALLOC_INTERNAL_CACHELINE_ALIGNED void*
TCMallocInternalNewArrayNothrow(size_t size, const std::nothrow_t&) noexcept {
  return fast_alloc(size, CppArrayPolicy().Nothrow());
}

extern "C" TCMALLOC_INTERNAL_CACHELINE_ALIGNED void*
TCMallocInternalNewArrayAlignedNothrow(size_t size, std::align_val_t alignment,
                                       const std::nothrow_t&) noexcept {
  return fast_alloc(size, CppArrayPolicy().Nothrow().AlignAs(alignment));
}

extern "C" TCMALLOC_INTERNAL_CACHELINE_ALIGNED ABSL_ATTRIBUTE_HOT void*
TCMallocInternalNewArrayHotCold(size_t size, tcmalloc::hot_cold_t hot_cold) {
  return fast_alloc(size, CppArrayPolicy().AccessAs(hot_cold));
}

extern "C" TCMALLOC_INTERNAL_CACHELINE_ALIGNED ABSL_ATTRIBUTE_HOT void*
TCMallocInternalNewArrayAlignedHotCold(size_t size, std::align_val_t alignment,
                                       tcmalloc::hot_cold_t hot_cold) {
  return fast_alloc(size,
                    CppArrayPolicy().AlignAs(alignment).AccessAs(hot_cold));
}

extern "C" TCMALLOC_INTERNAL_CACHELINE_ALIGNED ABSL_ATTRIBUTE_HOT void*
TCMallocInternalNewArrayHotColdNothrow(size_t size, const std::nothrow_t&,
                                       tcmalloc::hot_cold_t hot_cold) noexcept {
  return fast_alloc(size, CppArrayPolicy().Nothrow().AccessAs(hot_cold));
}

extern "C" TCMALLOC_INTERNAL_CACHELINE_ALIGNED ABSL_ATTRIBUTE_HOT void*
TCMallocInternalNewArrayAlignedHotColdNothrow(
    size_t size, std::align_val_t alignment, const std::nothrow_t&,
    tcmalloc::hot_cold_t hot_cold) noexcept {
  return fast_alloc(
      size, CppArrayPolicy().AlignAs(alignment).Nothrow().AccessAs(hot_cold));
}

extern "C" void TCMallocInternalDeleteArray(void* p) noexcept
    TCMALLOC_ALIAS(TCMallocInternalDelete);

extern "C" void TCMallocInternalDeleteArrayAligned(
    void* p, std::align_val_t alignment) noexcept
    TCMALLOC_ALIAS(TCMallocInternalDeleteAligned);

extern "C" void TCMallocInternalDeleteArrayNothrow(
    void* p, const std::nothrow_t& nt) noexcept
    TCMALLOC_ALIAS(TCMallocInternalDelete);

extern "C" void TCMallocInternalDeleteArrayAlignedNothrow(
    void* p, std::align_val_t alignment, const std::nothrow_t& nt) noexcept
    TCMALLOC_ALIAS(TCMallocInternalDeleteAligned);

extern "C" TCMALLOC_INTERNAL_CACHELINE_ALIGNED void*
TCMallocInternalAlignedAlloc(size_t align, size_t size) noexcept {
  // See https://www.open-std.org/jtc1/sc22/wg14/www/docs/summary.htm#dr_460.
  // The standard was updated to say that if align is not supported by the
  // implementation, a null pointer should be returned. We require alignment to
  // be greater than 0 and a power of 2.
  if (ABSL_PREDICT_FALSE(!absl::has_single_bit(align))) {
    // glibc, FreeBSD, and NetBSD manuals all document aligned_alloc() as
    // returning EINVAL if align is not a power of 2. We do the same.
    errno = EINVAL;
    return nullptr;
  }
  return fast_alloc(size, MallocPolicy().AlignAs(align));
}

extern "C" TCMALLOC_INTERNAL_CACHELINE_ALIGNED int
TCMallocInternalPosixMemalign(void** result_ptr, size_t align,
                              size_t size) noexcept {
  TC_ASSERT_NE(result_ptr, nullptr);
  if (ABSL_PREDICT_FALSE(((align % sizeof(void*)) != 0) ||
                         !absl::has_single_bit(align))) {
    return EINVAL;
  }
  void* result = fast_alloc(size, MallocPolicy().AlignAs(align));
  if (ABSL_PREDICT_FALSE(result == nullptr)) {
    return ENOMEM;
  }
  *result_ptr = result;
  return 0;
}

extern "C" TCMALLOC_INTERNAL_CACHELINE_ALIGNED void* TCMallocInternalValloc(
    size_t size) noexcept {
  // Allocate page-aligned object of length >= size bytes
  return fast_alloc(size, MallocPolicy().AlignAs(GetPageSize()));
}

extern "C" TCMALLOC_INTERNAL_CACHELINE_ALIGNED void* TCMallocInternalPvalloc(
    size_t size) noexcept {
  // Round up size to a multiple of pagesize
  size_t page_size = GetPageSize();
  if (size == 0) {     // pvalloc(0) should allocate one page, according to
    size = page_size;  // http://man.free4web.biz/man3/libmpatrol.3.html
  }
  if (ABSL_PREDICT_FALSE(AddOverflow(size, page_size - 1, &size))) {
    return MallocPolicy::handle_oom(std::numeric_limits<size_t>::max());
  }
  size &= ~(page_size - 1);
  return fast_alloc(size, MallocPolicy().AlignAs(page_size));
}

extern "C" void TCMallocInternalMallocStats(void) noexcept {
  do_malloc_stats();
}

extern "C" int TCMallocInternalMallocTrim(size_t pad) noexcept {
  return do_malloc_trim(pad);
}

extern "C" int TCMallocInternalMallOpt(int cmd, int value) noexcept {
  return do_mallopt(cmd, value);
}

#ifdef TCMALLOC_HAVE_STRUCT_MALLINFO
extern "C" struct mallinfo TCMallocInternalMallInfo(void) noexcept {
  return do_mallinfo();
}
#endif

#ifdef TCMALLOC_HAVE_STRUCT_MALLINFO2
extern "C" struct mallinfo2 TCMallocInternalMallInfo2(void) noexcept {
  return do_mallinfo2();
}
#endif

extern "C" int TCMallocInternalMallocInfo(int opts [[maybe_unused]],
                                          FILE* fp) noexcept {
  fputs("<malloc></malloc>\n", fp);
  return 0;
}

extern "C" size_t TCMallocInternalMallocSize(void* ptr) noexcept {
  if (ptr == nullptr) {
    return 0;
  }

  TC_ASSERT(GetOwnership(ptr) !=
            tcmalloc::MallocExtension::Ownership::kNotOwned);
  return GetSize(ptr);
}

extern "C" TCMALLOC_INTERNAL_CACHELINE_ALIGNED alloc_result_t
TCMallocInternalAllocAtLeast(size_t min_size) noexcept {
  auto sized_ptr = fast_alloc(min_size, MallocPolicy().SizeReturning());
  return alloc_result_t{sized_ptr.p, sized_ptr.n};
}

extern "C" TCMALLOC_INTERNAL_CACHELINE_ALIGNED alloc_result_t
TCMallocInternalAlignedAllocAtLeast(size_t alignment,
                                    size_t min_size) noexcept {
  // See https://www.open-std.org/jtc1/sc22/wg14/www/docs/summary.htm#dr_460.
  // The standard was updated to say that if align is not supported by the
  // implementation, a null pointer should be returned. We require alignment to
  // be greater than 0 and a power of 2.
  if (ABSL_PREDICT_FALSE(!absl::has_single_bit(alignment))) {
    // glibc, FreeBSD, and NetBSD manuals all document aligned_alloc() as
    // returning EINVAL if align is not a power of 2. We do the same.
    errno = EINVAL;
    return alloc_result_t{nullptr, 0};
  }
  auto sized_ptr =
      fast_alloc(min_size, MallocPolicy().AlignAs(alignment).SizeReturning());
  return alloc_result_t{sized_ptr.p, sized_ptr.n};
}

GOOGLE_MALLOC_SECTION_BEGIN
namespace tcmalloc {
namespace tcmalloc_internal {
namespace {

// The constructor allocates an object to ensure that initialization
// runs before main(), and therefore we do not have a chance to become
// multi-threaded before initialization.  We also create the TSD key
// here.  Presumably by the time this constructor runs, glibc is in
// good enough shape to handle pthread_key_create().
//
// The destructor prints stats when the program exits.
class TCMallocGuard {
 public:
  TCMallocGuard() {
    TCMallocInternalFree(TCMallocInternalMalloc(1));
    ThreadCache::InitTSD();
    TCMallocInternalFree(TCMallocInternalMalloc(1));
    // Ensure our MallocHook_HooksChanged implementation is linked in.
    MallocHook_HooksChanged();
  }
};

static TCMallocGuard module_enter_exit_hook;

}  // namespace
}  // namespace tcmalloc_internal
}  // namespace tcmalloc

#ifndef TCMALLOC_INTERNAL_METHODS_ONLY
TCMALLOC_INTERNAL_CACHELINE_ALIGNED ABSL_ATTRIBUTE_HOT void* operator new(
    size_t size, __hot_cold_t hot_cold) noexcept(false) {
  return fast_alloc(size, CppPolicy().AccessAs(hot_cold));
}

TCMALLOC_INTERNAL_CACHELINE_ALIGNED ABSL_ATTRIBUTE_HOT void* operator new(
    size_t size, const std::nothrow_t&, __hot_cold_t hot_cold) noexcept {
  return fast_alloc(size, CppPolicy().Nothrow().AccessAs(hot_cold));
}

TCMALLOC_INTERNAL_CACHELINE_ALIGNED ABSL_ATTRIBUTE_HOT void* operator new(
    size_t size, std::align_val_t align,
    __hot_cold_t hot_cold) noexcept(false) {
  return fast_alloc(size, CppPolicy().AlignAs(align).AccessAs(hot_cold));
}

TCMALLOC_INTERNAL_CACHELINE_ALIGNED ABSL_ATTRIBUTE_HOT void* operator new(
    size_t size, std::align_val_t align, const std::nothrow_t&,
    __hot_cold_t hot_cold) noexcept {
  return fast_alloc(size,
                    CppPolicy().Nothrow().AlignAs(align).AccessAs(hot_cold));
}

TCMALLOC_INTERNAL_CACHELINE_ALIGNED ABSL_ATTRIBUTE_HOT void* operator new[](
    size_t size, __hot_cold_t hot_cold) noexcept(false) {
  return fast_alloc(size, CppArrayPolicy().AccessAs(hot_cold));
}

TCMALLOC_INTERNAL_CACHELINE_ALIGNED ABSL_ATTRIBUTE_HOT void* operator new[](
    size_t size, const std::nothrow_t&, __hot_cold_t hot_cold) noexcept {
  return fast_alloc(size, CppArrayPolicy().Nothrow().AccessAs(hot_cold));
}

TCMALLOC_INTERNAL_CACHELINE_ALIGNED ABSL_ATTRIBUTE_HOT void* operator new[](
    size_t size, std::align_val_t align,
    __hot_cold_t hot_cold) noexcept(false) {
  return fast_alloc(size, CppArrayPolicy().AlignAs(align).AccessAs(hot_cold));
}

TCMALLOC_INTERNAL_CACHELINE_ALIGNED ABSL_ATTRIBUTE_HOT void* operator new[](
    size_t size, std::align_val_t align, const std::nothrow_t&,
    __hot_cold_t hot_cold) noexcept {
  return fast_alloc(
      size, CppArrayPolicy().Nothrow().AlignAs(align).AccessAs(hot_cold));
}
#endif  // !TCMALLOC_INTERNAL_METHODS_ONLY

//
// Partitioned Variants for Clang's -fsanitize=alloc-token.
//
#define DEFINE_ALLOC_TOKEN_NEW(id)                                             \
  void* TCMallocInternal_alloc_token_##id##__Znwm(size_t size) {               \
    return fast_alloc(size, CppPolicy().WithSecurityToken<TokenId{id}>());     \
  }                                                                            \
  void* TCMallocInternal_alloc_token_##id##__Znam(size_t size) {               \
    return fast_alloc(size,                                                    \
                      CppArrayPolicy().WithSecurityToken<TokenId{id}>());      \
  }                                                                            \
  void* TCMallocInternal_alloc_token_##id##__ZnwmRKSt9nothrow_t(               \
      size_t size, const std::nothrow_t&) noexcept {                           \
    return fast_alloc(size,                                                    \
                      CppPolicy().WithSecurityToken<TokenId{id}>().Nothrow()); \
  }                                                                            \
  void* TCMallocInternal_alloc_token_##id##__ZnamRKSt9nothrow_t(               \
      size_t size, const std::nothrow_t&) noexcept {                           \
    return fast_alloc(                                                         \
        size, CppArrayPolicy().WithSecurityToken<TokenId{id}>().Nothrow());    \
  }                                                                            \
  void* TCMallocInternal_alloc_token_##id##__ZnwmSt11align_val_t(              \
      size_t size, std::align_val_t alignment) {                               \
    return fast_alloc(                                                         \
        size,                                                                  \
        CppPolicy().WithSecurityToken<TokenId{id}>().AlignAs(alignment));      \
  }                                                                            \
  void* TCMallocInternal_alloc_token_##id##__ZnamSt11align_val_t(              \
      size_t size, std::align_val_t alignment) {                               \
    return fast_alloc(                                                         \
        size,                                                                  \
        CppArrayPolicy().WithSecurityToken<TokenId{id}>().AlignAs(alignment)); \
  }                                                                            \
  void*                                                                        \
  TCMallocInternal_alloc_token_##id##__ZnwmSt11align_val_tRKSt9nothrow_t(      \
      size_t size, std::align_val_t alignment,                                 \
      const std::nothrow_t&) noexcept {                                        \
    return fast_alloc(                                                         \
        size, CppPolicy().WithSecurityToken<TokenId{id}>().Nothrow().AlignAs(  \
                  alignment));                                                 \
  }                                                                            \
  void*                                                                        \
  TCMallocInternal_alloc_token_##id##__ZnamSt11align_val_tRKSt9nothrow_t(      \
      size_t size, std::align_val_t alignment,                                 \
      const std::nothrow_t&) noexcept {                                        \
    return fast_alloc(                                                         \
        size,                                                                  \
        CppArrayPolicy().WithSecurityToken<TokenId{id}>().Nothrow().AlignAs(   \
            alignment));                                                       \
  }

#define DEFINE_ALLOC_TOKEN_NEW_EXTENSION(id)                                            \
  ABSL_ATTRIBUTE_HOT                                                                    \
  void* TCMallocInternal_alloc_token_##id##__Znwm12__hot_cold_t(                        \
      size_t size, __hot_cold_t hot_cold) {                                             \
    return fast_alloc(                                                                  \
        size,                                                                           \
        CppPolicy().WithSecurityToken<TokenId{id}>().AccessAs(hot_cold));               \
  }                                                                                     \
  ABSL_ATTRIBUTE_HOT                                                                    \
  void* TCMallocInternal_alloc_token_##id##__ZnwmRKSt9nothrow_t12__hot_cold_t(          \
      size_t size, const std::nothrow_t&, __hot_cold_t hot_cold) noexcept {             \
    return fast_alloc(                                                                  \
        size, CppPolicy().WithSecurityToken<TokenId{id}>().Nothrow().AccessAs(          \
                  hot_cold));                                                           \
  }                                                                                     \
  ABSL_ATTRIBUTE_HOT                                                                    \
  void*                                                                                 \
  TCMallocInternal_alloc_token_##id##__ZnwmSt11align_val_t12__hot_cold_t(               \
      size_t size, std::align_val_t align, __hot_cold_t hot_cold) {                     \
    return fast_alloc(                                                                  \
        size,                                                                           \
        CppPolicy().WithSecurityToken<TokenId{id}>().AlignAs(align).AccessAs(           \
            hot_cold));                                                                 \
  }                                                                                     \
  ABSL_ATTRIBUTE_HOT                                                                    \
  void*                                                                                 \
  TCMallocInternal_alloc_token_##id##__ZnwmSt11align_val_tRKSt9nothrow_t12__hot_cold_t( \
      size_t size, std::align_val_t align, const std::nothrow_t&,                       \
      __hot_cold_t hot_cold) noexcept {                                                 \
    return fast_alloc(size, CppPolicy()                                                 \
                                .WithSecurityToken<TokenId{id}>()                       \
                                .Nothrow()                                              \
                                .AlignAs(align)                                         \
                                .AccessAs(hot_cold));                                   \
  }                                                                                     \
  ABSL_ATTRIBUTE_HOT                                                                    \
  void* TCMallocInternal_alloc_token_##id##__Znam12__hot_cold_t(                        \
      size_t size, __hot_cold_t hot_cold) {                                             \
    return fast_alloc(                                                                  \
        size,                                                                           \
        CppArrayPolicy().WithSecurityToken<TokenId{id}>().AccessAs(hot_cold));          \
  }                                                                                     \
  ABSL_ATTRIBUTE_HOT                                                                    \
  void* TCMallocInternal_alloc_token_##id##__ZnamRKSt9nothrow_t12__hot_cold_t(          \
      size_t size, const std::nothrow_t&, __hot_cold_t hot_cold) noexcept {             \
    return fast_alloc(                                                                  \
        size,                                                                           \
        CppArrayPolicy().WithSecurityToken<TokenId{id}>().Nothrow().AccessAs(           \
            hot_cold));                                                                 \
  }                                                                                     \
  ABSL_ATTRIBUTE_HOT                                                                    \
  void*                                                                                 \
  TCMallocInternal_alloc_token_##id##__ZnamSt11align_val_t12__hot_cold_t(               \
      size_t size, std::align_val_t align, __hot_cold_t hot_cold) {                     \
    return fast_alloc(size, CppArrayPolicy()                                            \
                                .WithSecurityToken<TokenId{id}>()                       \
                                .AlignAs(align)                                         \
                                .AccessAs(hot_cold));                                   \
  }                                                                                     \
  ABSL_ATTRIBUTE_HOT                                                                    \
  void*                                                                                 \
  TCMallocInternal_alloc_token_##id##__ZnamSt11align_val_tRKSt9nothrow_t12__hot_cold_t( \
      size_t size, std::align_val_t align, const std::nothrow_t&,                       \
      __hot_cold_t hot_cold) noexcept {                                                 \
    return fast_alloc(size, CppArrayPolicy()                                            \
                                .WithSecurityToken<TokenId{id}>()                       \
                                .Nothrow()                                              \
                                .AlignAs(align)                                         \
                                .AccessAs(hot_cold));                                   \
  }                                                                                     \
  __sized_ptr_t TCMallocInternal_alloc_token_##id##___size_returning_new(               \
      size_t size) {                                                                    \
    return fast_alloc(                                                                  \
        size, CppPolicy().WithSecurityToken<TokenId{id}>().SizeReturning());            \
  }                                                                                     \
  __sized_ptr_t                                                                         \
  TCMallocInternal_alloc_token_##id##___size_returning_new_aligned(                     \
      size_t size, std::align_val_t alignment) {                                        \
    return fast_alloc(size, CppPolicy()                                                 \
                                .WithSecurityToken<TokenId{id}>()                       \
                                .AlignAs(alignment)                                     \
                                .SizeReturning());                                      \
  }                                                                                     \
  ABSL_ATTRIBUTE_HOT                                                                    \
  __sized_ptr_t                                                                         \
  TCMallocInternal_alloc_token_##id##___size_returning_new_hot_cold(                    \
      size_t size, __hot_cold_t hot_cold) {                                             \
    return fast_alloc(size, CppPolicy()                                                 \
                                .WithSecurityToken<TokenId{id}>()                       \
                                .AccessAs(hot_cold)                                     \
                                .SizeReturning());                                      \
  }                                                                                     \
  ABSL_ATTRIBUTE_HOT                                                                    \
  __sized_ptr_t                                                                         \
  TCMallocInternal_alloc_token_##id##___size_returning_new_aligned_hot_cold(            \
      size_t size, std::align_val_t alignment, __hot_cold_t hot_cold) {                 \
    return fast_alloc(size, CppPolicy()                                                 \
                                .WithSecurityToken<TokenId{id}>()                       \
                                .AlignAs(alignment)                                     \
                                .AccessAs(hot_cold)                                     \
                                .SizeReturning());                                      \
  }

#define DEFINE_ALLOC_TOKEN_STDLIB(id)                                          \
  void* TCMallocInternal_alloc_token_##id##_malloc(size_t size) noexcept {     \
    return fast_alloc(size, MallocPolicy().WithSecurityToken<TokenId{id}>());  \
  }                                                                            \
  void* TCMallocInternal_alloc_token_##id##_realloc(void* ptr,                 \
                                                    size_t size) noexcept {    \
    if (ptr == nullptr) {                                                      \
      return fast_alloc(size,                                                  \
                        MallocPolicy().WithSecurityToken<TokenId{id}>());      \
    }                                                                          \
    if (size == 0) {                                                           \
      do_free(ptr, MallocPolicy().WithSecurityToken<TokenId{id}>());           \
      return nullptr;                                                          \
    }                                                                          \
    return do_realloc(ptr, size, TokenId{id});                                 \
  }                                                                            \
  void* TCMallocInternal_alloc_token_##id##_reallocarray(                      \
      void* ptr, size_t n, size_t elem_size) noexcept {                        \
    size_t size;                                                               \
    if (ABSL_PREDICT_FALSE(MultiplyOverflow(n, elem_size, &size))) {           \
      return MallocPolicy::handle_oom(std::numeric_limits<size_t>::max());     \
    }                                                                          \
    if (ptr == nullptr) {                                                      \
      return fast_alloc(size,                                                  \
                        MallocPolicy().WithSecurityToken<TokenId{id}>());      \
    }                                                                          \
    if (size == 0) {                                                           \
      do_free(ptr, MallocPolicy().WithSecurityToken<TokenId{id}>());           \
      return nullptr;                                                          \
    }                                                                          \
    return do_realloc(ptr, size, TokenId{id});                                 \
  }                                                                            \
  void* TCMallocInternal_alloc_token_##id##_calloc(                            \
      size_t n, size_t elem_size) noexcept {                                   \
    size_t size;                                                               \
    if (ABSL_PREDICT_FALSE(MultiplyOverflow(n, elem_size, &size))) {           \
      return MallocPolicy::handle_oom(std::numeric_limits<size_t>::max());     \
    }                                                                          \
    void* result =                                                             \
        fast_alloc(size, MallocPolicy().WithSecurityToken<TokenId{id}>());     \
    if (ABSL_PREDICT_TRUE(result != nullptr)) {                                \
      memset(result, 0, size);                                                 \
    }                                                                          \
    return result;                                                             \
  }                                                                            \
  void* TCMallocInternal_alloc_token_##id##_memalign(size_t align,             \
                                                     size_t size) noexcept {   \
    return fast_alloc(                                                         \
        size, MallocPolicy().WithSecurityToken<TokenId{id}>().AlignAs(align)); \
  }                                                                            \
  void* TCMallocInternal_alloc_token_##id##_aligned_alloc(                     \
      size_t align, size_t size) noexcept {                                    \
    if (ABSL_PREDICT_FALSE(!absl::has_single_bit(align))) {                    \
      errno = EINVAL;                                                          \
      return nullptr;                                                          \
    }                                                                          \
    return fast_alloc(                                                         \
        size, MallocPolicy().WithSecurityToken<TokenId{id}>().AlignAs(align)); \
  }                                                                            \
  void* TCMallocInternal_alloc_token_##id##_valloc(size_t size) noexcept {     \
    return fast_alloc(size,                                                    \
                      MallocPolicy().WithSecurityToken<TokenId{id}>().AlignAs( \
                          GetPageSize()));                                     \
  }                                                                            \
  void* TCMallocInternal_alloc_token_##id##_pvalloc(size_t size) noexcept {    \
    size_t page_size = GetPageSize();                                          \
    if (size == 0) {                                                           \
      size = page_size;                                                        \
    }                                                                          \
    if (ABSL_PREDICT_FALSE(AddOverflow(size, page_size - 1, &size))) {         \
      return MallocPolicy::handle_oom(std::numeric_limits<size_t>::max());     \
    }                                                                          \
    size &= ~(page_size - 1);                                                  \
    return fast_alloc(                                                         \
        size,                                                                  \
        MallocPolicy().WithSecurityToken<TokenId{id}>().AlignAs(page_size));   \
  }                                                                            \
  int TCMallocInternal_alloc_token_##id##_posix_memalign(                      \
      void** result_ptr, size_t align, size_t size) noexcept {                 \
    TC_ASSERT_NE(result_ptr, nullptr);                                         \
    if (ABSL_PREDICT_FALSE(((align % sizeof(void*)) != 0) ||                   \
                           !absl::has_single_bit(align))) {                    \
      return EINVAL;                                                           \
    }                                                                          \
    void* result = fast_alloc(                                                 \
        size, MallocPolicy().WithSecurityToken<TokenId{id}>().AlignAs(align)); \
    if (ABSL_PREDICT_FALSE(result == nullptr)) {                               \
      return ENOMEM;                                                           \
    }                                                                          \
    *result_ptr = result;                                                      \
    return 0;                                                                  \
  }

#define DEFINE_ALLOC_TOKEN_VARIANTS(id) \
  DEFINE_ALLOC_TOKEN_NEW(id)            \
  DEFINE_ALLOC_TOKEN_NEW_EXTENSION(id)  \
  DEFINE_ALLOC_TOKEN_STDLIB(id)

#ifndef TCMALLOC_INTERNAL_METHODS_ONLY
#define ALIAS_ALLOC_TOKEN(id, fn)                          \
  TCMALLOC_ALIAS(TCMallocInternal_alloc_token_##id##_##fn) \
  __alloc_token_##id##_##fn

#define ALIAS_ALLOC_TOKEN_NEW(id)                                              \
  void* ALIAS_ALLOC_TOKEN(id, _Znwm)(size_t);                                  \
  void* ALIAS_ALLOC_TOKEN(id, _Znam)(size_t);                                  \
  void* ALIAS_ALLOC_TOKEN(id, _ZnwmRKSt9nothrow_t)(                            \
      size_t, const std::nothrow_t&) noexcept;                                 \
  void* ALIAS_ALLOC_TOKEN(id, _ZnamRKSt9nothrow_t)(                            \
      size_t, const std::nothrow_t&) noexcept;                                 \
  void* ALIAS_ALLOC_TOKEN(id, _ZnwmSt11align_val_t)(size_t, std::align_val_t); \
  void* ALIAS_ALLOC_TOKEN(id, _ZnamSt11align_val_t)(size_t, std::align_val_t); \
  void* ALIAS_ALLOC_TOKEN(id, _ZnwmSt11align_val_tRKSt9nothrow_t)(             \
      size_t, std::align_val_t, const std::nothrow_t&) noexcept;               \
  void* ALIAS_ALLOC_TOKEN(id, _ZnamSt11align_val_tRKSt9nothrow_t)(             \
      size_t, std::align_val_t, const std::nothrow_t&) noexcept;

#define ALIAS_ALLOC_TOKEN_NEW_EXTENSION(id)                                    \
  void* ALIAS_ALLOC_TOKEN(id, _Znwm12__hot_cold_t)(size_t, __hot_cold_t);      \
  void* ALIAS_ALLOC_TOKEN(id, _ZnwmRKSt9nothrow_t12__hot_cold_t)(              \
      size_t, const std::nothrow_t&, __hot_cold_t) noexcept;                   \
  void* ALIAS_ALLOC_TOKEN(id, _ZnwmSt11align_val_t12__hot_cold_t)(             \
      size_t, std::align_val_t, __hot_cold_t);                                 \
  void* ALIAS_ALLOC_TOKEN(id,                                                  \
                          _ZnwmSt11align_val_tRKSt9nothrow_t12__hot_cold_t)(   \
      size_t, std::align_val_t, const std::nothrow_t&, __hot_cold_t) noexcept; \
  void* ALIAS_ALLOC_TOKEN(id, _Znam12__hot_cold_t)(size_t, __hot_cold_t);      \
  void* ALIAS_ALLOC_TOKEN(id, _ZnamRKSt9nothrow_t12__hot_cold_t)(              \
      size_t, const std::nothrow_t&, __hot_cold_t) noexcept;                   \
  void* ALIAS_ALLOC_TOKEN(id, _ZnamSt11align_val_t12__hot_cold_t)(             \
      size_t, std::align_val_t, __hot_cold_t);                                 \
  void* ALIAS_ALLOC_TOKEN(id,                                                  \
                          _ZnamSt11align_val_tRKSt9nothrow_t12__hot_cold_t)(   \
      size_t, std::align_val_t, const std::nothrow_t&, __hot_cold_t) noexcept; \
  __sized_ptr_t ALIAS_ALLOC_TOKEN(id, __size_returning_new)(size_t);           \
  __sized_ptr_t ALIAS_ALLOC_TOKEN(id, __size_returning_new_aligned)(           \
      size_t, std::align_val_t);                                               \
  __sized_ptr_t ALIAS_ALLOC_TOKEN(id, __size_returning_new_hot_cold)(          \
      size_t, __hot_cold_t);                                                   \
  __sized_ptr_t ALIAS_ALLOC_TOKEN(id, __size_returning_new_aligned_hot_cold)(  \
      size_t, std::align_val_t, __hot_cold_t);

#define ALIAS_ALLOC_TOKEN_STDLIB(id)                                         \
  void* ALIAS_ALLOC_TOKEN(id, malloc)(size_t) noexcept;                      \
  void* ALIAS_ALLOC_TOKEN(id, realloc)(void*, size_t) noexcept;              \
  void* ALIAS_ALLOC_TOKEN(id, reallocarray)(void*, size_t, size_t) noexcept; \
  void* ALIAS_ALLOC_TOKEN(id, calloc)(size_t, size_t) noexcept;              \
  void* ALIAS_ALLOC_TOKEN(id, memalign)(size_t, size_t) noexcept;            \
  void* ALIAS_ALLOC_TOKEN(id, aligned_alloc)(size_t, size_t) noexcept;       \
  void* ALIAS_ALLOC_TOKEN(id, valloc)(size_t) noexcept;                      \
  void* ALIAS_ALLOC_TOKEN(id, pvalloc)(size_t) noexcept;                     \
  int ALIAS_ALLOC_TOKEN(id, posix_memalign)(void**, size_t, size_t) noexcept;

#define ALIAS_ALLOC_TOKEN_VARIANTS(id) \
  ALIAS_ALLOC_TOKEN_NEW(id)            \
  ALIAS_ALLOC_TOKEN_NEW_EXTENSION(id)  \
  ALIAS_ALLOC_TOKEN_STDLIB(id)
#endif  // !TCMALLOC_INTERNAL_METHODS_ONLY

#ifdef __SANITIZE_ALLOC_TOKEN__
#ifndef ALLOC_TOKEN_MAX
#error "Define ALLOC_TOKEN_MAX to match -falloc-token-max=<max number of IDs>"
#endif
static_assert(ALLOC_TOKEN_MAX == 2);
#endif  // __SANITIZE_ALLOC_TOKEN__

extern "C" {
DEFINE_ALLOC_TOKEN_VARIANTS(0)
DEFINE_ALLOC_TOKEN_VARIANTS(1)
#ifdef ALLOC_TOKEN_FALLBACK
// Define the functions for the fallback token ID if overridden with -mllvm
// -alloc-token-fallback=N; should fall outside the range of normal token IDs.
static_assert(ALLOC_TOKEN_FALLBACK >= ALLOC_TOKEN_MAX);
DEFINE_ALLOC_TOKEN_VARIANTS(ALLOC_TOKEN_FALLBACK)
#endif
#ifndef TCMALLOC_INTERNAL_METHODS_ONLY
ALIAS_ALLOC_TOKEN_VARIANTS(0)
ALIAS_ALLOC_TOKEN_VARIANTS(1)
#ifdef ALLOC_TOKEN_FALLBACK
ALIAS_ALLOC_TOKEN_VARIANTS(ALLOC_TOKEN_FALLBACK)
#endif
#endif  // !TCMALLOC_INTERNAL_METHODS_ONLY
}  // extern "C"

GOOGLE_MALLOC_SECTION_END

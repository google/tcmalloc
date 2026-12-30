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

#ifndef TCMALLOC_STATIC_FORWARDER_H_
#define TCMALLOC_STATIC_FORWARDER_H_

#include <stddef.h>
#include <stdint.h>

#include <algorithm>
#include <new>
#include <optional>

#include "absl/base/attributes.h"
#include "absl/base/nullability.h"
#include "absl/base/optimization.h"
#include "absl/base/thread_annotations.h"
#include "absl/strings/string_view.h"
#include "absl/types/span.h"
#include "tcmalloc/arena.h"
#include "tcmalloc/central_freelist_options.h"
#include "tcmalloc/common.h"
#include "tcmalloc/error_reporting.h"
#include "tcmalloc/experiment.h"
#include "tcmalloc/experiment_config.h"
#include "tcmalloc/huge_page_tracker.h"
#include "tcmalloc/huge_pages.h"
#include "tcmalloc/internal/central_freelist_hooks.h"
#include "tcmalloc/internal/clock.h"
#include "tcmalloc/internal/config.h"
#include "tcmalloc/internal/logging.h"
#include "tcmalloc/internal/memory_tag.h"
#include "tcmalloc/internal/numa.h"
#include "tcmalloc/internal/packed_ptr.h"
#include "tcmalloc/internal/prefetch.h"
#include "tcmalloc/internal/system_allocator.h"
#include "tcmalloc/page_allocator_interface.h"
#include "tcmalloc/pagemap.h"
#include "tcmalloc/pages.h"
#include "tcmalloc/parameters.h"
#include "tcmalloc/sizemap.h"
#include "tcmalloc/span.h"

GOOGLE_MALLOC_SECTION_BEGIN
namespace tcmalloc {
namespace tcmalloc_internal {

class Static;
extern Static tc_globals TCMALLOC_SMALL_MODEL;

// StaticForwarder provides the caches and page allocator with access to the
// global allocator state, `state`.
//
// This is a class, rather than namespaced globals, so that it can be mocked for
// testing.  It is templated on `state` so that its members can be defined
// inline here, despite Static containing the caches that use it:  member
// definitions are only instantiated where they are used, by which point Static
// is complete.
template <typename State, State& state>
class StaticForwarder : private Parameters {
 public:
  using Parameters::back_size_threshold_bytes;
  using Parameters::back_small_allocations;
  using Parameters::background_process_sleep_interval;
  using Parameters::background_release_rate;
  using Parameters::capacity_multi_span_lambda;
  using Parameters::capacity_pi;
  using Parameters::capacity_single_span_lambda;
  using Parameters::collapse_released_hugepages;
  using Parameters::enable_unfiltered_collapse;
  using Parameters::filler_prefer_released_over_donated;
  using Parameters::filler_skip_subrelease_cold_long_interval;
  using Parameters::filler_skip_subrelease_cold_short_interval;
  using Parameters::filler_skip_subrelease_long_interval;
  using Parameters::filler_skip_subrelease_short_interval;
  using Parameters::fix_max_capacity_bug;
  using Parameters::hpaa_subrelease;
  using Parameters::huge_region_adaptive_release;
  using Parameters::madvise_cold_regions_nohugepage;
  using Parameters::per_cpu_caches_dynamic_slab_enabled;
  using Parameters::per_cpu_caches_dynamic_slab_grow_threshold;
  using Parameters::per_cpu_caches_dynamic_slab_shrink_threshold;
  using Parameters::prefer_backed_filler_pages;
  using Parameters::preserve_donated_on_collapse;
  using Parameters::release_max_filler_pages;
  using Parameters::release_partial_alloc_pages;
  using Parameters::reobserve_hugepage_backed;
  using Parameters::round_enormous_allocs_to_hugepage;
  using Parameters::subrelease_order_by_allocation_time;
  using Parameters::subrelease_unbacked_hugepages;
  using Parameters::track_broken_hugepages;

  [[nodiscard]] static Length min_free_pages_to_break_dense_hugepage() {
    return std::clamp(
        BytesToLengthCeil(Parameters::min_free_bytes_to_break_dense_hugepage()),
        Length(1), kPagesPerHugePage);
  }

  [[nodiscard]] static Length min_free_pages_to_break_sparse_hugepage() {
    return std::clamp(
        BytesToLengthCeil(
            Parameters::min_free_bytes_to_break_sparse_hugepage()),
        Length(1), kPagesPerHugePage);
  }

  [[nodiscard]] static Length max_free_pages_to_collapse_dense_hugepage() {
    return std::min(
        BytesToLengthFloor(
            Parameters::max_free_bytes_to_collapse_dense_hugepage()),
        kPagesPerHugePage);
  }

  [[nodiscard]] static Length max_free_pages_to_collapse_sparse_hugepage() {
    return std::min(
        BytesToLengthFloor(
            Parameters::max_free_bytes_to_collapse_sparse_hugepage()),
        kPagesPerHugePage);
  }

  [[nodiscard]] static size_t class_to_size(int size_class) {
    return state.sizemap().class_to_size(size_class);
  }

  [[nodiscard]] static size_t num_objects_to_move(int size_class) {
    return state.sizemap().num_objects_to_move(size_class);
  }

  [[nodiscard]] static Length class_to_pages(int size_class) {
    return Length(state.sizemap().class_to_pages(size_class));
  }

  [[nodiscard]] static bool reuse_size_classes() {
    return state.size_class_configuration() ==
           SizeClassConfiguration::kReuseRelaxedBelow64;
  }

  // Allocates metadata from the arena, accounted to `tag`.  This does not take
  // pageheap_lock, so it may be called with pageheap_lock held.
  [[nodiscard]] static void* absl_nonnull Alloc(ArenaAlloc tag, size_t size,
                                                std::align_val_t alignment) {
    return state.arena().Alloc(tag, size, alignment);
  }

  [[nodiscard]] static void* absl_nonnull AllocCpuCache(
      size_t size, std::align_val_t alignment)
      ABSL_LOCKS_EXCLUDED(pageheap_lock) {
    // No IsInited() check: Static::SlowInitIfNecessary calls
    // CpuCache::Activate after initializing the arena but before setting
    // IsInited().
    // TODO(b/373944374): Arena is thread-safe, but we take the pageheap_lock to
    // present a consistent view of memory usage.
    PageHeapSpinLockHolder l;
    return state.arena().Alloc(ArenaAlloc::kCpuCache, size, alignment);
  }
  [[nodiscard]] static void* absl_nonnull AllocReportedImpending(
      size_t size, std::align_val_t alignment)
      ABSL_LOCKS_EXCLUDED(pageheap_lock) {
    TC_ASSERT(state.IsInited());
    // TODO(b/373944374): Arena is thread-safe, but we take the pageheap_lock to
    // present a consistent view of memory usage.
    PageHeapSpinLockHolder l;
    // Negate previous update to allocated that accounted for this allocation.
    state.arena().UpdateAllocatedAndNonresident(-static_cast<int64_t>(size), 0);
    return state.arena().Alloc(ArenaAlloc::kCpuCache, size, alignment);
  }

  static void Dealloc(void* ptr, size_t size, std::align_val_t alignment) {
    TC_ASSERT(false);
  }

  static void ArenaUpdateAllocatedAndNonresident(int64_t allocated,
                                                 int64_t nonresident)
      ABSL_LOCKS_EXCLUDED(pageheap_lock) {
    TC_ASSERT(state.IsInited());
    // TODO(b/373944374): Arena is thread-safe, but we take the pageheap_lock to
    // present a consistent view of memory usage.
    PageHeapSpinLockHolder l;
    if (allocated > 0) {
      state.page_allocator().ShrinkToUsageLimit(
          BytesToLengthCeil(allocated),
          /*may_have_grown=*/allocated > nonresident);
    }
    state.arena().UpdateAllocatedAndNonresident(allocated, nonresident);
  }

  static void SetAnonVmaName(void* ptr, size_t size,
                             std::optional<absl::string_view> name) {
    TC_ASSERT_EQ(reinterpret_cast<uintptr_t>(ptr) % kHugePageSize, 0);
    TC_ASSERT_EQ(size % kHugePageSize, 0);
    state.system_allocator().SetAnonVmaName(ptr, size, name);
  }

  [[nodiscard]] static const NumaTopology<kNumaPartitions, kNumBaseClasses>&
  numa_topology() {
    return state.numa_topology();
  }

  // These return types are deduced, as transfer_cache.h depends on this header.
  [[nodiscard]] static auto& sharded_transfer_cache() {
    return state.sharded_transfer_cache();
  }

  [[nodiscard]] static auto& transfer_cache() { return state.transfer_cache(); }

  [[nodiscard]] static bool UseGenericShardedCache() { return false; }

  [[nodiscard]] static bool UseShardedCacheForLargeClassesOnly() {
    // Traditionally, we enable sharded transfer cache for large size
    // classes alone.
    return IsExperimentActive(
        Experiment::TEST_ONLY_TCMALLOC_SHARDED_TRANSFER_CACHE);
  }

  [[nodiscard]] static bool HaveHooks() { return state.HaveHooks(); }

  [[nodiscard]] static auto active_partitions() {
    return state.active_partitions();
  }

  [[nodiscard]] static bool multiple_non_numa_partitions() {
    return state.multiple_non_numa_partitions();
  }

  static void InvokeInsertRangeHook(size_t size_class,
                                    absl::Span<void*> batch) {
    if (ABSL_PREDICT_TRUE(central_freelist_insert_range_hooks.empty())) {
      return;
    }
    InvokeInsertRangeHookSlow(size_class, batch);
  }

  static void InvokeRemoveRangeHook(size_t size_class,
                                    absl::Span<void*> batch) {
    if (ABSL_PREDICT_TRUE(central_freelist_remove_range_hooks.empty())) {
      return;
    }
    InvokeRemoveRangeHookSlow(size_class, batch);
  }

  static void MapObjectsToSpans(absl::Span<void*> batch,
                                Span** absl_nonnull spans,
                                int expected_size_class) {
    // Prefetch Span objects to reduce cache misses.
    for (int i = 0; i < batch.size(); ++i) {
      void* ptr = batch[i];
      const PageId p = PageIdContaining(ptr);
      const PageMeta meta = state.pagemap().GetDescriptor(p);
      // If we have a missing span/invalid span, we expect to retrieve
      // meta.sizeclass()=0 causing us to take this overloaded branch since
      // expected_size_class>0.
      if (ABSL_PREDICT_FALSE(meta.sizeclass() != expected_size_class)) {
        HandleDetectedUB(ptr, meta, expected_size_class);
      }
      Span* span = meta.span();
      span->Prefetch();
      spans[i] = span;
    }
  }

  // Returns the number of pages allocated from the hugepage containing `p`, or
  // `kPagesPerHugePage` if the hugepage is not managed by the filler (for
  // example, a HugeRegion).
  //
  // `p` must belong to a live span.  For filler-managed hugepages, the span
  // keeps the hugepage's tracker from being freed or replaced, so the result is
  // at least the length of that span.
  //
  // Reads without pageheap_lock, so the result may be stale; CentralFreeList
  // only uses it as a hint.
  [[nodiscard]] static Length HugepageUsedPages(PageId p) {
    const PageTracker* tracker = GetHugepage(HugePageContaining(p)).Get();
    if (ABSL_PREDICT_FALSE(tracker == nullptr)) {
      return kPagesPerHugePage;
    }
    return tracker->used_pages();
  }

  [[nodiscard]] static Span* absl_nullable AllocateSpan(int size_class,
                                                        size_t objects_per_span,
                                                        Length pages_per_span)
      ABSL_LOCKS_EXCLUDED(pageheap_lock) {
    const MemoryTag tag = MemoryTagFromSizeClass(size_class);
    const AccessDensityPrediction density = AccessDensity(objects_per_span);

    SpanAllocInfo span_alloc_info = {.objects_per_span = objects_per_span,
                                     .density = density};
    TC_ASSERT(density == AccessDensityPrediction::kSparse ||
              (density == AccessDensityPrediction::kDense &&
               pages_per_span == Length(1)));
    auto res = state.page_allocator().New(pages_per_span, span_alloc_info, tag);
    if (ABSL_PREDICT_FALSE(!res)) {
      return nullptr;
    }
    Span* span = Span::New(res.r.p);
    TC_ASSERT_EQ(tag, GetMemoryTag(res.r.start_addr()));
    TC_ASSERT_EQ(res.r.n, pages_per_span);

    state.pagemap().RegisterSizeClass(span, pages_per_span, size_class,
                                      res.donated);
    return span;
  }

  static void DeallocateSpans(size_t objects_per_span, Length pages_per_span,
                              absl::Span<Span*> free_spans)
      ABSL_LOCKS_EXCLUDED(pageheap_lock) {
    TC_ASSERT_NE(free_spans.size(), 0);
    TC_ASSERT_LE(free_spans.size(), kMaxObjectsToMove);

    // Chunk the operations to save on stack space; AllocationState is large
    // (24 bytes), and allocating for the worst case of kMaxObjectsToMove
    // makes our stack usage so large that we need to limit kMaxObjectsToMove
    // (causing more locking events on the TC/CFL than necessary).
    // Most operations have objects_per_span > 1 and have relatively short
    // free_spans and thus fit into one chunk.
    constexpr size_t kMaxChunkSize = 64;
    PageAllocatorInterface::AllocationState allocs[kMaxChunkSize];
    const MemoryTag tag = GetMemoryTag(free_spans[0]->start_address());

    for (size_t chunk_start = 0; chunk_start < free_spans.size();
         chunk_start += kMaxChunkSize) {
      size_t n = std::min(free_spans.size() - chunk_start, kMaxChunkSize);
      absl::Span<Span*> chunk = free_spans.subspan(chunk_start, n);

      // Unregister size class doesn't require holding any locks.
      for (int i = 0; i < n; ++i) {
        Span* const free_span = chunk[i];
        TC_ASSERT_EQ(GetMemoryTag(free_span->start_address()), tag);
        TC_ASSERT(
            !state.pagemap().GetDescriptor(free_span->first_page()).sampled());
        const bool donated =
            state.pagemap().UnregisterSizeClass(free_span, pages_per_span);

        // Before taking pageheap_lock, prefetch the PageTrackers these spans
        // are on.
        const PageId p = free_span->first_page();

        // In huge_page_filler.h, we static_assert that PageTracker's key
        // elements for deallocation are within the first two cachelines.
        void* pt = state.pagemap().GetHugepage(p);
        // Prefetch for writing, as we will issue stores to the PageTracker
        // instance.
        PrefetchW(pt);
        PrefetchW(reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(pt) +
                                          ABSL_CACHELINE_SIZE));

        allocs[i].r = Range(p, pages_per_span);
        allocs[i].donated = donated;
      }
      Span::Delete(chunk);
      const AccessDensityPrediction density = AccessDensity(objects_per_span);
      SpanAllocInfo span_alloc_info = {.objects_per_span = objects_per_span,
                                       .density = density};
      ReturnAllocsToPageHeap(tag, absl::MakeSpan(allocs, chunk.size()),
                             span_alloc_info);
    }
  }

  // Clock consumed by the filler and huge cache.  Tests substitute a fake so
  // they can advance time deterministically.
  [[nodiscard]] static Clock clock() { return Clock{}; }

  // Arena state.
  [[nodiscard]] static Arena& arena() { return state.arena(); }

  // PageAllocator state.

  // Check page heap memory limit.  `n` indicates the size of the allocation
  // currently being made, which will not be included in the sampled memory heap
  // for realized fragmentation estimation.
  //
  // `may_have_grown` provides a hint to elide statistics checks when the heap
  // did not grow above previously accounted for memory usage (for example,
  // reusing part of an already mapped hugepage, etc.).  This argument is always
  // checked in debug builds, and incorrect values in optimized builds may break
  // limit enforcement.
  static void ShrinkToUsageLimit(Length n, bool may_have_grown)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock) {
    state.page_allocator().ShrinkToUsageLimit(n, may_have_grown);
  }

  // PageMap state.
  [[nodiscard]] static PackedPtr<PageTracker> GetHugepage(HugePage p) {
    return PackedPtr<PageTracker>(state.pagemap().GetHugepage(p.first_page()));
  }
  [[nodiscard]] static bool Ensure(Range r)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(pageheap_lock) {
    return state.pagemap().Ensure(r);
  }
  static void SetHugepage(HugePage p, PackedPtr<PageTracker> pt) {
    state.pagemap().SetHugepage(p.first_page(), pt.Raw());
  }

  // Error reporting
  [[noreturn]] static void ReportDoubleFree(void* ptr) {
    tcmalloc_internal::ReportDoubleFree(state, ptr);
  }

  // SystemAlloc state.
  [[nodiscard]] static AddressRange AllocatePages(size_t bytes, size_t align,
                                                  MemoryTag tag) {
    return state.system_allocator().Allocate(bytes, align, tag);
  }
  static void Back(Range r) {
    state.system_allocator().Back(r.start_addr(), r.in_bytes());
  }
  [[nodiscard]] static MemoryModifyStatus ReleasePages(Range r) {
    return state.system_allocator().Release(r.start_addr(), r.in_bytes());
  }
  [[nodiscard]] static MemoryModifyStatus CollapsePages(Range r) {
    return state.system_allocator().Collapse(r.start_addr(), r.in_bytes());
  }
  static void SetAnonVmaName(Range r, std::optional<absl::string_view> name) {
    state.system_allocator().SetAnonVmaName(r.start_addr(), r.in_bytes(), name);
  }

 private:
  ABSL_ATTRIBUTE_NOINLINE static void InvokeInsertRangeHookSlow(
      size_t size_class, absl::Span<void*> batch) {
    central_freelist_insert_range_hooks.Invoke(size_class, batch);
  }

  ABSL_ATTRIBUTE_NOINLINE static void InvokeRemoveRangeHookSlow(
      size_t size_class, absl::Span<void*> batch) {
    central_freelist_remove_range_hooks.Invoke(size_class, batch);
  }

  [[nodiscard]] static MemoryTag MemoryTagFromSizeClass(size_t size_class) {
    if (IsColdSizeClass(size_class)) {
      return MemoryTag::kSampledOrCold;
    }
    if (state.active_partitions() == 1) {
      return MemoryTag::kNormal;
    }
    return MultiNormalTag(size_class / kNumBaseClasses);
  }

  [[nodiscard]] static AccessDensityPrediction AccessDensity(
      int objects_per_span) {
    // Use number of objects per span as a proxy for estimating access density
    // of the span. If number of objects per span is higher than
    // kFewObjectsAllocMaxLimit threshold, we assume that the span would be
    // long-lived.
    return objects_per_span >
                   central_freelist_internal::kFewObjectsAllocMaxLimit
               ? AccessDensityPrediction::kDense
               : AccessDensityPrediction::kSparse;
  }

  [[noreturn]] ABSL_ATTRIBUTE_NOINLINE static void HandleDetectedUB(
      void* ptr, PageMeta meta, int expected_size_class) {
    if (meta.freed()) {
      tcmalloc_internal::ReportDoubleFree(state, ptr);
    } else if (!meta.valid()) {
      tcmalloc_internal::ReportCorruptedFree(state, ptr);
    }
    tcmalloc_internal::ReportMismatchedSizeClass(state, ptr, meta.sizeclass(),
                                                 expected_size_class);
  }

  static void ReturnAllocsToPageHeap(
      MemoryTag tag,
      absl::Span<PageAllocatorInterface::AllocationState> free_allocs,
      SpanAllocInfo span_alloc_info) ABSL_LOCKS_EXCLUDED(pageheap_lock) {
    PageHeapSpinLockHolder l;
    for (const auto& alloc : free_allocs) {
      state.page_allocator().Delete(alloc, tag, span_alloc_info);
    }
  }
};

}  // namespace tcmalloc_internal
}  // namespace tcmalloc
GOOGLE_MALLOC_SECTION_END

#endif  // TCMALLOC_STATIC_FORWARDER_H_

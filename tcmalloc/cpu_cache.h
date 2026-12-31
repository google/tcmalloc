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

#ifndef TCMALLOC_CPU_CACHE_H_
#define TCMALLOC_CPU_CACHE_H_

#include <stddef.h>
#include <stdint.h>
#include <sys/mman.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cfenv>
#include <cmath>
#include <cstring>
#include <limits>
#include <new>
#include <optional>
#include <tuple>
#include <type_traits>
#include <utility>

#include "absl/algorithm/container.h"
#include "absl/base/attributes.h"
#include "absl/base/call_once.h"
#include "absl/base/dynamic_annotations.h"
#include "absl/base/internal/cycleclock.h"
#include "absl/base/internal/spinlock.h"
#include "absl/base/optimization.h"
#include "absl/base/thread_annotations.h"
#include "absl/cleanup/cleanup.h"
#include "absl/container/fixed_array.h"
#include "absl/functional/function_ref.h"
#include "absl/numeric/bits.h"
#include "absl/strings/str_format.h"
#include "absl/strings/string_view.h"
#include "absl/time/time.h"
#include "absl/types/span.h"
#include "tcmalloc/arena.h"
#include "tcmalloc/common.h"
#include "tcmalloc/experiment.h"
#include "tcmalloc/experiment_config.h"
#include "tcmalloc/internal/allocation_guard.h"
#include "tcmalloc/internal/bytes.h"
#include "tcmalloc/internal/clock.h"
#include "tcmalloc/internal/config.h"
#include "tcmalloc/internal/cpu_utils.h"
#include "tcmalloc/internal/environment.h"
#include "tcmalloc/internal/logging.h"
#include "tcmalloc/internal/numa.h"
#include "tcmalloc/internal/optimization.h"
#include "tcmalloc/internal/percpu.h"
#include "tcmalloc/internal/percpu_tcmalloc.h"
#include "tcmalloc/internal/sysinfo.h"
#include "tcmalloc/internal/system_allocator.h"
#include "tcmalloc/internal/util.h"
#include "tcmalloc/internal_malloc_extension.h"
#include "tcmalloc/pages.h"
#include "tcmalloc/parameters.h"
#include "tcmalloc/sizemap.h"
#include "tcmalloc/transfer_cache.h"

GOOGLE_MALLOC_SECTION_BEGIN
namespace tcmalloc {
namespace tcmalloc_internal {
class CpuCachePeer;

template <class CpuCache>
struct DrainHandler;

// Atomically subtracts between min and max from *a, as much as *a holds, and
// returns the amount subtracted; subtracts nothing if *a < min.
inline int64_t subtract_at_least(std::atomic<int64_t>* a, int64_t min,
                                 int64_t max) {
  int64_t cmp = a->load(std::memory_order_relaxed);
  for (;;) {
    if (cmp < min) {
      return 0;
    }
    int64_t got = std::min(cmp, max);
    if (a->compare_exchange_weak(cmp, cmp - got, std::memory_order_relaxed)) {
      return got;
    }
  }
}

// Determine number of bits we should use for allocating per-cpu cache.
// The amount of per-cpu cache is 2 ^ per-cpu-shift.
// When dynamic slab size is enabled, we start with kInitialBasePerCpuShift and
// grow as needed up to kMaxPerCpuShift. When dynamic slab size is disabled,
// we always use kMaxPerCpuShift.
#if defined(TCMALLOC_INTERNAL_SMALL_BUT_SLOW)
constexpr inline uint8_t kInitialBasePerCpuShift = 12;
constexpr inline uint8_t kMaxBasePerCpuShift = 12;
#else
constexpr inline uint8_t kInitialBasePerCpuShift = 14;
constexpr inline uint8_t kMaxBasePerCpuShift = 18;
#endif
constexpr inline uint8_t kNumPossiblePerCpuShifts =
    kMaxBasePerCpuShift - kInitialBasePerCpuShift + 1;

constexpr inline uint8_t kResizeSlabCopies = 2;
constexpr inline uint8_t kTotalPossibleSlabs =
    kNumPossiblePerCpuShifts * kResizeSlabCopies;

// Translates from a shift value to the offset of that shift in arrays of
// possible shift values.
[[nodiscard]] inline uint8_t ShiftOffset(uint8_t shift, uint8_t initial_shift) {
  TC_ASSERT_GE(shift, initial_shift);
  return shift - initial_shift;
}

// Tracks the range of allowed slab shifts.
struct SlabShiftBounds {
  uint8_t initial_shift;
  uint8_t max_shift;
};

struct MaxCapacityFunctor {
  [[nodiscard]] size_t operator()(size_t size_class) const {
    return max_capacities[size_class].load(std::memory_order_relaxed);
  }

  const std::atomic<uint16_t>* max_capacities;
};

template <typename Forwarder>
class CpuCache {
 public:
  struct CpuCacheMissStats {
    size_t underflows = 0;
    size_t overflows = 0;

    CpuCacheMissStats& operator+=(const CpuCacheMissStats rhs) {
      underflows += rhs.underflows;
      overflows += rhs.overflows;
      return *this;
    }
  };

  enum class DynamicSlabResize {
    kNoop = 0,
    kShrink,
    kGrow,
  };

  enum class PerClassMissType {
    // Tracks total number of capacity misses. Capacity misses are when we
    // cannot grow a freelist because there are too many bytes in the cache
    // (sum of total freelist capacity is too high).
    kCapacityTotal = 0,
    // Tracks number of capacity misses recorded as of the end of the last
    // per-class resize interval.
    kCapacityResize,

    // Tracks total number of misses due to insufficient max_capacity.
    // These misses are because the structure of the metadata slab does not
    // allow growing a specific class further.
    kMaxCapacityTotal,
    // Tracks number of max_capacity misses recorded as of the end of the last
    // per-class max capacity resize interval.
    kMaxCapacityResize,

    kNumTypes,

    // These are aliases on top of kCapacityTotal/kCapacityResize
    // to save space in the slab. They are never used at the same time
    // as their aliases.

    // Tracks total number of overflows (when we wanted to return memory to
    // the freelist, but it was full). This is the primary metric tracked
    // by the PI controller. It is only tracked when the PI controller is
    // active.
    //
    // Despite the name, this actually tracks both overflows and underflows.
    // In a balanced steady-state system, overflows == underflows. However,
    // in a producer/consumer scenario, where one CPU allocates objects which
    // another CPU is freeing, the allocating thread will have zero overflows
    // but still benefit from a larger capacity, since it allows us to move
    // more objects at a time from the TC/CFL (fewer misses, and less overall
    // fragmentation in the spans). Thus, we count them equivalently, but use
    // “overflows” for short instead of “over-/underflows” everywhere.
    kOverflowsTotal = 0,
    // Track number of overflows recorded as of the end of the last
    // per-class resize intervals.
    kOverflowsResize,

  };

  // We track the number of overflows/underflows for each of these cases.
  enum class MissCount {
    // Tracks total number of misses.
    kTotal = 0,
    // Tracks number of misses recorded as of the end of the last shuffle
    // interval.
    kShuffle,
    // Tracks number of misses recorded as of the end of the last resize
    // interval.
    kDrain,
    // Tracks number of misses recorded as of the end of the last slab resize
    // interval.
    kSlabResize,
    kNumCounts,
  };

  struct SizeClassCapacityStats {
    size_t min_capacity = 0;
    double avg_capacity = 0;
    size_t max_capacity = 0;
    size_t max_capacity_misses = 0;   // For non-PI mode.
    size_t overflows_underflows = 0;  // For PI mode.
    absl::Duration min_last_underflow = absl::InfiniteDuration();
    absl::Duration max_last_underflow;
    absl::Duration min_last_overflow = absl::InfiniteDuration();
    absl::Duration max_last_overflow;
    int min_last_underflow_cpu_id = -1;
    int max_last_underflow_cpu_id = -1;
    int min_last_overflow_cpu_id = -1;
    int max_last_overflow_cpu_id = -1;
  };

  struct DynamicSlabInfo {
    std::atomic<size_t> grow_count[kNumPossiblePerCpuShifts] = {};
    std::atomic<size_t> shrink_count[kNumPossiblePerCpuShifts] = {};
    std::atomic<size_t> madvise_failed_bytes = 0;
    std::atomic<float> last_fill_grade = 0.0f;
  };

  // Sets the lower limit on the capacity that can be stolen from the cpu cache.
  static constexpr double kCacheCapacityThreshold = 0.20;

  constexpr CpuCache() = default;
  ~CpuCache() ABSL_LOCKS_EXCLUDED(resize_lock_, pageheap_lock);

  // We explicitly initialize global state (to be safe for
  // use in global constructors) so our constructor must be trivial;
  // do all initialization here instead.
  void Init();

  void Activate() ABSL_LOCKS_EXCLUDED(resize_lock_, pageheap_lock);

  // Allocate an object of the given size class.
  // Returns nullptr when allocation fails.
  [[nodiscard]] void* absl_nullable Allocate(size_t size_class);
  // Separate allocation fast/slow paths.
  // The fast path succeeds iff the thread has already cached the slab pointer
  // (done by AllocateSlow) and there is an available object in the slab.
  // `size` is the requested allocation size, used only as a prefetch hint.
  [[nodiscard]] void* absl_nullable AllocateFast(size_t size_class,
                                                 size_t size);
  [[nodiscard]] void* absl_nullable AllocateSlow(size_t size_class,
                                                 size_t size);
  // A slightly faster version of AllocateSlow that may be called only
  // when it's known that no hooks are installed.
  [[nodiscard]] void* absl_nullable AllocateSlowNoHooks(size_t size_class,
                                                        size_t size);

  // Free an object of the given class.
  void Deallocate(void* absl_nonnull ptr, size_t size_class);
  // Separate deallocation fast/slow paths.
  // The fast path succeeds iff the thread has already cached the slab pointer
  // (done by DeallocateSlow) and there is free space in the slab.
  [[nodiscard]] bool DeallocateFast(void* absl_nonnull ptr, size_t size_class);
  void DeallocateSlow(void* absl_nonnull ptr, size_t size_class);
  // A slightly faster version of DeallocateSlow that may be called only
  // when it's known that no hooks are installed.
  void DeallocateSlowNoHooks(void* absl_nonnull ptr, size_t size_class);

  // Force all Allocate/DeallocateFast to fail in the current thread
  // if malloc hooks are installed.
  void MaybeForceSlowPath();

  // Give the number of bytes in <cpu>'s cache
  [[nodiscard]] uint64_t UsedBytes(int cpu) const;

  // Give the allocated number of bytes in <cpu>'s cache
  [[nodiscard]] uint64_t Allocated(int cpu) const;

  // Whether <cpu>'s cache has ever been populated with objects
  [[nodiscard]] bool HasPopulated(int cpu) const;

  [[nodiscard]] PerCPUMetadataState MetadataMemoryUsage() const;

  // Give the number of bytes used in all cpu caches.
  [[nodiscard]] uint64_t TotalUsedBytes() const;

  // Give the number of objects of a given class in all cpu caches.
  [[nodiscard]] uint64_t TotalObjectsOfClass(size_t size_class) const;

  // Give the number of bytes unallocated to any sizeclass in <cpu>'s cache.
  [[nodiscard]] uint64_t Unallocated(int cpu) const;

  // Gives the total capacity of <cpu>'s cache in bytes.
  //
  // The total capacity of <cpu>'s cache should be equal to the sum of allocated
  // and unallocated bytes for that cache.
  [[nodiscard]] uint64_t Capacity(int cpu) const;

  // Give the per-cpu limit of cache size.
  [[nodiscard]] uint64_t CacheLimit() const;
  void SetCacheLimit(uint64_t v)
      ABSL_LOCKS_EXCLUDED(resize_lock_, pageheap_lock);

  // Shuffles per-cpu caches using the number of underflows and overflows that
  // occurred in the prior interval. It selects the top per-cpu caches
  // with highest misses as candidates, iterates through the other per-cpu
  // caches to steal capacity from them and adds the stolen bytes to the
  // available capacity of the per-cpu caches. May be called from any processor.
  //
  // TODO(vgogte): There are quite a few knobs that we can play around with in
  // ShuffleCpuCaches.
  void ShuffleCpuCaches() ABSL_LOCKS_EXCLUDED(resize_lock_);

  // Tries to drain/reclaim inactive per-CPU caches. It iterates through
  // the set of populated cpu caches and drains the caches that:
  // (1) had same number of used bytes since the last interval,
  // (2) had no change in the number of misses since the last interval.
  void TryDrainingCaches();

  // Resize size classes for up to kNumCpuCachesToResize cpu caches per
  // interval.
  static constexpr int kNumCpuCachesToResize = 10;
  // Resizes size classes within up to kNumCpuCachesToResize per-cpu caches per
  // iteration in a round-robin fashion. Per cpu cache, it iterates through the
  // size classes and attempts to grow up to kMaxSizeClassesToResize number of
  // classes by stealing capacity from rest of them. Per iteration, it resizes
  // size classes for up to kNumCpuCachesToResize number of per-cpu caches.
  void ResizeSizeClassesClassic();

  // Resizes size classes for all CPUs. Per CPU cache, it iterates through the
  // size classes and sees if it wants to grow (up to max_capacity) or shrink
  // them to get the overflow rate closer to the desired rate.
  // (See ChooseCapacity()).
  //
  // <max_uncapped_desire> see ResizeCpuSizeClassesPI(). This function
  //   overwrites whatever was in the array earlier.
  void ResizeSizeClassesPI(std::array<float, kNumClasses>& max_uncapped_desire);

  // Gets the max capacity for the size class (for the currently configured
  // slab shift).
  [[nodiscard]] uint16_t GetMaxCapacity(int size_class) const;

  // Gets the current capacity for the <size_class> in a <cpu> cache.
  [[nodiscard]] size_t GetCapacityOfSizeClass(int cpu, int size_class) const;

  // Computes maximum capacities that we want to update the size classes to.
  // It fetches number of capacity misses observed for the size classes,
  // and computes increases to the maximum capacities for the size classes
  // with the highest misses. It computes maximum capacities for kNumClasses
  // number of size classes. It updates the resized size classes and capacities
  // in <max_capacity> (which must be prepopulated with the existing
  // capacities). Returns total number of size classes changed.
  [[nodiscard]] int GetUpdatedMaxCapacitiesClassic(
      absl::Span<std::atomic<uint16_t>> max_capacity);

  // Computes maximum capacities that we want to update the size classes to.
  // It looks at what every size class wants (maximum across all CPUs)
  // and tries to allocate metadata space accordingly, roughly proportional
  // to square root of their desire if there is not enough.
  //
  // <max_capacity> The output, overwritten.
  // <max_uncapped_desire> See ResizeCpuSizeClassesPI().
  // <per_cpu_shift> The per-CPU shift for the slab we're computing
  //   max capacities for (may be different from the current value,
  //   if we are also growing or shrinking the slab)
  struct GetUpdatedMaxCapacityResult {
    // If false, did not want to change any classes, so the old slab can
    // be kept. (This is rare in the current implementation.)
    bool change_desired;

    // A floating-point number that says what fraction of the slab
    // is used by requested capacities (remaining metadata space is still
    // allocated, but not counted in the fill grade). The number can be
    // higher than 1.0, which indicates we could use more space in the slab.
    float new_fill_grade;
  };
  [[nodiscard]] GetUpdatedMaxCapacityResult GetUpdatedMaxCapacitiesPI(
      std::array<std::atomic<uint16_t>, kNumClasses>& max_capacity,
      const std::array<float, kNumClasses>& max_uncapped_desire,
      uint8_t per_cpu_shift);

  // Resizes maximum capacities for the size classes. First, it computes
  // candidates to resize using GetUpdatedMaxCapacitiesClassic(...), and then
  // updates maximum capacities for size classes for all per-cpu caches.
  // Resizing is a global operation. It stops all per-cpu caches, drains them,
  // updates maximum capacities and begin, current and end indices for the slabs
  // and then restarts the per-cpu caches. Because it's a global operation that
  // involves stopping all per-cpu caches, this mechanism should be used
  // sparingly.
  void ResizeSizeClassMaxCapacitiesClassic();

  // Resizes maximum capacities for the size classes. First, it computes
  // new max capacities (from scratch) using GetUpdatedMaxCapacitiesPI().
  // Then, it does the same slab operation as
  // ResizeSizeClassMaxCapacitiesClassic().
  void ResizeSizeClassMaxCapacitiesPI(
      const std::array<float, kNumClasses>& max_uncapped_desire,
      bool can_resize_slab);

  // Empty out the cache on <cpu>; move all objects to the central
  // cache and set all size classes' freelists to be zero length.
  // (If other threads run concurrently on that cpu, we can't
  // guarantee it will be fully empty on return, but if the cpu is
  // unused, this will eliminate stranded memory.)  Returns the number
  // of bytes we sent back.  This function is thread safe.
  uint64_t Drain(int cpu);

  // Reports number of times the size classes were resized for <cpu>.
  [[nodiscard]] uint64_t GetNumResizes(int cpu) const;

  // Reports total number of times size classes were resized.
  [[nodiscard]] uint64_t GetNumResizes() const;

  // Reports number of times the <cpu> has been drained.
  [[nodiscard]] uint64_t GetNumDrains(int cpu) const;

  // Reports total number of times any CPU has been drained.
  [[nodiscard]] uint64_t GetNumDrains() const;

  // Reports number of times the <cpu> has been unpopulated
  // (which happens when its metadata gets released, after all per-CPU
  // metadata slabs on the same hugepage have been drained).
  [[nodiscard]] uint64_t GetNumUnpopulates(int cpu) const;

  // Reports total number of times any CPU has been unpopulated.
  [[nodiscard]] uint64_t GetNumUnpopulates() const;

  // Reports number of cpus that have touched set to true.
  [[nodiscard]] int CountTouchedCpus() const;

  // Reports highest CPU ID of any touched CPU.
  [[nodiscard]] int MaxTouchedCpu() const;

  // Resets touched to false for all cpus.
  void ClearTouchedCpus();

  // When dynamic slab size is enabled, checks if there is a need to resize
  // the slab based on miss-counts and resizes if so.
  //
  // Only used for non-PI (classic) capacity code.
  void ResizeSlabIfNeeded();

  // Reports total cache underflows and overflows for <cpu>.
  [[nodiscard]] CpuCacheMissStats GetTotalCacheMissStats(int cpu) const;

  // Reports total cache underflows and overflows for all CPUs.
  [[nodiscard]] CpuCacheMissStats GetTotalCacheMissStats() const;

  // Reports the cache underflows and overflows for <cpu> that were recorded
  // during the previous interval for <miss_count>.
  [[nodiscard]] CpuCacheMissStats GetIntervalCacheMissStats(
      int cpu, MissCount miss_count) const;

  // Records current underflows and overflows in the <miss_count> underflow and
  // overflow stats.
  void UpdateIntervalCacheMissStats(int cpu, MissCount miss_count);

  // Reports the cache underflows and overflows for <cpu> that were recorded
  // during the previous interval for <miss_count>. Records current underflows
  // and overflows in the <miss_count> underflow and overflow stats.
  [[nodiscard]] CpuCacheMissStats GetAndUpdateIntervalCacheMissStats(
      int cpu, MissCount miss_count);

  // Scans through populated per-CPU caches, and reports minimum, average and
  // maximum capacity for size class <size_class>.
  [[nodiscard]] SizeClassCapacityStats GetSizeClassCapacityStats(
      size_t size_class) const;

  // Reports the number of misses encountered by a <size_class> that were
  // recorded during the previous interval between <total_type> and
  // <interval_type> kinds of misses.
  [[nodiscard]] size_t GetIntervalSizeClassMisses(
      int cpu, size_t size_class, PerClassMissType total_type,
      PerClassMissType interval_type);

  // Reports allowed slab shift initial and maximum bounds.
  [[nodiscard]] SlabShiftBounds GetPerCpuSlabShiftBounds() const;

  [[nodiscard]] size_t GetDynamicSlabFailedBytes() const;

  // Report statistics
  void Print(Printer& out) const;
  void PrintInPbtxt(PbtxtRegion& region) const;

  [[nodiscard]] const Forwarder& forwarder() const { return forwarder_; }

  [[nodiscard]] Forwarder& forwarder() { return forwarder_; }

  [[nodiscard]] CapacityControlMode capacity_pi() const { return capacity_pi_; }

  [[nodiscard]] absl::Duration size_class_resize_period() const {
    const absl::Duration sleep_time =
        forwarder_.background_process_sleep_interval();
    return 2 * sleep_time;
  }

 private:
  friend struct DrainHandler<CpuCache>;
  friend class ::tcmalloc::tcmalloc_internal::CpuCachePeer;
  friend void DumpMaxCapacityForTest();

  using Freelist = subtle::percpu::TcmallocSlab<kNumClasses>;

  // ChooseCapacity attempts, for a given size class on a given CPU,
  // to find a capacity that causes a given rate of overflows.
  // This represents an explicit tradeoff between CPU used to service
  // traffic to/from the TC/CFL, and RAM usage by having elements
  // linger in the per-CPU freelist instead of being returned to the
  // TC/CFL. (“Overflows” here includes underflows; see comments on
  // kOverflowsTotal.) The idea is that if we have lots of overflows,
  // we should probably allow the freelist to be a bit bigger
  // to reduce the rate (invest a bit more RAM to save CPU), but
  // if we have zero, we could probably trim our RAM use a bit
  // and rather take a few more overflows.
  //
  // (It isn't quite so clear-cut always, of course, since giving back
  // memory to the TC/CFL can also sometimes reduce CPU cost, due to
  // e.g. better cache reuse if cores share L2 or L3 caches.)
  //
  // The technique we are using to attain this rate of overflows
  // is a PI (proportional-integral) controller, known from control
  // theory. (Actually, we drop the proportional term altogether,
  // making it just an integrator, but still call it PI for ease of
  // recognition.) We treat the application+allocator as a black box
  // that is well-behaved enough that we can regulate it by linear
  // techniques; in particular, we assume that the rate of overflows
  // is a function of the capacity in a way that is monotonous,
  // not varying wildly by time, and ideally linear in the area
  // around the operating point. (It also helps that the system
  // generally has near-zero lag.) If so, we can generally close
  // in on the right capacity without using undue amounts of time
  // or oscillating wildly.
  //
  // Describing the details of a PI controller is beyond the scope
  // of tcmalloc, but we generally track the error (how far away we are
  // from the desired rate) and multiply that by some constant to add
  // to the current capacity (the I term), while we leak a bit of the
  // capacity at the same time.
  //
  // There are situations where adjusting the capacity of a given size class
  // will not do much for its miss rate, i.e. the system is unresposive
  // (zero or low plant gain); one example is where one thread keeps handing
  // over memory to another, or where the allocation depth is so large that
  // even our maximum sizes would not be enough. To avoid growing these
  // freelists indefinitely, we have some stopgaps:
  //
  //  - The PI controller is capped, so that when reaching the max or min,
  //    we stop updating the integrand and avoid infinite blowup that we can
  //    never get out of when conditions change. (This is a pretty common
  //    technique.)
  //
  //  - The integrator is also leaky, which means it loses a certain
  //    fraction of its value every time step. (A PI controller with this
  //    property is often called a “lag network”.) This keeps it naturally
  //    from going towards infinity, and also takes completely idle classes
  //    quickly down towards zero. The main disadvantage is that it will not
  //    necessarily hit its rate targets exactly even in steady state
  //    (K_DC < infinity), although this problem is so small with our
  //    chosen parameters that it is unlikely to matter much.
  //
  //  - When servicing a miss, TargetOverflowRefillCount() will cause us
  //    to eventually scale up the transfer size to a proportion of the
  //    freelist size instead of just a constant; this naturally keeps
  //    freelist size down even in runaway situations. (Note, however,
  //    that there is an upper limit of kMaxObjectsToMove, so this is
  //    not completely effective.)
  //
  //  - We are still limited by the class' max_capacity, which is in turn
  //    limited by the maximum size of the per-CPU slab. Max capacity
  //    is chosen using an algorithm that does not allow a single size class
  //    to monopolize the slab (see ResizeCpuSizeClassesPI()).
  //
  // Still, this is not ideal for all situations and could be improved.
  //
  // We never drain leftover elements past the minimum size (the batch size,
  // for hot classes), which can matter a little for large objects.
  //
  // The chosen capacity is returned in two different formats:
  // First, the actual value to be used after clamping and rounding,
  // and second, a full-precision unclamped version used for
  // resizing max capacity (see ResizeCpuSizeClassesPI()).
  struct DesiredCapacity {
    size_t capacity;
    float uncapped_desire;
  };
  struct PIControllerCapacityState;
  [[nodiscard]] DesiredCapacity ChooseCapacity(
      PIControllerCapacityState& pi_state, int size_class, size_t overflows,
      float desired_rate, size_t cur, size_t max,
      absl::Duration time_since_last_resize);

  // Find the target overflow rate for a given size class. This attempts to
  // model the fundamental tradeoff between the CPU cost of an overflow
  // (assuming fewer overflows for longer capacities) and the RAM cost of
  // keeping an unused byte in the freelist for a second; the overflow cost is
  // almost the same for any size, but the byte cost is much higher. (This is
  // just a model; for instance, there are second-order effects where taking a
  // overflow can _save_ CPU because it allows other core to get at
  // recently-touched memory that happens to be in shared cache.)
  //
  // The sqrt() term looks a bit strange, but it falls out of the property that
  // overflows in steady-state drain a number of items proportional to the size
  // of the freelist. (This makes overflows not quite constant-time, but we
  // ignore that.) Thus, we have, for a given size class with capacity C
  // (and ignoring constants including the 2x from not counting allocations):
  //
  //    overflows_per_sec = deallocs_per_sec / C
  //
  // We assume there is some per-second cost associated with keeping the
  // capacity at C:
  //
  //    cost(C) = cost_per_overflow * overflows_per_sec
  //                 + cost_per_byte_per_sec * size * C
  //
  // Inserting our assumption for overflows_per_sec, differentiating by C,
  // equating with zero and solving for C gives us that the optimal value for C
  // is:
  //
  //    C_opt = sqrt((cost_per_overflow * deallocs_per_sec)
  //                / (cost_per_byte_per_sec * size))
  //
  // and finally, inserting C_opt back into the initial assumption yields:
  //
  //    overflows_per_sec_opt = lambda * sqrt(size)
  //
  // where lambda = sqrt(deallocs_per_sec * cost_per_byte_per_sec /
  // cost_per_overflow) captures the variables we either don't control or don't
  // measure, and thus just push into a policy constant. We could perhaps
  // improve this by measuring these excess deallocs_per_sec instead of just
  // assuming it's a constant, but this would have significant costs.
  //
  // The extra 2 * sizeof(void*) term is to account for metadata space used
  // in the slab (which really only matters for smaller sizes); we need
  // a pointer in the slab in addition to the actual size of the object,
  // and that pointer is permanently used even when there is no object
  // in the freelist (which is about 50% of the time, so it should be half
  // the weight). Due to max_capacity being the same across all slabs,
  // increasing capacity could even allocate metadata space in _other_
  // CPUs' slabs, but we do not try to model that.
  [[nodiscard]] float DesiredOverflowRate(int size_class) const {
    size_t size = forwarder_.class_to_size(size_class);

    if (forwarder_.class_to_pages(size_class).in_bytes() == size) {
      // For one-object-per-span sizes (typically >= 32 kB), the model above
      // doesn't hold up very well; in particular, we don't have the 1/C term
      // (we always just remove single elements), so other factors tend to be
      // more important. Furthermore, sending a full span to the TC/CFL has
      // no chance of causing fragmentation (unlike just sending some elements),
      // which makes returning elements much more attractive than in the
      // multi-object-par-span types, so cost_per_byte_per_sec is much higher.
      //
      // Instead of trying to introduce a completely new model for this case,
      // we fudge the existing model a bit with a much larger lambda value.
      // It is large enough that most applications will tend to stay at
      // capacity=1, although not so large that it completely blocks out
      // the option of a larger freelist if the application allocates a lot
      // in large classes.
      return forwarder_.capacity_single_span_lambda() *
             std::sqrt(static_cast<float>(size + 2 * sizeof(void*)));
    } else {
      return forwarder_.capacity_multi_span_lambda() *
             std::sqrt(static_cast<float>(size + 2 * sizeof(void*)));
    }
  }

  // Per-size-class freelist resizing state shared between classic and PI modes.
  class PerClassState {
   public:
    // Updates info on overflow/underflow.
    // <overflow> says if it's overflow or underflow.
    // <grow> is caller approximation of whether we want to grow capacity.
    // <successive> will contain number of successive overflows/underflows.
    // Returns if capacity needs to be grown aggressively (i.e. by batch size).
    [[nodiscard]] bool Update(bool overflow, bool grow, uint32_t* successive);
    [[nodiscard]] uint32_t Tick();

   private:
    std::atomic<int32_t> state_{0};
    // state_ layout:
    struct State {
      // last overflow/underflow?
      uint32_t overflow : 1;
      // number of times Steal checked this class since the last grow
      uint32_t quiescent_ticks : 15;
      // number of successive overflows/underflows
      uint32_t successive : 16;
    };
    static_assert(sizeof(State) == sizeof(std::atomic<int32_t>),
                  "size mismatch");
  };

  struct ClassicPerClassMissCounts {
    std::atomic<size_t>
        misses[static_cast<size_t>(PerClassMissType::kNumTypes)]{};

    // Records a miss for a provided <type>. A miss occurs when size class
    // attempts to grow its capacity on underflow/overflow, but we are already
    // at the maximum configured per-cpu cache capacity limit.
    void RecordMiss(PerClassMissType type);

    // Reports total number of misses recorded for this size class.
    [[nodiscard]] size_t GetTotalMisses(PerClassMissType type) const;

    [[nodiscard]] size_t GetAndUpdateIntervalMisses(
        PerClassMissType total_type, PerClassMissType interval_type);

    // Reports the number of misses encountered by this size class that
    // were recorded during the previous interval between misses <total_type>
    // and <interval_type>.
    [[nodiscard]] size_t GetIntervalMisses(
        PerClassMissType total_type, PerClassMissType interval_type) const;

    // Copies total misses of type <total_type> encountered by the size class to
    // the type <interval_type>.
    void UpdateIntervalMisses(PerClassMissType total_type,
                              PerClassMissType interval_type);
  };

  struct PIPerClassMissCounts {
    std::atomic<size_t> total{0};
    std::atomic<size_t> resize{0};

    void RecordOverflow();
    [[nodiscard]] size_t GetIntervalOverflows() const;
    [[nodiscard]] size_t GetAndUpdateIntervalOverflows();
    void UpdateIntervalOverflows(size_t interval_misses);
  };

  // Holds per-class state for the PI controller governing capacity.
  // See ChooseCapacity().
  struct PIControllerCapacityState {
    // Current value of integrator for the PI controller governing
    // this size class' capacity.
    //
    // See ChooseCapacity() for more information about the PI controller.
    float cur_value = 0.0f;

    // We keep these timers separately for each size class to support
    // growth outside the normal resize thread schedule (see the comments
    // in UpdateCapacityPI()). If they are unset, they are equivalent to the
    // last time the resize thread ran (PerCpuResizeData::PIData::last_resize).
    // Both are reset when the resize thread runs.

    // Last time we actually did a resize outside the resize thread.
    Cycles32 last_out_of_schedule_resize;

    // Last time we checked the overflow rate outside the resize thread.
    // This is purely a rate limiter so that we don't keep doing
    // floating-point operations on every overflow.
    Cycles32 last_out_of_schedule_rate_check;
  };

  // TODO(b/298229521): Evaluate Cycles32 precision for sizing decisions.
  struct LastMiss {
    Cycles32 last_overflow_cycles;
    Cycles32 last_underflow_cycles;
  };

  // Lazily allocated per-CPU resizing state (allocated on first Populate(cpu),
  // freed in ~CpuCache()). Once published to ResizeInfo::data with release
  // semantics, the pointer remains valid for the lifetime of CpuCache so
  // lockless slow-path readers (UpdateCapacity*, Grow, Print, etc.) cannot
  // observe a dangling pointer across Unpopulate().
  struct ABSL_CACHELINE_ALIGNED PerCpuResizeData {
    struct ClassicData {
      ClassicPerClassMissCounts misses[kNumClasses];
      // Size class to steal from for the clock-wise algorithm.
      size_t next_steal = 1;
    };

    struct PIData {
      PIPerClassMissCounts overflows[kNumClasses];
      PIControllerCapacityState pi_capacity[kNumClasses];
      // Last time we called ResizeCpuSizeClassesPI(), resizing all the
      // capacities. (Individual size classes can be resized out-of-schedule,
      // so they store their own timers.)
      Cycles32 last_resize;
    };

    explicit PerCpuResizeData(CapacityControlMode mode) {
      if (mode == CapacityControlMode::kPI) {
        new (&pi) PIData();
      } else {
        TC_ASSERT_EQ(mode, CapacityControlMode::kClassic);
        new (&classic) ClassicData();
      }
    }

    PerCpuResizeData(const PerCpuResizeData&) = delete;
    PerCpuResizeData& operator=(const PerCpuResizeData&) = delete;

    LastMiss last_miss[kNumClasses];
    PerClassState state[kNumClasses];
    // Active member is selected once at construction time by
    // CpuCache::capacity_pi_ (fixed at Activate()).
    union {
      ClassicData classic;
      PIData pi;
    };
  };
  static_assert(std::is_trivially_destructible_v<PerCpuResizeData>,
                "PerCpuResizeData is expected to be trivially destructible");

  // Helper type so we don't need to sprinkle `static_cast`s everywhere.
  struct MissCounts {
    std::atomic<size_t> misses[static_cast<size_t>(MissCount::kNumCounts)]{};

    [[nodiscard]] std::atomic<size_t>& operator[](MissCount miss_count) {
      return misses[static_cast<size_t>(miss_count)];
    }
  };

  struct ABSL_CACHELINE_ALIGNED ResizeInfo {
    // In addition to the limits imposed by how much metadata
    // we can store in our slab, each per-CPU cache has a policy limit
    // for how many bytes it can own in its freelist (before we start
    // returning allocations to the transfer cache). This is stored in
    // "capacity". The metadata slab is not counted.
    //
    // Each byte can be accounted to a specific size class' freelist
    // (whether that freelist is filled or not). This gives us a way
    // to calculate "allocated" bytes (as calculated by CpuCache::Allocated();
    // it is not stored as a single number anywhere), by summing over all
    // size classes:
    //
    //   sum(sizeclass_size * (end - begin))
    //
    // Bytes which are not allocated (and thus is free to be moved
    // into any size class on-demand) are "available", also known as
    // "unused", "unallocated" or sometimes "slack". This is how far
    // we are from hitting that capacity; when it goes to zero,
    // we can no longer grow any of the freelists, and deallocations
    // to a full freelist must return memory to the transfer cache.
    //
    // For a freshly initiated cache, all of the size classes' freelists
    // are zero-length, and thus available == capacity. When we grow
    // a freelist (perhaps because the user deallocates and the size
    // class' freelist was full), we increase the end pointer and available
    // goes _down_. (capacity stays unchanged by this operation.)
    // Similarly, when we shrink the freelist (e.g., because another
    // size class wants to steal from it), end pointer moves closer
    // to begin, and available goes up. Allocations and deallocations
    // do not in themselves change available; this is purely a scheme
    // to limit the size classes' quotas. capacity can change when
    // e.g. CPUs steal from each other (although the invariants below
    // are maintained).
    //
    // At any given point, we have available <= capacity, and:
    //
    //   capacity = available + allocated
    //            = available + sum(sizeclass_size * (end - begin))
    //
    // available and capacity are separate atomics, so the equality only holds
    // between operations: Grow() takes from available before growing the
    // freelist, and cross-CPU moves update the two words one at a time.  Every
    // writer orders its two updates so that available <= capacity holds at
    // every instant: a decrease takes from available before capacity, and an
    // increase adds to capacity before available.
    //
    // Shrinking in SetCacheLimit subtracts from available before draining, so
    // available may be negative until the drain and any in-flight Grow()
    // return their bytes.
    //
    // Modify atomically; we don't want to lose space.
    //
    // Not used when the PI controller is active.
    std::atomic<int64_t> available{0};
    // Takes every unallocated byte for ResizeCpuSizeClasses to hand out and
    // returns the amount taken.  A negative available (debt left by
    // SetCacheLimit while a Grow() is in flight) stays in place: zeroing it
    // would let the in-flight Grow() return its bytes on top of 0 and push
    // available above capacity.
    [[nodiscard]] int64_t TakeAvailable() {
      return subtract_at_least(&available, 0,
                               std::numeric_limits<int64_t>::max());
    }
    // Total cache space available on this CPU (see above): the allocated and
    // unallocated bytes on this CPU cache.
    [[nodiscard]] size_t capacity() const {
      return raw_capacity.load(std::memory_order_relaxed);
    }
    // `resize_lock` is CpuCache::resize_lock_, which keeps capacity consistent
    // with CpuCache::max_per_cpu_cache_size_.  It is not used in the method
    // body and is only passed for the lock annotations.
    void AddCapacity(absl::base_internal::SpinLock& resize_lock, size_t bytes)
        ABSL_EXCLUSIVE_LOCKS_REQUIRED(resize_lock) {
      raw_capacity.fetch_add(bytes, std::memory_order_relaxed);
    }
    void SubtractCapacity(absl::base_internal::SpinLock& resize_lock,
                          size_t bytes)
        ABSL_EXCLUSIVE_LOCKS_REQUIRED(resize_lock) {
      raw_capacity.fetch_sub(bytes, std::memory_order_relaxed);
    }
    // Checks available <= capacity.  Only sound while resize_lock is held:
    // capacity is then fixed and the remaining writers to available only move
    // bytes between available and allocated.  Without it, a concurrent
    // SetCacheLimit or StealFromOtherCache may be between its two updates.
    void AssertAvailableWithinCapacity(
        absl::base_internal::SpinLock& resize_lock) const
        ABSL_EXCLUSIVE_LOCKS_REQUIRED(resize_lock) {
      TC_ASSERT_LE(available.load(std::memory_order_relaxed),
                   static_cast<int64_t>(capacity()));
    }

   private:
    std::atomic<size_t> raw_capacity{0};

   public:
    // Lazily allocated on first Populate(cpu), never freed until ~CpuCache().
    std::atomic<PerCpuResizeData*> data{nullptr};
    // For cross-cpu operations. We can't allocate while holding one of these so
    // please use AllocationGuardSpinLockHolder to hold it.
    absl::base_internal::SpinLock lock ABSL_ACQUIRED_BEFORE(pageheap_lock){
        absl::base_internal::SCHEDULE_KERNEL_ONLY};
    // Track whether we have ever populated this CPU.
    std::atomic<bool> populated{false};
    // Tracks whether we've run on this CPU since the last call to
    // ClearTouchedCpus.
    std::atomic<bool> touched{false};
    std::atomic<size_t> num_size_class_resizes{0};
    // Tracks number of times this CPU has been drained.
    std::atomic<size_t> num_drains{0};
    // Tracks number of times this CPU has been unpopulated
    // (see GetNumUnpopulates()).
    std::atomic<size_t> num_unpopulates{0};
    // Used bytes in the cache as of the end of the last resize interval.
    std::atomic<uint64_t> drain_used_bytes{0};
    // Tracks number of underflows on allocate.
    MissCounts underflows;
    // Tracks number of overflows on deallocate.
    MissCounts overflows;
  };
  static_assert(sizeof(ResizeInfo) == 128,
                "ResizeInfo should remain compact (2 cache lines)");

  // false if the size class can be skipped for sizing purposes
  // (i.e., it doesn't actually exist).
  [[nodiscard]] bool IsActive(size_t size_class) const;

  // Determines how we distribute memory in the per-cpu cache to the various
  // class sizes (initial value of max_capacity_[]). Note that the distribution
  // can be changed after initial activation. We will also recompute it
  // whenever we change the slab size.
  [[nodiscard]] size_t MaxCapacity(size_t size_class, uint8_t shift) const;

  // Populates new_max_capacity for filling out a (ideally exactly) a per-CPU
  // slab of the given size (i.e., (1 << shift) bytes).
  //
  // Note that this will update new_max_capacity non-atomically. Do not modify
  // new_max_capacity without making sure nothing else reads from it at the
  // same time, e.g. by stopping all CPUs.
  void CalculateMaxCapacityForAllClasses(
      int shift, std::atomic<uint16_t>* new_max_capacity) const;

  // Used internally in MaxCapacity(), to divide a capacity equally among
  // all size classes where is_relevant() is true, without any overall loss
  // from rounding.
  template <class Func>
  [[nodiscard]] inline size_t DistributeCapacityEquallyAmongSizeClasses(
      size_t total_capacity, size_t size_class, size_t begin_range_idx,
      size_t end_range_idx, Func&& is_relevant) const;

  // Updates maximum capacity for the <size_class> to <cap>.
  void UpdateMaxCapacity(int size_class, uint16_t cap);

  [[nodiscard]] MaxCapacityFunctor GetMaxCapacityFunctor() const;

  // Fetches objects from backing transfer cache.
  [[nodiscard]] int FetchFromBackingCache(size_t size_class,
                                          absl::Span<void*> batch);

  // Releases free batch of objects to the backing transfer cache.
  void ReleaseToBackingCache(size_t size_class,
                             absl::Span<void* absl_nonnull> batch);

  [[nodiscard]] void* absl_nullable Refill(int cpu, size_t size_class);
  [[nodiscard]] ABSL_ATTRIBUTE_ALWAYS_INLINE std::pair<int, bool>
  CacheCpuSlab();
  void Populate(int cpu);

  // Returns true if we bypass cpu cache for a <size_class>. We may bypass
  // per-cpu cache when we enable certain configurations of sharded transfer
  // cache.
  [[nodiscard]] bool BypassCpuCache(size_t size_class) const;

  // Returns true if we use sharded transfer cache as a backing cache for
  // per-cpu caches. If a sharded transfer cache is used, we fetch/release
  // from/to a sharded transfer cache. Else, we use a legacy transfer cache.
  [[nodiscard]] bool UseBackingShardedTransferCache(size_t size_class) const;

  // Called on <size_class> freelist on <cpu> to record overflow/underflow
  // Returns number of objects to return/request from transfer cache.
  [[nodiscard]] size_t UpdateCapacityClassic(int cpu, size_t size_class,
                                             bool overflow);

  [[nodiscard]] size_t UpdateCapacityPI(int cpu, size_t size_class,
                                        bool overflow);

  void PossiblyGrowCapacityOutOfSchedule(int cpu, size_t size_class,
                                         PerCpuResizeData& data);

  // Start utility functions for non-PI (classic) capacity code.

  // Tries to grow freelist <size_class> on the current <cpu> by up to
  // <desired_increase> objects if there is available capacity.
#ifdef TCMALLOC_INTERNAL_LEGACY_LOCKING2
  void
#else
  [[nodiscard]] size_t
#endif
  Grow(int cpu, PerCpuResizeData& data, size_t size_class,
       size_t desired_increase);

  // Depending on the number of misses that cpu caches encountered in the
  // previous resize interval, returns if slabs should be grown, shrunk or
  // remain the same.
  [[nodiscard]] DynamicSlabResize ShouldResizeSlab();

  // Determine if the <size_class> is a good candidate to be shrunk. We use
  // clock-like algorithm to prioritize size classes for shrinking.
  [[nodiscard]] bool IsGoodCandidateForShrinking(int cpu, size_t size_class);

  struct SizeClassMissStat {
    size_t size_class;
    size_t misses;
  };
  struct CpuMissStat {
    int cpu;
    size_t misses;
  };

  // Tries to steal <bytes> for <size_class> on <cpu> from other size classes on
  // that CPU. Returns acquired bytes.
  [[nodiscard]] size_t StealCapacityForSizeClassWithinCpu(
      int cpu, PerCpuResizeData& data,
      absl::Span<SizeClassMissStat> dest_size_classes, size_t bytes);

  // Records a cache underflow or overflow on <cpu>, increments underflow or
  // overflow by 1.
  // <is_alloc> determines whether the associated count corresponds to an
  // underflow or overflow.
  void RecordCacheMissStat(int cpu, bool is_alloc);

  // Tries to steal <bytes> for the destination <cpu>. It iterates through the
  // the set of populated cpu caches and steals the bytes from them. A cpu is
  // considered a good candidate to steal from if:
  // (1) the cache is populated
  // (2) the numbers of underflows and overflows are both less than 0.8x those
  // of the destination per-cpu cache
  // (3) source cpu is not the same as the destination cpu
  // (4) capacity of the source cpu/size_class is non-zero
  //
  // For a given source cpu, we iterate through the size classes to steal from
  // them. Currently, we use a clock-like algorithm to identify the size_class
  // to steal from.
  void StealFromOtherCache(int cpu, int max_populated_cpu,
                           absl::Span<CpuMissStat> skip_cpus, size_t bytes)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(resize_lock_);

  // Try to steal one object from cpu/size_class. Return bytes stolen.
  [[nodiscard]] size_t ShrinkOtherCache(int cpu, PerCpuResizeData& data,
                                        size_t size_class);

  // End utility functions for non-PI (classic) capacity code.

  // Resizes capacities of up to kMaxSizeClassesToResize size classes for a
  // single <cpu>.
  void ResizeCpuSizeClassesClassic(int cpu, PerCpuResizeData& data);

  // Resizes capacities of size classes for a single <cpu>, based on the number
  // of overflows for each size class.
  //
  // <max_uncapped_desire> will be updated with, for each size class,
  //   the capacity that size class would want if not constrained by max
  //   capacity. (Since we cap the integrator every iteration, it cannot
  //   go _much_ over its max capacity, but it can go a little.) This is used
  //   as input to ResizeSizeClassMaxCapacitiesPI(). It is only updated
  //   if the desire is larger than what was there before, so calling this
  //   repeatedly over all CPUs (with an array initially set to all-zero)
  //   will eventually give the maximum desire over all CPUs.
  void ResizeCpuSizeClassesPI(
      int cpu, std::array<float, kNumClasses>& max_uncapped_desire);

  // `cpu_lock` is resize_[cpu].lock.  It is not used in the method body and is
  // only passed for the lock annotations.
  uint64_t DrainLocksHeld(absl::base_internal::SpinLock& cpu_lock, int cpu)
      ABSL_EXCLUSIVE_LOCKS_REQUIRED(cpu_lock);

  // <shift_offset> is the offset of the shift in slabs_by_shift_. Note that we
  // can't calculate this from `shift` directly due to numa shift.
  // Returns the allocated slabs and the number of reused bytes.
  [[nodiscard]] std::pair<void*, size_t> AllocOrReuseSlabs(
      absl::FunctionRef<void*(size_t, std::align_val_t)> alloc,
      subtle::percpu::Shift shift, int num_cpus, uint8_t shift_offset,
      uint8_t resize_offset);

  // madvise-away slab memory, pointed to by <slab_addr> of size <slab_size>.
  void MadviseAwaySlabs(void* slab_addr, size_t slab_size,
                        bool skip_nohugepage);

  // Replaces the active slabs: `prepare_slabs` allocates or reuses the new
  // slabs (returning them and the number of reused bytes, as
  // AllocOrReuseSlabs does), `resize` swaps them in while every
  // resize_[cpu].lock is held, and the old slabs are then madvised away.
  void ReplaceSlabs(absl::FunctionRef<std::pair<void*, size_t>()> prepare_slabs,
                    absl::FunctionRef<ResizeSlabsInfo(void* new_slabs)> resize);

  void SetSlabAnonVmaName(void* ptr, size_t size, bool is_drained);

  [[nodiscard]] uint8_t PartitionShift() const;

  Freelist freelist_;

  // Tracking data for each CPU's cache resizing efforts.
  ResizeInfo* resize_ = nullptr;

  // Tracks initial and maximum slab shift bounds.
  SlabShiftBounds shift_bounds_{};

  // The maximum capacity of each size class within the slab.
  std::atomic<uint16_t> max_capacity_[kNumClasses] = {0};

  // Provides a hint to StealFromOtherCache() so that we can steal from the
  // caches in a round-robin fashion.
  int next_cpu_cache_steal_ = 0;

  // Provides a hint to ResizeSizeClassesClassic() that records the last CPU for
  // which we resized size classes. We use this to resize size classes for CPUs
  // in a round-robin fashion.
  std::atomic<int> last_cpu_size_class_resize_ = 0;

  // Records the slab copy currently in use. We maintain kResizeSlabCopies
  // sets of kNumPossiblePerCpuShifts slabs. While resizing maximum size class
  // capacity, we choose a new slab from one of the copies. resize_slab_offset_
  // is an index into the copy currently in use.
  std::atomic<int> resize_slab_offset_ = 0;

  // Held for every write to ResizeInfo::capacity and for publishing or
  // retiring resize_, so that max_per_cpu_cache_size_ and the per-CPU
  // capacities change together.  Acquired before resize_[cpu].lock.
  absl::base_internal::SpinLock resize_lock_ ABSL_ACQUIRED_BEFORE(
      pageheap_lock){absl::base_internal::SCHEDULE_KERNEL_ONLY};

  // Per-core cache limit in bytes.
  std::atomic<uint64_t> max_per_cpu_cache_size_ = 0;

  ABSL_ATTRIBUTE_NO_UNIQUE_ADDRESS Forwarder forwarder_;

  // How often to (at most) check for out-of-schedule growth in the PI
  // controller. 50 ms, in the unit of Cycles32 Elapsed() ticks. We precompute
  // this so that we don't do any floating-point calculations in the non-growth
  // case. Initialized by Activate().
  uint32_t minimum_ticks_between_rate_checks_ = 0;

  DynamicSlabInfo dynamic_slab_info_{};

  // Pointers to allocations for slabs of each shift value for use in
  // ResizeSlabs. This memory is allocated on the arena, and it is nonresident
  // while not in use.
  void* slabs_by_shift_[kTotalPossibleSlabs] = {nullptr};

  // Snapshot of Parameters::capacity_pi(), taken at Activate() time.
  // We do not support changing this mid-run.
  CapacityControlMode capacity_pi_ = CapacityControlMode::kClassic;

  // Kept for /mallocz only. Only used in PI mode. Updated per-element with
  // relaxed atomics, so concurrent readers may observe a mix of intervals.
  std::array<std::atomic<float>, kNumClasses>
      max_uncapped_capacity_desire_for_stats_{};

  // The follow factor for the PI controller at zero frequency;
  // the higher this is, the closer the actual overflow rate will be
  // to desired_rate in steady state. However, increasing it will also
  // increase the leak time (tau), wasting more space in the case of
  // unresponsive size classes (classes where increasing capacity
  // does not actually reduce misses) and making completely idle classes
  // go slower towards zero.
  //
  // Increasing this towards infinity will make the PI controller behave
  // like a pure PI controller with no leak.
  static constexpr float kDC = 35.0f;
};

template <class Forwarder>
void* CpuCache<Forwarder>::Allocate(size_t size_class) {
  const size_t size = forwarder_.class_to_size(size_class);
  void* ret = AllocateFast(size_class, size);
  if (ABSL_PREDICT_TRUE(ret != nullptr)) {
    return ret;
  }
  return AllocateSlow(size_class, size);
}

template <class Forwarder>
inline ABSL_ATTRIBUTE_ALWAYS_INLINE void* CpuCache<Forwarder>::AllocateFast(
    size_t size_class, size_t size) {
  TC_ASSERT_GT(size_class, 0);
  return freelist_.Pop(size_class, size);
}

template <class Forwarder>
void CpuCache<Forwarder>::Deallocate(void* ptr, size_t size_class) {
  if (ABSL_PREDICT_FALSE(!DeallocateFast(ptr, size_class))) {
    TCMALLOC_MUSTTAIL return DeallocateSlow(ptr, size_class);
  }
}

template <class Forwarder>
inline ABSL_ATTRIBUTE_ALWAYS_INLINE bool CpuCache<Forwarder>::DeallocateFast(
    void* ptr, size_t size_class) {
  TC_ASSERT_GT(size_class, 0);
  return freelist_.Push(size_class, ptr);
}

template <class Forwarder>
void CpuCache<Forwarder>::MaybeForceSlowPath() {
  if (ABSL_PREDICT_FALSE(forwarder_.HaveHooks())) {
    freelist_.UncacheCpuSlab();
  }
}

static CpuSet FillActiveCpuMask() {
  CpuSet allowed_cpus;
  if (!allowed_cpus.GetAffinity(0)) {
    allowed_cpus.Zero();
  }

#ifdef PERCPU_USE_RSEQ
  const bool real_cpus = !subtle::percpu::UsingVirtualCpus();
#else
  const bool real_cpus = true;
#endif

  if (real_cpus) {
    return allowed_cpus;
  }

  const int virtual_cpu_count = allowed_cpus.Count();
  allowed_cpus.Zero();
  for (int cpu = 0; cpu < virtual_cpu_count; ++cpu) {
    allowed_cpus.Set(cpu);
  }
  return allowed_cpus;
}

template <class Forwarder>
inline bool CpuCache<Forwarder>::IsActive(size_t size_class) const {
  return size_class > 0 && size_class < kNumClasses &&
         !BypassCpuCache(size_class) &&
         forwarder_.class_to_size(size_class) != 0 &&
         (IsColdSizeClass(size_class) ||
          size_class < forwarder_.active_partitions() * kNumBaseClasses);
}

template <class Forwarder>
template <class Func>
inline size_t CpuCache<Forwarder>::DistributeCapacityEquallyAmongSizeClasses(
    size_t total_capacity, size_t size_class, size_t begin_range_idx,
    size_t end_range_idx, Func&& is_relevant) const {
  unsigned num_candidates = 0;
  for (int i = begin_range_idx; i < end_range_idx; ++i) {
    if (is_relevant(i)) {
      num_candidates++;
    }
  }
  size_t this_class_depth = total_capacity / num_candidates;

  // Distribute the rounding onto the first classes.
  size_t leftover_rounding = total_capacity % num_candidates;
  for (int i = begin_range_idx; i < size_class && leftover_rounding > 0; ++i) {
    if (is_relevant(i)) {
      --leftover_rounding;
    }
  }
  if (leftover_rounding > 0) {
    // This class is one of those that get an extra element from rounding.
    ++this_class_depth;
  }
  return this_class_depth;
}

template <class Forwarder>
inline size_t CpuCache<Forwarder>::MaxCapacity(size_t size_class,
                                               uint8_t shift) const {
  if (!IsActive(size_class)) {
    return 0;
  }

  int relative_shift = shift_bounds_.max_shift - shift;

  // The memory used for each per-CPU slab is the sum of:
  //   sizeof(std::atomic<int64_t>) * kNumClasses
  //   sizeof(void*) * (kSmallObjectDepth + 1) * kNumSmall
  //   sizeof(void*) * (kLargeObjectDepth + 1) * kNumLarge
  //
  // Each Size class region in the slab is preceded by one padding pointer that
  // points to itself, because prefetch instructions of invalid pointers are
  // slow. That is accounted for by the +1 for object depths.
  //
  // Small object sizes are very heavily used and need very deep caches for
  // good performance (well over 90% of malloc calls are for size_class
  // <= 10). Thus, we give them a fixed, larger capacity than the rest.
  static constexpr size_t kNumSmall = 10;
#if defined(TCMALLOC_INTERNAL_SMALL_BUT_SLOW)
  const uint16_t kSmallObjectDepth = 16 >> relative_shift;
#else
  const uint16_t kSmallObjectDepth = 2000 >> relative_shift;
#endif

  if (!IsColdSizeClass(size_class) &&
      (size_class % kNumBaseClasses) <= kNumSmall) {
    // Subtract one pointer for the guard pointer.
    return kSmallObjectDepth - 1;
  }

  // We allocate the remaining space in the slab equally among the remaining
  // large classes. If there's support for cold objects, we allocate 20%
  // of the space for them (including small cold objects), or at least
  // enough for one scaled batch (plus guard pointer) for each class;
  // otherwise, everything goes to the remaining large hot objects.
  int64_t pointers_left_in_slab =
      Freelist::GetBytesAvailable(subtle::percpu::ToShiftType(shift)) /
      sizeof(void*);

  // Subtract space used for the small classes, although we need to check them
  // one by one in case they are inactive (e.g. because they are bypassed).
  for (unsigned partition_idx = 0;
       partition_idx < forwarder_.active_partitions(); ++partition_idx) {
    for (size_t other_size_class = 1; other_size_class <= kNumSmall;
         ++other_size_class) {
      if (IsActive(other_size_class + partition_idx * kNumBaseClasses)) {
        pointers_left_in_slab -= kSmallObjectDepth;
      }
    }
  }

  // Subtract space for headers (4 bytes per class, whether activated or not).
  pointers_left_in_slab -= Freelist::GetTotalClassHeaderSize() / sizeof(void*);

  // If we end with one or more zero-capacity classes, InitSlabs() needs
  // one extra pointer for its guard pointer.
  if (!IsActive(kNumClasses - 1)) {
    --pointers_left_in_slab;
  }

  TC_CHECK_GT(pointers_left_in_slab, 0);

  size_t num_cold_classes = 0;
  size_t min_cold_capacity = 1;
  for (size_t other_size_class = kColdClassesStart;
       other_size_class < kNumClasses; ++other_size_class) {
    if (IsActive(other_size_class)) {
      ++num_cold_classes;
#ifndef TCMALLOC_INTERNAL_SMALL_BUT_SLOW
      min_cold_capacity = std::max(
          min_cold_capacity,
          forwarder_.num_objects_to_move(other_size_class) >> relative_shift);
#endif
    }
  }

  size_t pointers_for_cold_objects =
      ColdFeatureActive()
          ? std::max<size_t>(pointers_left_in_slab / 5,
                             num_cold_classes * (min_cold_capacity + 1))
          : 0;
  TC_CHECK_LT(pointers_for_cold_objects, pointers_left_in_slab);
  size_t pointers_for_large_hot_objects =
      pointers_left_in_slab - pointers_for_cold_objects;
  int capacity;
  if (IsColdSizeClass(size_class)) {
    capacity = DistributeCapacityEquallyAmongSizeClasses(
        pointers_for_cold_objects, size_class, kColdClassesStart, kNumClasses,
        [&](size_t other_size_class) { return IsActive(other_size_class); });
  } else {
    capacity = DistributeCapacityEquallyAmongSizeClasses(
        pointers_for_large_hot_objects, size_class, 0,
        forwarder_.active_partitions() * kNumBaseClasses,
        [&](size_t other_size_class) {
          return (other_size_class % kNumBaseClasses) > kNumSmall &&
                 IsActive(other_size_class);
        });
  }

  // We cannot make completely empty size classes; we could try to grow it from
  // 0 a higher value later (due to the repeated misses), which we're not ready
  // for, in particular since we'd need to also allocate a guard pointer. If
  // this check triggers, allocate less memory for the small size classes (or
  // just have fewer size classes).
  TC_CHECK_GT(capacity, 1);

  // Subtract one pointer for the guard pointer.
  return std::max(capacity - 1, 0);
}

template <class Forwarder>
inline void CpuCache<Forwarder>::CalculateMaxCapacityForAllClasses(
    int shift, std::atomic<uint16_t>* new_max_capacity) const {
#ifndef TCMALLOC_INTERNAL_SMALL_BUT_SLOW
  int relative_shift = shift_bounds_.max_shift - shift;
#endif

  for (int size_class = 0; size_class < kNumClasses; ++size_class) {
    int capacity = MaxCapacity(size_class, shift);
#ifndef TCMALLOC_INTERNAL_SMALL_BUT_SLOW
    // Check that the capacity is greater than the batch size.
    if (capacity > 0) {
      TC_CHECK_GE(capacity,
                  forwarder_.num_objects_to_move(size_class) >> relative_shift);
    }
#endif
    new_max_capacity[size_class].store(capacity, std::memory_order_relaxed);
  }
}

template <class Forwarder>
inline uint16_t CpuCache<Forwarder>::GetMaxCapacity(int size_class) const {
  return max_capacity_[size_class].load(std::memory_order_relaxed);
}

template <class Forwarder>
inline size_t CpuCache<Forwarder>::GetCapacityOfSizeClass(
    int cpu, int size_class) const {
  return freelist_.Capacity(cpu, size_class);
}

template <class Forwarder>
inline MaxCapacityFunctor CpuCache<Forwarder>::GetMaxCapacityFunctor() const {
  return {max_capacity_};
}

template <class Forwarder>
inline void CpuCache<Forwarder>::UpdateMaxCapacity(int size_class,
                                                   uint16_t cap) {
  max_capacity_[size_class].store(cap, std::memory_order_relaxed);
}

template <class Forwarder>
inline SlabShiftBounds CpuCache<Forwarder>::GetPerCpuSlabShiftBounds() const {
  return shift_bounds_;
}

template <class Forwarder>
inline size_t CpuCache<Forwarder>::GetDynamicSlabFailedBytes() const {
  return dynamic_slab_info_.madvise_failed_bytes.load(
      std::memory_order_relaxed);
}

template <class Forwarder>
void CpuCache<Forwarder>::Init() {
  max_per_cpu_cache_size_ = kMaxCpuCacheSize;
}

template <class Forwarder>
inline void CpuCache<Forwarder>::Activate() {
  int num_cpus = NumCPUs();

  shift_bounds_.initial_shift = kInitialBasePerCpuShift;
  shift_bounds_.max_shift = kMaxBasePerCpuShift;
  uint8_t per_cpu_shift = forwarder_.per_cpu_caches_dynamic_slab_enabled()
                              ? kInitialBasePerCpuShift
                              : kMaxBasePerCpuShift;

  const uint8_t partition_shift = PartitionShift();
  shift_bounds_.initial_shift += partition_shift;
  shift_bounds_.max_shift += partition_shift;
  per_cpu_shift += partition_shift;

  TC_CHECK_LE(shift_bounds_.initial_shift, shift_bounds_.max_shift);
  TC_CHECK_GE(per_cpu_shift, shift_bounds_.initial_shift);
  TC_CHECK_LE(per_cpu_shift, shift_bounds_.max_shift);
  TC_CHECK_EQ(shift_bounds_.max_shift - shift_bounds_.initial_shift + 1,
              kNumPossiblePerCpuShifts);

  // Verify that all the possible shifts will have valid max capacities.
  // We can use max_capacity_ at this point, since we are still starting up
  // and it will be overwritten with the correct values later.
  for (uint8_t shift = shift_bounds_.initial_shift;
       shift <= shift_bounds_.max_shift; ++shift) {
    CalculateMaxCapacityForAllClasses(shift, max_capacity_);
    const size_t bytes_available =
        Freelist::GetBytesAvailable(subtle::percpu::ToShiftType(shift));
    const size_t bytes_required =
        Freelist::EstimateSlabBytes(GetMaxCapacityFunctor());

    // We may make certain size classes no-ops by selecting "0" at runtime, so
    // using a compile-time calculation overestimates worst-case memory usage.
    if (ABSL_PREDICT_FALSE(bytes_required > bytes_available)) {
      TC_BUG("per-CPU memory exceeded, have %v, need %v", bytes_available,
             bytes_required);
    }
  }

  // Set the actual max capacities for the initial shift.
  CalculateMaxCapacityForAllClasses(per_cpu_shift, max_capacity_);

  ResizeInfo* resize = reinterpret_cast<ResizeInfo*>(forwarder_.AllocCpuCache(
      sizeof(ResizeInfo) * num_cpus, std::align_val_t{alignof(ResizeInfo)}));

  {
    AllocationGuardSpinLockHolder l(resize_lock_);
    capacity_pi_ = forwarder_.capacity_pi();
    const uint64_t max_cache_size = CacheLimit();

    for (int cpu = 0; cpu < num_cpus; ++cpu) {
      new (&resize[cpu]) ResizeInfo();
      resize[cpu].AddCapacity(resize_lock_, max_cache_size);
      resize[cpu].available.store(max_cache_size, std::memory_order_relaxed);
      resize[cpu].AssertAvailableWithinCapacity(resize_lock_);
    }

    resize_ = resize;
  }

  minimum_ticks_between_rate_checks_ =
      Cycles32::AsShiftedCycles(absl::Milliseconds(50), forwarder_.clock());

  auto Alloc = [&](size_t size, std::align_val_t alignment) {
    return forwarder_.AllocCpuCache(size, alignment);
  };

  void* slabs = AllocOrReuseSlabs(
                    Alloc, subtle::percpu::ToShiftType(per_cpu_shift), num_cpus,
                    ShiftOffset(per_cpu_shift, shift_bounds_.initial_shift),
                    /*resize_offset=*/0)
                    .first;
  freelist_.Init(Alloc, slabs, GetMaxCapacityFunctor(),
                 subtle::percpu::ToShiftType(per_cpu_shift));
}

template <class Forwarder>
inline CpuCache<Forwarder>::~CpuCache() {
  if (resize_ == nullptr) {
    return;
  }
  int num_cpus = NumCPUs();
  ResizeInfo* resize;
  {
    AllocationGuardSpinLockHolder l(resize_lock_);
    for (int i = 0; i < num_cpus; i++) {
      Drain(i);
    }
    resize = std::exchange(resize_, nullptr);
  }

  freelist_.Destroy(&forwarder_.Dealloc);
  for (int i = 0; i < num_cpus; ++i) {
    if (PerCpuResizeData* data = resize[i].data.load(std::memory_order_relaxed);
        data != nullptr) {
      forwarder_.Dealloc(data, sizeof(PerCpuResizeData),
                         std::align_val_t{alignof(PerCpuResizeData)});
    }
  }
  static_assert(std::is_trivially_destructible_v<decltype(*resize_)>,
                "ResizeInfo is expected to be trivially destructible");
  forwarder_.Dealloc(resize, sizeof(*resize) * num_cpus,
                     std::align_val_t{alignof(decltype(*resize_))});
}

template <class Forwarder>
inline int CpuCache<Forwarder>::FetchFromBackingCache(size_t size_class,
                                                      absl::Span<void*> batch) {
  // Make sure that the thread is registered with rseq.
  TC_ASSERT(subtle::percpu::IsFastNoInit());
  if (UseBackingShardedTransferCache(size_class)) {
    return forwarder_.sharded_transfer_cache().RemoveRange(size_class, batch);
  }
  return forwarder_.transfer_cache().RemoveRange(size_class, batch);
}

template <class Forwarder>
inline void CpuCache<Forwarder>::ReleaseToBackingCache(
    size_t size_class, absl::Span<void*> batch) {
  if (UseBackingShardedTransferCache(size_class)) {
    forwarder_.sharded_transfer_cache().InsertRange(size_class, batch);
    return;
  }

  forwarder_.transfer_cache().InsertRange(size_class, batch);
}

template <class Forwarder>
void* CpuCache<Forwarder>::AllocateSlow(size_t size_class, size_t size) {
  void* ret = AllocateSlowNoHooks(size_class, size);
  MaybeForceSlowPath();
  return ret;
}

template <class Forwarder>
void* CpuCache<Forwarder>::AllocateSlowNoHooks(size_t size_class, size_t size) {
  if (ABSL_PREDICT_FALSE(BypassCpuCache(size_class))) {
    return forwarder_.sharded_transfer_cache().Pop(size_class);
  }
  auto [cpu, cached] = CacheCpuSlab();
  if (ABSL_PREDICT_FALSE(cached)) {
    if (ABSL_PREDICT_FALSE(cpu < 0)) {
      // The cpu is stopped.
      void* ptr = nullptr;
      int r = FetchFromBackingCache(size_class, absl::MakeSpan(&ptr, 1));
#ifndef NDEBUG
      TC_ASSERT(r == 1 || ptr == nullptr);
#else
      (void)r;
#endif
      return ptr;
    }
    if (void* ret = AllocateFast(size_class, size);
        ABSL_PREDICT_FALSE(ret != nullptr)) {
      return ret;
    }
  }
  RecordCacheMissStat(cpu, true);
  return Refill(cpu, size_class);
}

// Fetch more items from the central cache, refill our local cache,
// and try to grow it if necessary.
//
// This is complicated by the fact that we can only tweak the cache on
// our current CPU and we might get migrated whenever (in fact, we
// might already have been migrated since failing to get memory...)
//
// So make sure only to make changes to one CPU's cache; at all times,
// it must be safe to find ourselves migrated (at which point we atomically
// return memory to the correct CPU.)
template <class Forwarder>
inline void* CpuCache<Forwarder>::Refill(int cpu, size_t size_class) {
  const size_t target = (capacity_pi_ == CapacityControlMode::kPI)
                            ? UpdateCapacityPI(cpu, size_class, false)
                            : UpdateCapacityClassic(cpu, size_class, false);

  // Refill target objects in batch_length batches.
  size_t total = 0;
  size_t got;
  size_t i;
  void* result = nullptr;
  void* batch[kMaxObjectsToMove];

  do {
    const size_t want = std::min(kMaxObjectsToMove, target - total);
    got = FetchFromBackingCache(size_class, absl::MakeSpan(batch, want));
    if (ABSL_PREDICT_FALSE(got == 0)) {
      break;
    }
    total += got;
    i = got;
    if (result == nullptr) {
      i--;
      result = batch[i];
    }
    if (i) {
      i -= freelist_.PushBatch(size_class, batch, i);
      if (ABSL_PREDICT_FALSE(i != 0)) {
        ReleaseToBackingCache(size_class, {batch, i});
      }
    }
  } while (got == kMaxObjectsToMove && i == 0 && total < target);
  return result;
}

template <class Forwarder>
inline bool CpuCache<Forwarder>::BypassCpuCache(size_t size_class) const {
  // We bypass per-cpu cache when sharded transfer cache is enabled for large
  // size classes (i.e. when we use the traditional configuration of the sharded
  // transfer cache).
  return forwarder_.sharded_transfer_cache().UseCacheForLargeClassesOnly() &&
         forwarder_.sharded_transfer_cache().should_use(size_class);
}

template <class Forwarder>
inline bool CpuCache<Forwarder>::UseBackingShardedTransferCache(
    size_t size_class) const {
  // We enable sharded cache as a backing cache for all size classes when
  // generic configuration is enabled and the thread is registered with rseq.
  return subtle::percpu::IsFastNoInit() &&
         forwarder_.sharded_transfer_cache().UseGenericCache() &&
         forwarder_.sharded_transfer_cache().should_use(size_class);
}

// Calculate number of objects to return/request from transfer cache.
inline size_t TargetOverflowRefillCount(size_t capacity, size_t batch_length,
                                        size_t successive) {
  // If the freelist is large and we are hitting a series of overflows or
  // underflows, return/request several batches at once. On the first overflow
  // we return 1 batch, on the second -- 2, on the third -- 4 and so on up to
  // half of the batches we have. We do this to save on the cost of hitting
  // malloc/free slow path, reduce instruction cache pollution, avoid cache
  // misses when accessing transfer/central caches, etc.
  const size_t max = (1 << std::min<uint32_t>(successive, 10)) * batch_length;
  // Aim at returning/refilling roughly half of objects.
  // Round up odd sizes, e.g. if the capacity is 3, we want to refill 2 objects.
  // Also always add 1 to the result to account for the additional object
  // we need to return to the caller on refill, or return on overflow.
  size_t target = std::min((capacity + 1) / 2 + 1, max);
  if (ABSL_PREDICT_FALSE(capacity == 1 && successive < 3)) {
    // If the capacity is 1, it's generally impossible to avoid bad behavior.
    // Consider refills (but the same stands for overflows): if we fetch an
    // additional object and put it into the cache, and the caller is doing
    // malloc/free in a loop, then we both fetched an unnecessary object and
    // we will immediately hit an overflow on the free. On the other hand
    // if we don't fetch an additional object, and the caller is allocating
    // in a loop, then we also hit underflow again on the next malloc.
    // Currently we fetch/return an additional objects only if we are hitting
    // successive underflows/overflows.
    // But note that this behavior is also easy to compromise: if the caller is
    // allocating 3 objects and then freeing 3 objects in a loop, then we always
    // do the wrong thing.
    target = 1;
  }
  TC_ASSERT_LE(target, capacity + 1);
  TC_ASSERT_NE(target, 0);
  return target;
}

template <class Forwarder>
inline size_t CpuCache<Forwarder>::UpdateCapacityClassic(int cpu,
                                                         size_t size_class,
                                                         bool overflow) {
  // Freelist size balancing strategy:
  //  - We grow a size class only on overflow/underflow.
  //  - We shrink size classes in Steal as it scans all size classes.
  //  - If overflows/underflows happen on a size class, we want to grow its
  //    capacity to at least 2 * batch_length. It enables usage of the
  //    transfer cache and leaves the list half-full after we insert/remove
  //    a batch from the transfer cache.
  //  - We increase capacity beyond 2 * batch_length only when an overflow is
  //    followed by an underflow. That's the only case when we could benefit
  //    from larger capacity -- the overflow and the underflow would collapse.
  //
  // Note: we can't understand when we have a perfectly-sized list, because for
  // a perfectly-sized list we don't hit any slow paths which looks the same as
  // inactive list. Eventually we will shrink a perfectly-sized list a bit and
  // then it will grow back. This won't happen very frequently for the most
  // important small sizes, because we will need several ticks before we shrink
  // it again. Also we will shrink it by 1, but grow by a batch. So we should
  // have lots of time until we need to grow it again.

  // We assert that the return value, target, is non-zero, so starting from an
  // initial capacity of zero means we may be populating this core for the
  // first time.
  size_t batch_length = forwarder_.num_objects_to_move(size_class);
  const size_t max_capacity = GetMaxCapacity(size_class);
  size_t capacity = freelist_.Capacity(cpu, size_class);
  if (capacity > max_capacity) {
    // The resizer thread shrunk the slab between GetMaxCapacity()
    // and Capacity(), so just abort as quickly as possible.
    // The slab in freelist_ is now obsolete and will be drained soon,
    // so there is no point in maintaining statistics or similar.
    return 1;
  }

  TC_ASSERT_EQ(capacity_pi_, CapacityControlMode::kClassic);
  PerCpuResizeData* data = resize_[cpu].data.load(std::memory_order_acquire);
  if (ABSL_PREDICT_FALSE(data == nullptr)) {
    return 1;
  }

  const bool grow_by_one = capacity < 2 * batch_length;
  uint32_t successive = 0;
  // TODO(ckennelly): Use a strongly typed enum.
  if (overflow) {
    data->last_miss[size_class].last_overflow_cycles.Update(forwarder_.clock());
  } else {
    data->last_miss[size_class].last_underflow_cycles.Update(
        forwarder_.clock());
  }
  bool grow_by_batch =
      data->state[size_class].Update(overflow, grow_by_one, &successive);
  if ((grow_by_one || grow_by_batch) && capacity != max_capacity) {
    size_t increase = 1;
    if (grow_by_batch) {
      increase = std::min(batch_length, max_capacity - capacity);
    } else if (!overflow && capacity < batch_length) {
      // On underflow we want to grow to at least batch size, because that's
      // what we want to request from transfer cache.
      increase = batch_length - capacity;
    }
#ifdef TCMALLOC_INTERNAL_LEGACY_LOCKING2
    Grow(cpu, *data, size_class, increase);
    capacity = freelist_.Capacity(cpu, size_class);
#else
    capacity += Grow(cpu, *data, size_class, increase);
#endif
  }
  // We hit the maximum capacity limit when the size class capacity is equal to
  // its maximum allowed capacity. Record a miss due to that so that we can
  // potentially grow the max capacity for this size class later.
  if (capacity == max_capacity) {
    data->classic.misses[size_class].RecordMiss(
        PerClassMissType::kMaxCapacityTotal);
  }
  return TargetOverflowRefillCount(capacity, batch_length, successive);
}

template <class Forwarder>
inline size_t CpuCache<Forwarder>::UpdateCapacityPI(int cpu, size_t size_class,
                                                    bool overflow) {
  size_t batch_length = forwarder_.num_objects_to_move(size_class);
  const size_t max_capacity = GetMaxCapacity(size_class);
  size_t capacity = freelist_.Capacity(cpu, size_class);
  if (capacity > max_capacity) {
    // The resizer thread shrunk the slab between GetMaxCapacity()
    // and Capacity(), so just abort as quickly as possible.
    // The slab in freelist_ is now obsolete and will be drained soon,
    // so there is no point in maintaining statistics or similar.
    return 1;
  }

  TC_ASSERT_EQ(capacity_pi_, CapacityControlMode::kPI);
  PerCpuResizeData* data = resize_[cpu].data.load(std::memory_order_acquire);
  if (ABSL_PREDICT_FALSE(data == nullptr)) {
    return 1;
  }

  uint32_t successive = 0;
  (void)data->state[size_class].Update(overflow, /*grow=*/false, &successive);

  // Note that we record both on under- and overflow; see comment on
  // kOverflowsTotal.
  data->pi.overflows[size_class].RecordOverflow();

  // TODO(sesse): Are these perhaps less useful in PI mode?
  if (overflow) {
    data->last_miss[size_class].last_overflow_cycles.Update(forwarder_.clock());
  } else {
    data->last_miss[size_class].last_underflow_cycles.Update(
        forwarder_.clock());
  }

  if (overflow) {
    // We only grow on overflow; there are situations where growing on underflow
    // could be worth it, but it causes increased lock contention and seems to
    // be a loss on average.
    PossiblyGrowCapacityOutOfSchedule(cpu, size_class, *data);
  }
  return TargetOverflowRefillCount(capacity, batch_length, successive);
}

// If we're having lots of overflows, it's possible that we don't want to
// wait for the two-second period of the resize thread; the demands may
// suddenly have shifted (such as if we just started our process!).
// So for growth specifically, we allow checking the rate every 50 ms;
// if it's above our target, and we have spare maximum capacity (so that
// we don't need to make a new slab), we resize that specific size class
// out-of-schedule.
template <class Forwarder>
inline void CpuCache<Forwarder>::PossiblyGrowCapacityOutOfSchedule(
    int cpu, size_t size_class,
    PerCpuResizeData& data) ABSL_NO_THREAD_SAFETY_ANALYSIS {
  TC_ASSERT_EQ(capacity_pi_, CapacityControlMode::kPI);
  size_t cur = freelist_.Capacity(cpu, size_class);
  size_t max = max_capacity_[size_class].load(std::memory_order_relaxed);
  if (cur >= max) {
    return;
  }

  // Check our rate limits before taking the lock; we don't want mutex overhead
  // without a good reason. Make sure only to read it once, in order to
  // remove TOCTTOU issues (thus the raw()).
  uint32_t last_rate_check_raw =
      data.pi.pi_capacity[size_class].last_out_of_schedule_rate_check.raw();
  if (last_rate_check_raw == 0) {
    last_rate_check_raw = data.pi.last_resize.raw();
  }
  if (last_rate_check_raw != 0) {
    uint32_t ticks_since_last_rate_check =
        Cycles32(last_rate_check_raw).Elapsed(forwarder_.clock().now());
    if (ticks_since_last_rate_check < minimum_ticks_between_rate_checks_) {
      return;
    }
  }

  AllocationGuard enforce_no_alloc;
  if (!resize_[cpu].lock.try_lock()) {
    // Another thread (most likely the background thread)
    // is using the PI controller, so skip out early.
    return;
  }
  absl::Cleanup unlock(
      [&]() ABSL_NO_THREAD_SAFETY_ANALYSIS { resize_[cpu].lock.unlock(); });

  // Reload cur and max; since we checked them outside the lock, they can
  // have been changed under us from another thread, e.g. the background thread.
  // Also, check that the CPU wasn't unpopulated in the meantime.
  cur = freelist_.Capacity(cpu, size_class);
  max = max_capacity_[size_class].load(std::memory_order_relaxed);
  if (cur >= max || !HasPopulated(cpu)) {
    return;
  }

  data.pi.pi_capacity[size_class].last_out_of_schedule_rate_check.Update(
      forwarder_.clock());

#if defined(__GLIBC__) || defined(__LLVM_LIBC__) || defined(__BIONIC__)
  // At this point, we are going to start doing floating-point operations.
  // Since we run from the free() path, we inherit the caller's floating-point
  // environment; we don't care particularly about the rounding modes etc.
  // in use, but things that can raise exceptions on pretty arbitrary operations
  // are too much for us to work around. Instead of trying to save and restore
  // the environment, we simply exit out in these situations; they should be
  // very rare.
  if (fegetexcept() & (FE_INEXACT | FE_UNDERFLOW)) {
    return;
  }
#endif

  size_t overflows = data.pi.overflows[size_class].GetIntervalOverflows();
  absl::Duration time_since_last_resize =
      data.pi.pi_capacity[size_class].last_out_of_schedule_resize
          ? data.pi.pi_capacity[size_class]
                .last_out_of_schedule_resize.AsDuration(forwarder_.clock())
          : data.pi.last_resize.AsDuration(forwarder_.clock());
  if (ABSL_PREDICT_FALSE(time_since_last_resize < absl::Milliseconds(10))) {
    // Protect against divide-by-zero and other blowup.
    // This normally should not happen here, so just to be safe.
    return;
  }
  float cur_value = data.pi.pi_capacity[size_class].cur_value;
  float desired_rate = DesiredOverflowRate(size_class);
  // Equivalent to: kDC * (rate - desired_rate) <= cur_value,
  // where rate = overflows / time_since_last_resize.
  if (kDC * overflows <= (cur_value + kDC * desired_rate) *
                             absl::ToDoubleSeconds(time_since_last_resize)) {
    // We don't need to run through the entire PI controller,
    // we're unlikely to be growing anyway. (It's not impossible, though.)
    //
    // Note that in this case, we must not call Update() on the number of
    // overflows, as we don't actually use the data for anything and don't
    // update the PI controller nor last_out_of_schedule_resize.
    return;
  }

  size_t chosen =
      ChooseCapacity(data.pi.pi_capacity[size_class], size_class, overflows,
                     desired_rate, cur, max, time_since_last_resize)
          .capacity;
  if (chosen > cur) {
    // If Grow() fails (because we switched CPUs), then that's fine;
    // the PI controller will be a bit misled until the next update,
    // but it should correct itself quickly enough.
    (void)freelist_.Grow(cpu, size_class, chosen - cur,
                         [&]() { return GetMaxCapacity(size_class); });
  }
  data.pi.pi_capacity[size_class].last_out_of_schedule_resize.Update(
      forwarder_.clock());
  data.pi.overflows[size_class].UpdateIntervalOverflows(overflows);
}

template <class Forwarder>
inline ABSL_ATTRIBUTE_ALWAYS_INLINE std::pair<int, bool>
CpuCache<Forwarder>::CacheCpuSlab() {
  auto [cpu, cached] = freelist_.CacheCpuSlab();
  if (ABSL_PREDICT_FALSE(cached) && ABSL_PREDICT_TRUE(cpu >= 0)) {
    auto& state = resize_[cpu];
    if (ABSL_PREDICT_FALSE(!state.touched.load(std::memory_order_relaxed))) {
      state.touched.store(true, std::memory_order_relaxed);
    }

    if (ABSL_PREDICT_FALSE(!state.populated.load(std::memory_order_acquire))) {
      Populate(cpu);
    }
  }
  return {cpu, cached};
}

template <class Forwarder>
ABSL_ATTRIBUTE_NOINLINE void CpuCache<Forwarder>::Populate(int cpu) {
  AllocationGuardSpinLockHolder h(resize_[cpu].lock);
  if (resize_[cpu].populated.load(std::memory_order_relaxed)) {
    return;
  }
  PerCpuResizeData* data = resize_[cpu].data.load(std::memory_order_relaxed);
  if (data == nullptr) {
    void* mem = forwarder_.AllocCpuCache(
        sizeof(PerCpuResizeData), std::align_val_t{alignof(PerCpuResizeData)});
    data = new (mem) PerCpuResizeData(capacity_pi_);
    resize_[cpu].data.store(data, std::memory_order_release);
  }
  freelist_.InitCpu(cpu, GetMaxCapacityFunctor());
  if (capacity_pi_ == CapacityControlMode::kPI) {
    data->pi.last_resize.Update(forwarder_.clock());
  }
  resize_[cpu].populated.store(true, std::memory_order_release);
}

template <class Forwarder>
#ifdef TCMALLOC_INTERNAL_LEGACY_LOCKING2
inline void
#else
inline size_t
#endif
CpuCache<Forwarder>::Grow(int cpu, PerCpuResizeData& data, size_t size_class,
                          size_t desired_increase) {
  const size_t size = forwarder_.class_to_size(size_class);
  const size_t desired_bytes = desired_increase * size;
  size_t acquired_bytes =
      subtract_at_least(&resize_[cpu].available, size, desired_bytes);
  if (acquired_bytes < desired_bytes) {
    data.classic.misses[size_class].RecordMiss(
        PerClassMissType::kCapacityTotal);
  }
  if (ABSL_PREDICT_FALSE(acquired_bytes == 0)) {
#ifdef TCMALLOC_INTERNAL_LEGACY_LOCKING2
    return;
#else
    return 0;
#endif
  }
  size_t actual_increase = acquired_bytes / size;
  TC_ASSERT_GT(actual_increase, 0);
  TC_ASSERT_LE(actual_increase, desired_increase);
  // Remember, Grow may not give us all we ask for.
  size_t increase = freelist_.Grow(cpu, size_class, actual_increase, [&]() {
    return GetMaxCapacity(size_class);
  });
  if (size_t unused = acquired_bytes - increase * size) {
    // return whatever we didn't use to the slack.
    resize_[cpu].available.fetch_add(unused, std::memory_order_relaxed);
  }
#ifndef TCMALLOC_INTERNAL_LEGACY_LOCKING2
  return increase;
#endif
}

template <class Forwarder>
inline void CpuCache<Forwarder>::TryDrainingCaches()
    ABSL_NO_THREAD_SAFETY_ANALYSIS {
  const int num_cpus = NumCPUs();

  bool any_drained = false;

  for (int cpu = 0; cpu < num_cpus; ++cpu) {
    // Nothing to drain if the cpu is not populated.
    if (!HasPopulated(cpu)) {
      continue;
    }

    uint64_t used_bytes = UsedBytes(cpu);
    uint64_t prev_used_bytes =
        resize_[cpu].drain_used_bytes.load(std::memory_order_relaxed);

    // Get drain miss and used bytes stats that were captured at the end of
    // the previous interval.
    const CpuCacheMissStats miss_stats =
        GetAndUpdateIntervalCacheMissStats(cpu, MissCount::kDrain);
    uint64_t misses =
        uint64_t{miss_stats.underflows} + uint64_t{miss_stats.overflows};

    // Drain the cache if the number of used bytes and total number of misses
    // stayed constant since the last interval.
    if (used_bytes != 0 && used_bytes == prev_used_bytes && misses == 0) {
      Drain(cpu);
      any_drained = true;
    }

    // Takes a snapshot of used bytes in the cache at the end of this interval
    // so that we can calculate if cache usage changed in the next interval.
    //
    // Drain occurs on a single thread. So, the relaxed store to used_bytes
    // is safe.
    resize_[cpu].drain_used_bytes.store(used_bytes, std::memory_order_relaxed);
  }

  if (any_drained) {
    // Hold resize_lock_ so that the available <= capacity check below reads a
    // stable capacity: SetCacheLimit and StealFromOtherCache update available
    // and capacity in separate steps, holding only resize_lock_.
    AllocationGuardSpinLockHolder l(resize_lock_);
    for (int cpu = 0; cpu < num_cpus; ++cpu) resize_[cpu].lock.lock();
    freelist_.ReleaseSlabMetadataForDrainedCpus(
        [this](int cpu) { return HasPopulated(cpu); },
        [this](int cpu) {
          // Grow occurs outside of resize_[cpu].lock and may drain capacity
          // with subtract_at_least, so available <= capacity is not strictly
          // an equality.
          if (capacity_pi_ == CapacityControlMode::kClassic) {
            TC_CHECK_LE(
                resize_[cpu].available.load(std::memory_order_relaxed),
                static_cast<int64_t>(resize_[cpu].capacity()),
                "CPU %u was not actually drained, or available is out of sync",
                cpu);
          }
          resize_[cpu].populated.store(false, std::memory_order_release);
          resize_[cpu].num_unpopulates.fetch_add(1, std::memory_order_relaxed);
        },
        [this](void* slab_addr, size_t slab_size) {
          // NOTE: Since we unpopulate the CPUs, which means they'll be
          // repopulated later before use, we don't need MADV_NOHUGEPAGE here.
          return MadviseAwaySlabs(slab_addr, slab_size,
                                  /*skip_nohugepage=*/true);
        });
    for (int cpu = 0; cpu < num_cpus; ++cpu) resize_[cpu].lock.unlock();
  }
}

template <class Forwarder>
int CpuCache<Forwarder>::GetUpdatedMaxCapacitiesClassic(
    absl::Span<std::atomic<uint16_t>> max_capacity) {
  // Collect miss stats incurred during the current resize interval for all the
  // size classes.
  const int num_cpus = NumCPUs();
  absl::FixedArray<size_t, 0> total_misses(kNumClasses, 0);
  int index = 0;
  TC_ASSERT_EQ(capacity_pi_, CapacityControlMode::kClassic);
  for (int cpu = 0; cpu < num_cpus; ++cpu) {
    index = 0;
    if (!HasPopulated(cpu)) continue;
    PerCpuResizeData* data = resize_[cpu].data.load(std::memory_order_acquire);
    if (data == nullptr) continue;
    for (size_t size_class = 0; size_class < kNumClasses; ++size_class) {
      total_misses[index] +=
          data->classic.misses[size_class].GetAndUpdateIntervalMisses(
              PerClassMissType::kMaxCapacityTotal,
              PerClassMissType::kMaxCapacityResize);

      ++index;
    }
  }

  absl::FixedArray<SizeClassMissStat> miss_stats(kNumClasses);
  index = 0;
  for (size_t size_class = 0; size_class < kNumClasses; ++size_class) {
    miss_stats[index] = SizeClassMissStat{.size_class = size_class,
                                          .misses = total_misses[index]};
    ++index;
  }

  // Sort the collected stats to record size classes with largest number of
  // misses in the last interval.
  std::sort(miss_stats.begin(), miss_stats.end(),
            [](SizeClassMissStat a, SizeClassMissStat b) {
              // In case of a conflict, prefer growing smaller size classes.
              if (a.misses == b.misses) {
                return a.size_class < b.size_class;
              }
              return a.misses > b.misses;
            });

  // Computing number of size classes to resize is a light-weight operation, but
  // resizing size classes involves stopping all per-cpu caches, and hence is a
  // heavy-weight operation. So, we try to be aggressive in the number of size
  // classes we would like to resize when we can, but perform resizing operation
  // sparingly.
  constexpr int kMaxCapacitiesToGrow = kNumClasses / 2;

  int grown = 0;

  // We try to grow size class max capacities by batch_size times the growth
  // factor. The growth factor starts with 5 times the batch size for the size
  // class that suffers the highest misses, and then gradually shrinks to 1 for
  // the size class with fifth-highest misses and onwards. There is nothing
  // interesting about this factor; it may be tuned in the future to increase or
  // decrease the aggresiveness of the growth.
  int growth_factor = 5;
  // Indices in miss_stats corresponding to the size classes we aim to grow
  // and shrink.
  int shrink_index = kNumClasses - 1;
  int relative_shift = shift_bounds_.max_shift - freelist_.GetShift();
  for (int grow_index = 0; grow_index < kNumClasses; ++grow_index) {
    // If a size class with largest misses is zero, break. Other size classes
    // should also have suffered zero misses as well.
    if (miss_stats[grow_index].misses == 0) break;

    // We grow a size class by its batch_size scaled by the size of the
    // slab (smaller slabs get smaller growth), while trying to shrink max
    // capacities of other size classes by the same amount. We shrink each
    // size classes' max capacity by its batch size too.
    const size_t size_class_to_grow = miss_stats[grow_index].size_class;
    const int to_grow = forwarder_.num_objects_to_move(size_class_to_grow);

    int target = (to_grow * growth_factor) >> relative_shift;
    if (forwarder_.fix_max_capacity_bug()) {
      target = std::max(target, 1);
    }
    int shrunk = 0;

    // Loop until we found enough capacity from other size classes, or if we run
    // out of size classes to shrink.
    while (shrink_index > grow_index && target > 0) {
      size_t size_class_to_shrink = miss_stats[shrink_index].size_class;
      int batch_size = forwarder_.num_objects_to_move(size_class_to_shrink) >>
                       relative_shift;
      if (forwarder_.fix_max_capacity_bug()) {
        batch_size = std::max(batch_size, 1);
      }
      size_t cap =
          max_capacity_[size_class_to_shrink].load(std::memory_order_relaxed);
      --shrink_index;

      // We retain at least batch_size amount of max capacity for a size
      // class.
      if (cap <= batch_size) continue;

      // Do not shrink such that max capacity falls below batch_size.
      int to_shrink;
      if (forwarder_.fix_max_capacity_bug()) {
        to_shrink = std::min<size_t>(target, cap - batch_size);
      } else {
        to_shrink = std::min(target, batch_size);
        to_shrink = std::min<size_t>(to_shrink, cap - batch_size);
      }
      if (to_shrink == 0) continue;

      max_capacity[size_class_to_shrink] -= to_shrink;
      max_capacity[size_class_to_grow] += to_shrink;

      target -= to_shrink;
      shrunk += to_shrink;
    }

    // We didn't find any size classes that may be shrunk. Break.
    if (shrunk == 0) break;

    // Update maximum capacity for the size class we intend to grow by the
    // amount we shrunk from other size classes.

    ++grown;
    growth_factor = std::max(growth_factor - 1, 1);
    // We have enough candidates to grow. Break.
    if (grown == kMaxCapacitiesToGrow) break;
  }

  return grown;
}

template <class Forwarder>
typename CpuCache<Forwarder>::GetUpdatedMaxCapacityResult
CpuCache<Forwarder>::GetUpdatedMaxCapacitiesPI(
    std::array<std::atomic<uint16_t>, kNumClasses>& max_capacity,
    const std::array<float, kNumClasses>& max_uncapped_desire,
    uint8_t per_cpu_shift) {
  const auto shift = subtle::percpu::ToShiftType(per_cpu_shift);
#ifndef TCMALLOC_INTERNAL_SMALL_BUT_SLOW
  int relative_shift = shift_bounds_.max_shift - per_cpu_shift;
#endif
  unsigned pointers_left_in_slab = (Freelist::GetBytesAvailable(shift) -
                                    Freelist::GetTotalClassHeaderSize()) /
                                   sizeof(void*);
  if (!IsActive(kNumClasses - 1)) {
    // Mirrors MaxCapacity().
    --pointers_left_in_slab;
  }
  unsigned total_available_size = pointers_left_in_slab;
  absl::FixedArray<unsigned> new_max_cap(kNumClasses);
  unsigned sum_new_max_cap = 0;

  // Step 1: Collect how much each class wants, and give at least 1 to each
  // (which costs 2, because of the guard pointer).
  for (size_t size_class = 1; size_class < kNumClasses; ++size_class) {
    if (!IsActive(size_class)) continue;
    if (forwarder_.class_to_pages(size_class).in_bytes() ==
            forwarder_.class_to_size(size_class) ||
        IsColdSizeClass(size_class)) {
      new_max_cap[size_class] = 1;
    } else {
#ifdef TCMALLOC_INTERNAL_SMALL_BUT_SLOW
      new_max_cap[size_class] = 1;
#else
      // For size classes that go through the central freelist,
      // give at least batch_size, so that we don't get a lot of
      // fragmentation in the CFL.
      new_max_cap[size_class] = std::max<unsigned>(
          forwarder_.num_objects_to_move(size_class) >> relative_shift, 1);
#endif
    }
    sum_new_max_cap += new_max_cap[size_class];
    pointers_left_in_slab -= new_max_cap[size_class] + 1;
  }

  // Step 2: Take the remaining capacity and distribute out over
  // the size classes, weighted by sqrt(want). The sqrt() is so
  // that one big size class cannot monopolize everything.
  //
  // Due to the sqrt() weighting, some classes may get more than
  // they wanted, which gives us a surplus so that we can run
  // again.
  while (pointers_left_in_slab > 0) {
    unsigned given_this_iteration = 0;
    float sum_sqrt_want = 0.0;
    for (size_t size_class = 1; size_class < kNumClasses; ++size_class) {
      if (!IsActive(size_class)) continue;
      float desire =
          std::min(max_uncapped_desire[size_class], 1e6f);  // Just for safety.
      if (new_max_cap[size_class] >= std::ceil(desire)) continue;
      sum_sqrt_want += std::sqrt(desire);
    }
    if (sum_sqrt_want == 0.0) break;
    float inv_sum_sqrt_want = 1.0 / sum_sqrt_want;
    for (size_t size_class = 1; size_class < kNumClasses; ++size_class) {
      if (!IsActive(size_class)) continue;
      float desire =
          std::min(max_uncapped_desire[size_class], 1e6f);  // Just for safety.
      if (new_max_cap[size_class] >= std::ceil(desire)) continue;
      int64_t given =
          std::min<int64_t>(int64_t(pointers_left_in_slab * std::sqrt(desire) *
                                    inv_sum_sqrt_want),
                            std::ceil(desire) - new_max_cap[size_class]);
      TC_CHECK_GE(given, 0);
      if (given > 0) {
        given_this_iteration += given;
        new_max_cap[size_class] += given;
      }
    }
    if (given_this_iteration == 0) {
      // We've converged.
      break;
    }
    TC_CHECK_GE(pointers_left_in_slab, given_this_iteration);
    pointers_left_in_slab -= given_this_iteration;
    sum_new_max_cap += given_this_iteration;
  }

  // Step 3: Hand out capacity that we have that is not wanted.
  // We do this just by extending linearly.
  int excess_capacity = pointers_left_in_slab;
  while (pointers_left_in_slab > 0) {
    unsigned given_this_iteration = 0;
    for (size_t size_class = 1; size_class < kNumClasses; ++size_class) {
      if (!IsActive(size_class)) continue;
      unsigned given =
          new_max_cap[size_class] * pointers_left_in_slab / sum_new_max_cap;
      given_this_iteration += given;
      new_max_cap[size_class] += given;
    }
    if (given_this_iteration == 0) {
      // We've converged.
      break;
    }
    pointers_left_in_slab -= given_this_iteration;
    sum_new_max_cap += given_this_iteration;
  }

  // Step 4: Hand out the roundoff, if any. Since the remaining value is likely
  // to be very low, we just do the simplest possible thing to distribute it.
  for (size_t i = 0; pointers_left_in_slab > 0; ++i) {
    size_t size_class = 1 + i % (kNumClasses - 1);
    if (!IsActive(size_class)) continue;
    ++new_max_cap[size_class];
    --pointers_left_in_slab;
  }

  // Calculate the fill grade, used for decide whether we should grow/shrink
  // the slab.
  int64_t unmet_desire = 0;
  for (size_t size_class = 1; size_class < kNumClasses; ++size_class) {
    if (!IsActive(size_class)) continue;
    float desire =
        std::min(max_uncapped_desire[size_class], 1e6f);  // Just for safety.
    if (desire > new_max_cap[size_class]) {
      unmet_desire += std::ceil(desire) - new_max_cap[size_class];
    }
  }

  float new_fill_grade =
      1.0 +
      static_cast<float>(unmet_desire - excess_capacity) / total_available_size;

  // TODO(b/584961095): Consider if we could skip any_changed if the changes are
  // small.
  bool any_changed = false;
  for (size_t size_class = 0; size_class < kNumClasses; ++size_class) {
    if (!IsActive(size_class)) continue;
    any_changed |= max_capacity[size_class].load(std::memory_order_relaxed) !=
                   new_max_cap[size_class];
    max_capacity[size_class].store(new_max_cap[size_class],
                                   std::memory_order_relaxed);
  }
  return {any_changed, new_fill_grade};
}

template <class Forwarder>
void CpuCache<Forwarder>::MadviseAwaySlabs(void* slab_addr, size_t slab_size,
                                           bool skip_nohugepage) {
  SetSlabAnonVmaName(slab_addr, slab_size, /*is_drained=*/true);
  // It is important that we do not MADV_REMOVE the memory, since file-backed
  // pages may SIGSEGV/SIGBUS if another thread sees the previous slab after
  // this point and reads it.
  //
  // TODO(b/214241843): we should be able to remove MADV_NOHUGEPAGE once the
  // kernel enables huge zero pages.
  // Note: we use bitwise OR to avoid short-circuiting.
  ErrnoRestorer errno_restorer;
  bool madvise_failed = false;
  do {
    madvise_failed =
        (skip_nohugepage ? 0 : madvise(slab_addr, slab_size, MADV_NOHUGEPAGE)) |
        madvise(slab_addr, slab_size, MADV_DONTNEED);
  } while (madvise_failed && errno == EAGAIN);

  int ret = 0;
  if (madvise_failed) {
    // Try to unlock if madvise fails the first time.
    do {
      ret = munlock(slab_addr, slab_size);
    } while (ret == -1 && errno == EAGAIN);

    do {
      madvise_failed =
          (skip_nohugepage ? 0
                           : madvise(slab_addr, slab_size, MADV_NOHUGEPAGE)) |
          madvise(slab_addr, slab_size, MADV_DONTNEED);
    } while (madvise_failed && errno == EAGAIN);
  }

  if (ret != 0 || madvise_failed) {
    dynamic_slab_info_.madvise_failed_bytes.fetch_add(
        slab_size, std::memory_order_relaxed);
  }
}

template <class Forwarder>
void CpuCache<Forwarder>::ResizeSizeClassMaxCapacitiesClassic()
    ABSL_NO_THREAD_SAFETY_ANALYSIS {
  const int num_cpus = NumCPUs();

  std::atomic<uint16_t> new_max_capacity[kNumClasses];
  for (size_t i = 0; i < kNumClasses; ++i) {
    new_max_capacity[i].store(max_capacity_[i].load(std::memory_order_relaxed),
                              std::memory_order_relaxed);
  }

  // Obtain candidates to resize for size classes within each NUMA domain. We do
  // not resize across NUMA domains.
  const int to_update =
      GetUpdatedMaxCapacitiesClassic(absl::MakeSpan(new_max_capacity));

  // Nothing to update.
  if (to_update == 0) return;

  uint8_t per_cpu_shift = freelist_.GetShift();
  const auto shift = subtle::percpu::ToShiftType(per_cpu_shift);
  const int64_t new_slabs_size =
      subtle::percpu::GetSlabsAllocSize(shift, num_cpus);
  // Account for impending allocation/reusing of new slab so that we can avoid
  // going over memory limit.
  forwarder_.ArenaUpdateAllocatedAndNonresident(new_slabs_size, 0);

  // Prepares the new slabs.  The shift is unchanged, so advance
  // resize_slab_offset_ to the other slab copy for this shift and
  // allocate or reuse it.
  auto prepare_slabs = [&] {
    uint8_t new_resize_slab_offset =
        resize_slab_offset_.load(std::memory_order_relaxed) + 1;
    if (new_resize_slab_offset >= kResizeSlabCopies) {
      new_resize_slab_offset = 0;
    }
    resize_slab_offset_.store(new_resize_slab_offset,
                              std::memory_order_relaxed);
    auto new_slabs = AllocOrReuseSlabs(
        [&](size_t size, std::align_val_t align) {
          return forwarder_.AllocReportedImpending(size, align);
        },
        shift, num_cpus,
        ShiftOffset(per_cpu_shift, shift_bounds_.initial_shift),
        new_resize_slab_offset);

    return new_slabs;
  };
  // With every resize_[cpu].lock held: stops all CPUs, publishes the
  // new capacities to max_capacity_, switches to the new slabs, then
  // drains each populated CPU's old slab to the transfer caches and
  // returns the old slabs for ReplaceSlabs to madvise away.
  auto resize_slabs = [&](void* new_slabs) {
    return freelist_.CreateNewSlabs(
        shift, new_slabs, MaxCapacityFunctor{new_max_capacity},
        [this, &new_max_capacity] {
          for (size_t i = 0; i < kNumClasses; ++i) {
            max_capacity_[i].store(
                new_max_capacity[i].load(std::memory_order_relaxed),
                std::memory_order_relaxed);
          }
        },
        [this](int cpu) {
          // Since this is called while holding all resize_ locks,
          // HasPopulated should not change.
          return HasPopulated(cpu);
        },
        DrainHandler<CpuCache>{*this, nullptr});
  };
  ReplaceSlabs(prepare_slabs, resize_slabs);
}

template <class Forwarder>
void CpuCache<Forwarder>::ResizeSizeClassMaxCapacitiesPI(
    const std::array<float, kNumClasses>& max_uncapped_desire,
    bool can_resize_slab) ABSL_NO_THREAD_SAFETY_ANALYSIS {
  uint8_t old_per_cpu_shift = freelist_.GetShift();
  uint8_t per_cpu_shift = old_per_cpu_shift;
  const int num_cpus = NumCPUs();

  std::array<std::atomic<uint16_t>, kNumClasses> new_max_capacity;
  bool all_already_sufficient = true;
  for (size_t i = 0; i < kNumClasses; ++i) {
    uint16_t old_max_capacity =
        max_capacity_[i].load(std::memory_order_relaxed);
    if (old_max_capacity < std::ceil(max_uncapped_desire[i])) {
      all_already_sufficient = false;
    }
    new_max_capacity[i].store(old_max_capacity, std::memory_order_relaxed);
  }

  // Obtain new desired max capacities within each NUMA domain. We do not resize
  // across NUMA domains.
  GetUpdatedMaxCapacityResult result = GetUpdatedMaxCapacitiesPI(
      new_max_capacity, max_uncapped_desire, per_cpu_shift);
  dynamic_slab_info_.last_fill_grade.store(result.new_fill_grade,
                                           std::memory_order_relaxed);

  // See if we want to resize the slab. If the slab is rubbing up past the
  // available space even just a little, we resize it; metadata slab space is
  // typically not what's taking up all the RAM in a system, and since we cap
  // the integrator in the PI controller, the desire can't really go up to 1.5x
  // and such in normal use anyway.
  //
  // On the flip side, we reduce if the demand is way less. We set this pretty
  // conservatively, so that we don't keep flip-flopping between sizes.
  //
  // We don't have any sort of “need to be too large three times in a row”
  // logic or similar beyond these hysteresis limits; the PI controller already
  // does smoothing over time, and we don't want to add multiple levels of
  // controllers unless we must.
  if (can_resize_slab) {
    if (result.new_fill_grade < 0.35 &&
        per_cpu_shift > shift_bounds_.initial_shift) {
      --per_cpu_shift;
    } else if (result.new_fill_grade > 1.01 &&
               per_cpu_shift < shift_bounds_.max_shift) {
      ++per_cpu_shift;
    } else {
      // Do nothing, the existing size is fine.
    }

    if (ABSL_PREDICT_FALSE(per_cpu_shift != old_per_cpu_shift)) {
      // The slab size changed, so we need to recalculate max capacities.
      for (size_t i = 0; i < kNumClasses; ++i) {
        new_max_capacity[i].store(
            max_capacity_[i].load(std::memory_order_relaxed),
            std::memory_order_relaxed);
      }
      result = GetUpdatedMaxCapacitiesPI(new_max_capacity, max_uncapped_desire,
                                         per_cpu_shift);
    }
  }

  // If we're not shrinking the slab, and all classes have sufficient max
  // capacity, don't bother changing anything. This is a tradeoff; it would
  // often be nice to adjust the limits to preempt capacity desires on their way
  // up, but especially for big servers in steady state, there is a real cost to
  // installing a new slab. The best solution would, of course, be to be able to
  // resize max capacities without stopping all CPUs.
  if (per_cpu_shift >= old_per_cpu_shift && all_already_sufficient) return;

  // Nothing to update.
  if (!result.change_desired) return;

  if (per_cpu_shift > old_per_cpu_shift) {
    dynamic_slab_info_
        .grow_count[ShiftOffset(per_cpu_shift, shift_bounds_.initial_shift)]
        .fetch_add(1, std::memory_order_relaxed);
  } else if (per_cpu_shift < old_per_cpu_shift) {
    dynamic_slab_info_
        .shrink_count[ShiftOffset(per_cpu_shift, shift_bounds_.initial_shift)]
        .fetch_add(1, std::memory_order_relaxed);
  }

  const auto shift = subtle::percpu::ToShiftType(per_cpu_shift);
  const int64_t new_slabs_size =
      subtle::percpu::GetSlabsAllocSize(shift, num_cpus);
  // Account for impending allocation/reusing of new slab so that we can avoid
  // going over memory limit.
  forwarder_.ArenaUpdateAllocatedAndNonresident(new_slabs_size, 0);

  // Prepares the new slabs.
  auto prepare_slabs = [&] {
    uint8_t new_resize_slab_offset =
        resize_slab_offset_.load(std::memory_order_relaxed);
    if (per_cpu_shift == old_per_cpu_shift) {
      // The shift is unchanged, so advance resize_slab_offset_ to the other
      // slab copy for this shift and allocate or reuse it.
      ++new_resize_slab_offset;
      if (new_resize_slab_offset >= kResizeSlabCopies) {
        new_resize_slab_offset = 0;
      }
      resize_slab_offset_.store(new_resize_slab_offset,
                                std::memory_order_relaxed);
    } else {
      // A different shift already selects a different slab within the copy
      // currently in use, so resize_slab_offset_ stays as it is.
    }
    auto new_slabs = AllocOrReuseSlabs(
        [&](size_t size, std::align_val_t align) {
          return forwarder_.AllocReportedImpending(size, align);
        },
        shift, num_cpus,
        ShiftOffset(per_cpu_shift, shift_bounds_.initial_shift),
        new_resize_slab_offset);

    return new_slabs;
  };
  // With every resize_[cpu].lock held: stops all CPUs, publishes the
  // new capacities to max_capacity_, switches to the new slabs, then
  // drains each populated CPU's old slab to the transfer caches and
  // returns the old slabs for ReplaceSlabs to madvise away.
  auto resize_slabs = [&](void* new_slabs) {
    return freelist_.CreateNewSlabs(
        shift, new_slabs, MaxCapacityFunctor{new_max_capacity.data()},
        [this, &new_max_capacity]() {
          for (size_t size_class = 0; size_class < kNumClasses; ++size_class) {
            UpdateMaxCapacity(size_class, new_max_capacity[size_class].load(
                                              std::memory_order_relaxed));
          }
        },
        [this](int cpu) {
          // Since this is called while holding all resize_ locks,
          // HasPopulated should not change.
          return HasPopulated(cpu);
        },
        DrainHandler<CpuCache>{*this, nullptr});
  };

  ReplaceSlabs(prepare_slabs, resize_slabs);
}

template <class Forwarder>
void CpuCache<Forwarder>::ReplaceSlabs(
    absl::FunctionRef<std::pair<void*, size_t>()> prepare_slabs,
    absl::FunctionRef<ResizeSlabsInfo(void* new_slabs)> resize)
    ABSL_NO_THREAD_SAFETY_ANALYSIS {
  const int num_cpus = NumCPUs();
  void* new_slabs;
  int64_t reused_bytes;
  ResizeSlabsInfo info;
#ifndef TCMALLOC_INTERNAL_LEGACY_LOCKING2
  std::tie(new_slabs, reused_bytes) = prepare_slabs();
#endif
  for (int cpu = 0; cpu < num_cpus; ++cpu) resize_[cpu].lock.lock();
  {
    // We can't allocate while holding the per-cpu spinlocks.
    AllocationGuard enforce_no_alloc;
#ifdef TCMALLOC_INTERNAL_LEGACY_LOCKING2
    std::tie(new_slabs, reused_bytes) = prepare_slabs();
#endif
    info = resize(new_slabs);
  }
  for (int cpu = 0; cpu < num_cpus; ++cpu) resize_[cpu].lock.unlock();

  MadviseAwaySlabs(info.old_slabs, info.old_slabs_size,
                   /*skip_nohugepage=*/false);
  const int64_t old_slabs_size = info.old_slabs_size;
  forwarder_.ArenaUpdateAllocatedAndNonresident(-old_slabs_size,
                                                old_slabs_size - reused_bytes);
}

template <class Forwarder>
inline void CpuCache<Forwarder>::ResizeSizeClassesClassic() {
  const int num_cpus = NumCPUs();
  // Start resizing from where we left off the last time, and resize size class
  // capacities for up to kNumCpuCachesToResize per-cpu caches.
  int cpu = last_cpu_size_class_resize_.load(std::memory_order_relaxed);
  int num_cpus_resized = 0;

  // Record the cumulative misses for the caches so that we can select the
  // size classes with the highest misses as the candidates to resize.
  for (int cpu_offset = 0; cpu_offset < num_cpus; ++cpu_offset) {
    if (++cpu >= num_cpus) {
      cpu = 0;
    }
    TC_ASSERT_GE(cpu, 0);
    TC_ASSERT_LT(cpu, num_cpus);

    // Nothing to resize if the cache is not populated.
    if (!HasPopulated(cpu)) {
      continue;
    }
    PerCpuResizeData* data = resize_[cpu].data.load(std::memory_order_acquire);
    if (data == nullptr) {
      continue;
    }

    ResizeCpuSizeClassesClassic(cpu, *data);

    // Record full stats in previous full stat counters so that we can collect
    // stats per interval.
    for (size_t size_class = 1; size_class < kNumClasses; ++size_class) {
      data->classic.misses[size_class].UpdateIntervalMisses(
          PerClassMissType::kCapacityTotal, PerClassMissType::kCapacityResize);
    }

    if (++num_cpus_resized >= kNumCpuCachesToResize) break;
  }
  // Record the cpu hint for which the size classes were resized so that we
  // can start from the subsequent cpu in the next interval.
  last_cpu_size_class_resize_.store(cpu, std::memory_order_relaxed);
}

template <class Forwarder>
inline void CpuCache<Forwarder>::ResizeSizeClassesPI(
    std::array<float, kNumClasses>& max_uncapped_desire) {
  const int num_cpus = NumCPUs();
  std::fill(max_uncapped_desire.begin(), max_uncapped_desire.end(), 0.0f);

  for (int cpu = 0; cpu < num_cpus; ++cpu) {
    // Nothing to resize if the cache is not populated.
    if (!HasPopulated(cpu)) {
      continue;
    }

    ResizeCpuSizeClassesPI(cpu, max_uncapped_desire);
  }

  for (size_t i = 0; i < kNumClasses; ++i) {
    max_uncapped_capacity_desire_for_stats_[i].store(max_uncapped_desire[i],
                                                     std::memory_order_relaxed);
  }
}

template <class Forwarder>
inline typename CpuCache<Forwarder>::DesiredCapacity
CpuCache<Forwarder>::ChooseCapacity(PIControllerCapacityState& pi_state,
                                    int size_class, size_t overflows,
                                    float desired_rate, size_t cur, size_t max,
                                    absl::Duration time_since_last_resize) {
  double delta_t = absl::ToDoubleSeconds(time_since_last_resize);
  if (ABSL_PREDICT_FALSE(delta_t < 0.01 || delta_t > 3600.0)) {
    // Protect against divide-by-zero and other blowup.
    // This can happen when called from PossiblyGrowCapacityOutOfSchedule()
    // at the same time as from the background thread (or when two grow calls
    // race), or when we get moved to a different CPU with unsynchronized TSC.
    return {cur, static_cast<float>(cur)};
  }
  float rate = float(overflows) / delta_t;

  int relative_shift = shift_bounds_.max_shift - freelist_.GetShift();
  size_t batch_length = std::clamp<size_t>(
      forwarder_.num_objects_to_move(size_class) >> relative_shift, 1, max);
  const ssize_t min = IsColdSizeClass(size_class) ? 1 : batch_length;

  // We tune the integrator gain as aggressively as we can (to make
  // the system respond as fast as possible) without risking instability
  // (oscillatory behavior) in the controller. The complete
  // derivation of the stability formula is too long to include here
  // (see the design doc), but is derived by looking at the rest of the
  // application as a constant gain + single-sample lag, with a gain
  // derived from certain assumptions about worst case (misses go down
  // with capacity as 1/C, we are at the equilibrium point with the
  // most gain). We then add some stability margin to account for
  // model deficiencies.
  //
  // Given these derivations, a gamma of at most 2.0 is required for
  // stability under the Jury criterion (assuming linearity in the
  // system). A gamma of at most 1.0 is required to get eventually
  // stable behavior under nonlinear 1/C assumptions (we can overshoot,
  // but only from one side, so the rest of the system will remain
  // monotonic). We add some more stability margin on top of that,
  // so that we are 12 dB from the Jury criterion, normally considered
  // ample.
  //
  // Note that an unstable PI controller does not mean that the
  // application will crash or other disaster, merely that the capacity
  // can fail to properly converge on its target. Also note that
  // it will be different for each size class.
  constexpr float kGamma = 0.50f;
  TC_ASSERT_NE(desired_rate, 0.0f);
  float integration_constant = std::min<float>(
      0.20f, (kGamma / absl::ToDoubleSeconds(size_class_resize_period())) *
                 (min / desired_rate));

  float cur_value = pi_state.cur_value;
  if (cur_value == 0.0f) {
    // One-time initialization, or after drains. Note that if max_capacity
    // shrunk since last iteration, we do not hit this path, but will just
    // clamp the integrator normally below. Unclamped capacity will be higher
    // than usual for this single iteration, but there's nothing fundamentally
    // undesirable about that.
    cur_value = cur;
  }

  // By definition, once we've fixed the two others. Note that for
  // the larger size classes, tau will be very large (on the order of
  // hours or even days), but there, the desired rate is so high
  // that idle classes will push the controller quickly down anyway,
  // so the leak is less important for fast decay there.
  TC_ASSERT_NE(integration_constant, 0.0f);
  float inv_tau = integration_constant * (1.0 / kDC);

  // The actual PI update step.
  float error = rate - desired_rate;
  float alpha = -std::expm1(static_cast<float>(
      -delta_t * inv_tau));  // Typically slightly above zero.
  cur_value += alpha * (kDC * error - cur_value);
  pi_state.cur_value = std::clamp<float>(cur_value, min, max);

  float unclamped_cur_value = cur_value;

  // The caller will use the unclamped value of cur_value to make sizing
  // decisions (for max capacity and the slab). However, given that we
  // clamp cur_value every iteration, this value is heavily dependent
  // on the single-step responsiveness, which is class-dependent
  // (since different classes have different controller parameters,
  // calculated above). To make behavior fair between classes,
  // we simulate a shared P=0, I=0.15 for all of them. This is
  // a bit of a hack, and it's possible that we should rely on
  // something else than this signal in the upper layers.
  //
  // We take care to keep the continuity at the max edge:
  // When error * kDC == cur_value, we have net zero change.
  // So if cur_value == max exactly, we get exactly cur_value = max
  // below, and after that, we scale linearly upwards. (We could also
  // enter this case if something else shrunk max since last iteration,
  // which is why the formula could produce less than zero.)
  if (unclamped_cur_value > max) {
    unclamped_cur_value = max + std::max(0.15f * (error - max / kDC), 0.0f);
  }

  size_t chosen =
      std::clamp<ssize_t>(std::lrintf(unclamped_cur_value), min, max);

  return {chosen, unclamped_cur_value};
}

template <class Forwarder>
void CpuCache<Forwarder>::ResizeCpuSizeClassesClassic(int cpu,
                                                      PerCpuResizeData& data) {
  TC_ASSERT_EQ(capacity_pi_, CapacityControlMode::kClassic);
  if (resize_[cpu].available.load(std::memory_order_relaxed) >=
      static_cast<int64_t>(kMaxCpuCacheSize)) {
    // We still have enough available capacity, so all size classes can just
    // grow as they see fit.
    return;
  }

  absl::FixedArray<SizeClassMissStat> miss_stats(kNumClasses - 1);
  for (size_t size_class = 1; size_class < kNumClasses; ++size_class) {
    miss_stats[size_class - 1] = SizeClassMissStat{
        .size_class = size_class,
        .misses = data.classic.misses[size_class].GetIntervalMisses(
            PerClassMissType::kCapacityTotal,
            PerClassMissType::kCapacityResize)};
  }

  // Sort the collected stats to record size classes with largest number of
  // misses in the last interval.
  std::sort(miss_stats.begin(), miss_stats.end(),
            [](SizeClassMissStat a, SizeClassMissStat b) {
              // In case of a conflict, prefer growing smaller size classes.
              if (a.misses == b.misses) {
                return a.size_class < b.size_class;
              }
              return a.misses > b.misses;
            });

  size_t num_resizes = 0;
  {
    AllocationGuardSpinLockHolder h(resize_[cpu].lock);
    if (!HasPopulated(cpu)) {
      return;
    }
    subtle::percpu::ScopedSlabCpuStop<kNumClasses> cpu_stop(freelist_, cpu);
    int64_t available = resize_[cpu].TakeAvailable();
    TC_ASSERT_GE(available, 0);
    const auto max_capacity = GetMaxCapacityFunctor();
    size_t size_classes_to_resize = 5;
    TC_ASSERT_LT(size_classes_to_resize, miss_stats.size());
    for (size_t i = 0; i < size_classes_to_resize; ++i) {
      // If a size class with largest misses is zero, break. Other size classes
      // should also have suffered zero misses as well.
      if (miss_stats[i].misses == 0) break;
      const size_t size_class_to_grow = miss_stats[i].size_class;

      // If we are already at a maximum capacity, nothing to grow.
      const ssize_t can_grow = max_capacity(size_class_to_grow) -
                               freelist_.Capacity(cpu, size_class_to_grow);
      // can_grow can be negative only if slabs were resized,
      // but since we hold resize_[cpu].lock it must not happen.
      TC_ASSERT_GE(can_grow, 0);
      if (can_grow <= 0) {
        // If one of the highest miss classes is already at the max capacity,
        // we need to try to grow more classes. Otherwise, if first 5 are at
        // max capacity, resizing will stop working.
        if (size_classes_to_resize < miss_stats.size()) {
          size_classes_to_resize++;
        }
        continue;
      }

      num_resizes++;

      size_t size = forwarder_.class_to_size(size_class_to_grow);
      // Get total bytes to steal from other size classes. We would like to grow
      // the capacity of the size class by a batch size.
      const size_t need_bytes =
          std::min<size_t>(can_grow,
                           forwarder_.num_objects_to_move(size_class_to_grow)) *
          size;
      const ssize_t to_steal_bytes =
          static_cast<ssize_t>(need_bytes) - available;
      if (to_steal_bytes > 0) {
        available += StealCapacityForSizeClassWithinCpu(
            cpu, data, {miss_stats.begin(), size_classes_to_resize},
            to_steal_bytes);
      }
      size_t capacity_acquired = std::min<size_t>(can_grow, available / size);
      if (capacity_acquired != 0) {
        size_t got = freelist_.GrowOtherCache(
            cpu, size_class_to_grow, capacity_acquired,
            [&]() { return GetMaxCapacity(size_class_to_grow); });
        available -= got * size;
      }
    }
    resize_[cpu].available.fetch_add(available, std::memory_order_relaxed);
  }
  resize_[cpu].num_size_class_resizes.fetch_add(num_resizes,
                                                std::memory_order_relaxed);
}

template <class Forwarder>
void CpuCache<Forwarder>::ResizeCpuSizeClassesPI(
    int cpu, std::array<float, kNumClasses>& max_uncapped_desire) {
  TC_ASSERT_EQ(capacity_pi_, CapacityControlMode::kPI);
  const auto max_capacity = GetMaxCapacityFunctor();

  AllocationGuardSpinLockHolder h(resize_[cpu].lock);
  if (!HasPopulated(cpu)) {
    return;
  }
  PerCpuResizeData* data = resize_[cpu].data.load(std::memory_order_relaxed);
  TC_ASSERT_NE(data, nullptr);
  if (!data->pi.last_resize) {
    // We're in a race with Populate(); we'll get information next round.
    data->pi.last_resize.Update(forwarder_.clock());
    return;
  }

  // NOTE: We make sure to snapshot the clock after taking the lock.
  // This makes sure last_resize isn't updated by another thread
  // between the snapshot and the locking (which would cause underflow
  // and a huge time_since_last_resize). Taking a snapshot is cheap,
  // so it's not a problem that it happens under the lock.
  const Clock::Snapshot clock_snap = forwarder_.clock().GetSnapshot();
  const absl::Duration time_since_last_resize =
      data->pi.last_resize.AsDuration(clock_snap);
  if (time_since_last_resize < absl::Milliseconds(10)) {
    // Protect against divide-by-zero and other blowup.
    // This normally should not happen here, so just to be safe.
    return;
  }

  size_t num_resizes = 0;
  subtle::percpu::ScopedSlabCpuStop<kNumClasses> cpu_stop(freelist_, cpu);
  for (size_t size_class = 1; size_class < kNumClasses; ++size_class) {
    if (!IsActive(size_class)) {
      continue;
    }

    PIControllerCapacityState& pi_state = data->pi.pi_capacity[size_class];
    const absl::Duration time_since_last_resize_this_class =
        pi_state.last_out_of_schedule_resize
            ? pi_state.last_out_of_schedule_resize.AsDuration(clock_snap)
            : time_since_last_resize;
    ssize_t cur = freelist_.Capacity(cpu, size_class);
    const ssize_t max = max_capacity(size_class);
    size_t overflows =
        data->pi.overflows[size_class].GetAndUpdateIntervalOverflows();

    DesiredCapacity chosen = ChooseCapacity(
        pi_state, size_class, overflows, DesiredOverflowRate(size_class), cur,
        max, time_since_last_resize_this_class);
    if (cur == 0 && overflows == 0) {
      // This size class is drained and has no activity, so keep it drained
      // so that metadata reclaim can happen; don't increase to the minimum
      // non-drained size (shifted batch_size). Of course, if there is activity
      // in _other_ classes, then the CPU as a whole cannot drained and this is
      // just a no-op.
    } else {
      max_uncapped_desire[size_class] =
          std::max(max_uncapped_desire[size_class], chosen.uncapped_desire);

      if (chosen.capacity < cur) {
        (void)freelist_.ShrinkOtherCache(
            cpu, size_class, /*len=*/cur - chosen.capacity,
            [this](size_t size_class, void** batch, size_t count) {
              // TransferCache::InsertRange() has a max of kMaxObjectsToMove,
              // so give it back in chunks.
              for (size_t i = 0; i < count; i += kMaxObjectsToMove) {
                size_t to_move = std::min(count - i, kMaxObjectsToMove);
                ReleaseToBackingCache(size_class, {batch + i, to_move});
              }
            });
        ++num_resizes;
      } else if (chosen.capacity > cur) {
        (void)freelist_.GrowOtherCache(
            cpu, size_class, /*len=*/chosen.capacity - cur,
            [&]() { return GetMaxCapacity(size_class); });
        ++num_resizes;
      }
    }
    pi_state.last_out_of_schedule_resize.Reset();
    pi_state.last_out_of_schedule_rate_check.Reset();
  }
  data->pi.last_resize.Update(forwarder_.clock());
  resize_[cpu].num_size_class_resizes.fetch_add(num_resizes,
                                                std::memory_order_relaxed);
}

template <class Forwarder>
inline void CpuCache<Forwarder>::ShuffleCpuCaches() {
  // Knobs that we can potentially tune depending on the workloads.
  constexpr double kBytesToStealPercent = 5.0;
  constexpr int kMaxNumStealCpus = 5;

  const int num_cpus = NumCPUs();
  absl::FixedArray<CpuMissStat> misses(num_cpus);

  AllocationGuardSpinLockHolder l(resize_lock_);

  // Record the cumulative misses for the caches so that we can select the
  // caches with the highest misses as the candidates to steal the cache for.
  int max_populated_cpu = -1;
  int num_populated_cpus = 0;
  for (int cpu = 0; cpu < num_cpus; ++cpu) {
    if (!HasPopulated(cpu)) {
      continue;
    }
    const CpuCacheMissStats miss_stats =
        GetIntervalCacheMissStats(cpu, MissCount::kShuffle);
    misses[num_populated_cpus] = {cpu,
                                  miss_stats.underflows + miss_stats.overflows};
    max_populated_cpu = cpu;
    ++num_populated_cpus;
  }
  if (max_populated_cpu == -1) {
    return;
  }

  // Sorts misses to identify cpus with highest misses.
  //
  // TODO(vgogte): We can potentially sort the entire misses array and use that
  // in StealFromOtherCache to determine cpus to steal from. That is, [0,
  // num_dest_cpus) may be the destination cpus and [num_dest_cpus, num_cpus)
  // may be cpus we may steal from. We can iterate through the array in a
  // descending order to steal from them. The upside of this mechanism is that
  // we would be able to do a more fair stealing, starting with cpus with lowest
  // misses. The downside of this mechanism is that we would have to sort the
  // entire misses array. This might be compute intensive on servers with high
  // number of cpus (eg. Rome, Milan). We need to investigate the compute
  // required to implement this.
  const int num_dest_cpus = std::min(num_populated_cpus, kMaxNumStealCpus);
  std::partial_sort(misses.begin(), misses.begin() + num_dest_cpus,
                    misses.begin() + num_populated_cpus,
                    [](CpuMissStat a, CpuMissStat b) {
                      if (a.misses == b.misses) {
                        return a.cpu < b.cpu;
                      }
                      return a.misses > b.misses;
                    });

  // Try to steal kBytesToStealPercent percentage of max_per_cpu_cache_size for
  // each destination cpu cache.
  size_t to_steal = kBytesToStealPercent / 100.0 * CacheLimit();
  for (int i = 0; i < num_dest_cpus; ++i) {
    if (misses[i].misses == 0) {
      break;
    }
    absl::Span<CpuMissStat> skip = {misses.begin(), static_cast<size_t>(i + 1)};
    StealFromOtherCache(misses[i].cpu, max_populated_cpu, skip, to_steal);
  }

  // Takes a snapshot of underflows and overflows at the end of this interval
  // so that we can calculate the misses that occurred in the next interval.
  for (int cpu = 0; cpu < num_cpus; ++cpu) {
    UpdateIntervalCacheMissStats(cpu, MissCount::kShuffle);
  }
}

template <class Forwarder>
inline void CpuCache<Forwarder>::StealFromOtherCache(
    int cpu, int max_populated_cpu, absl::Span<CpuMissStat> skip_cpus,
    size_t bytes) {
  constexpr double kCacheMissThreshold = 0.80;

  const CpuCacheMissStats dest_misses =
      GetIntervalCacheMissStats(cpu, MissCount::kShuffle);

  if (resize_[cpu].available.load(std::memory_order_relaxed) >=
      static_cast<int64_t>(kMaxSize)) {
    // We still have enough available capacity, so all size classes can just
    // grow as they see fit.
    return;
  }

  size_t acquired = 0;

  // We use next_cpu_cache_steal_ as a hint to start our search for cpu ids to
  // steal from so that we can iterate through the cpus in a nice round-robin
  // fashion.
  int src_cpu = next_cpu_cache_steal_;

  // We iterate through max_populate_cpus number of cpus to steal from.
  // max_populate_cpus records the max cpu id that has been populated. Note
  // that, any intermediate changes since the max_populated_cpus was measured
  // may have populated higher cpu ids, but we do not include those in the
  // search. The approximation prevents us from doing another pass through the
  // cpus to just find the latest populated cpu id.
  //
  // We break from the loop once we iterate through all the cpus once, or if the
  // total number of acquired bytes is higher than or equal to the desired bytes
  // we want to steal.
  for (int i = 0; i <= max_populated_cpu && acquired < bytes; ++i, ++src_cpu) {
    if (src_cpu > max_populated_cpu) {
      src_cpu = 0;
    }
    TC_ASSERT_LE(0, src_cpu);
    TC_ASSERT_LE(src_cpu, max_populated_cpu);

    // We do not steal from the CPUs we want to grow. Maybe we can explore
    // combining this with stealing from the same CPU later.
    bool skip = false;
    for (auto dest : skip_cpus) {
      if (src_cpu == dest.cpu) {
        skip = true;
        break;
      }
    }
    if (skip) continue;

    // We do not steal from the cache that hasn't been populated yet.
    if (!HasPopulated(src_cpu)) continue;

    // We do not steal from cache that has capacity less than our lower
    // capacity threshold.
    if (Capacity(src_cpu) < kCacheCapacityThreshold * CacheLimit()) continue;

    const CpuCacheMissStats src_misses =
        GetIntervalCacheMissStats(src_cpu, MissCount::kShuffle);

    // If underflows and overflows from the source cpu are higher, we do not
    // steal from that cache. We consider the cache as a candidate to steal from
    // only when its misses are lower than 0.8x that of the dest cache.
    if (src_misses.underflows > kCacheMissThreshold * dest_misses.underflows ||
        src_misses.overflows > kCacheMissThreshold * dest_misses.overflows)
      continue;

    // Try to steal available capacity from the target cpu, if any.
    // This is cheaper than remote slab operations.
    size_t stolen =
        subtract_at_least(&resize_[src_cpu].available, 0, bytes - acquired);
    if (stolen != 0) {
      resize_[src_cpu].SubtractCapacity(resize_lock_, stolen);
      resize_[src_cpu].AssertAvailableWithinCapacity(resize_lock_);
      acquired += stolen;
      if (acquired >= bytes) {
        continue;
      }
    }

    AllocationGuardSpinLockHolder h(resize_[src_cpu].lock);
    if (!HasPopulated(src_cpu)) {
      continue;
    }
    PerCpuResizeData* src_data =
        resize_[src_cpu].data.load(std::memory_order_relaxed);
    TC_ASSERT_NE(src_data, nullptr);
    subtle::percpu::ScopedSlabCpuStop<kNumClasses> cpu_stop(freelist_, src_cpu);
    size_t source_size_class = src_data->classic.next_steal;
    for (size_t i = 1; i < kNumClasses; ++i, ++source_size_class) {
      if (source_size_class >= kNumClasses) {
        source_size_class = 1;
      }
      if (size_t stolen =
              ShrinkOtherCache(src_cpu, *src_data, source_size_class)) {
        resize_[src_cpu].SubtractCapacity(resize_lock_, stolen);
        resize_[src_cpu].AssertAvailableWithinCapacity(resize_lock_);
        acquired += stolen;
        if (acquired >= bytes) {
          break;
        }
      }
    }
    src_data->classic.next_steal = source_size_class;
  }
  // Record the last cpu id we stole from, which would provide a hint to the
  // next time we iterate through the cpus for stealing.
  next_cpu_cache_steal_ = src_cpu;

  // Increment the capacity of the destination cpu cache by the amount of bytes
  // acquired from source caches.
  if (acquired) {
    resize_[cpu].AddCapacity(resize_lock_, acquired);
    resize_[cpu].available.fetch_add(acquired, std::memory_order_relaxed);
    resize_[cpu].AssertAvailableWithinCapacity(resize_lock_);
  }
}

template <class Forwarder>
size_t CpuCache<Forwarder>::ShrinkOtherCache(int cpu, PerCpuResizeData& data,
                                             size_t size_class) {
  TC_ASSERT(cpu >= 0 && cpu < NumCPUs(), "cpu=%d", cpu);
  TC_ASSERT(size_class >= 1 && size_class < kNumClasses);
  TC_ASSERT(resize_[cpu].lock.IsHeld());
  const size_t capacity = freelist_.Capacity(cpu, size_class);
  if (capacity == 0) {
    return 0;  // Nothing to steal.
  }

  const size_t length = freelist_.Length(cpu, size_class);
  const size_t batch_length = forwarder_.num_objects_to_move(size_class);
  size_t size = forwarder_.class_to_size(size_class);

  // Clock-like algorithm to prioritize size classes for shrinking.
  //
  // Each size class has quiescent ticks counter which is incremented as we
  // pass it, the counter is reset to 0 in UpdateCapacityClassic on grow.
  // If the counter value is 0, then we've just tried to grow the size class,
  // so it makes little sense to shrink it back. The higher counter value
  // the longer ago we grew the list and the more probable it is that
  // the full capacity is unused.
  //
  // Then, we calculate "shrinking score", the higher the score the less we
  // we want to shrink this size class. The score is considerably skewed
  // towards larger size classes: smaller classes are usually used more
  // actively and we also benefit less from shrinking smaller classes (steal
  // less capacity). Then, we also avoid shrinking full freelists as we will
  // need to evict an object and then go to the central freelist to return it.
  // Then, we also avoid shrinking freelists that are just above batch size,
  // because shrinking them will disable transfer cache.
  //
  // Finally, we shrink if the ticks counter is >= the score.
  uint32_t score = 0;
  // Note: the following numbers are based solely on intuition, common sense
  // and benchmarking results.
  if (size <= 144) {
    score = 2 + (length >= capacity) +
            (length >= batch_length && length < 2 * batch_length);
  } else if (size <= 1024) {
    score = 1 + (length >= capacity) +
            (length >= batch_length && length < 2 * batch_length);
  } else if (size <= (64 << 10)) {
    score = (length >= capacity);
  }
  if (data.state[size_class].Tick() < score) {
    return 0;
  }

  // Finally, try to shrink.
  if (!freelist_.ShrinkOtherCache(
          cpu, size_class, /*len=*/1,
          [this](size_t size_class, void** batch, size_t count) {
            TC_ASSERT_EQ(count, 1);
            ReleaseToBackingCache(size_class, {batch, count});
          })) {
    return 0;
  }
  return size;
}

template <class Forwarder>
inline size_t CpuCache<Forwarder>::StealCapacityForSizeClassWithinCpu(
    int cpu, PerCpuResizeData& data,
    absl::Span<SizeClassMissStat> dest_size_classes, size_t bytes) {
  TC_ASSERT_EQ(capacity_pi_, CapacityControlMode::kClassic);
  // Steal from other sizeclasses.  Try to go in a nice circle.
  // Complicated by sizeclasses actually being 1-indexed.
  size_t acquired = 0;
  size_t source_size_class = data.classic.next_steal;
  for (size_t i = 1; i < kNumClasses; ++i, ++source_size_class) {
    if (source_size_class >= kNumClasses) {
      source_size_class = 1;
    }
    // Decide if we want to steal source_size_class.
    // Don't shrink classes we want to grow.
    bool skip = false;
    for (auto dest : dest_size_classes) {
      if (source_size_class == dest.size_class && dest.misses != 0) {
        skip = true;
        break;
      }
    }
    if (skip) {
      continue;
    }
    acquired += ShrinkOtherCache(cpu, data, source_size_class);
    if (acquired >= bytes) {
      // can't steal any more or don't need to
      break;
    }
  }
  // update the hint
  data.classic.next_steal = source_size_class;
  return acquired;
}

template <class Forwarder>
void CpuCache<Forwarder>::DeallocateSlow(void* ptr, size_t size_class) {
  DeallocateSlowNoHooks(ptr, size_class);
  MaybeForceSlowPath();
}

template <class Forwarder>
void CpuCache<Forwarder>::DeallocateSlowNoHooks(void* ptr, size_t size_class) {
  if (ABSL_PREDICT_FALSE(BypassCpuCache(size_class))) {
    return forwarder_.sharded_transfer_cache().Push(size_class, ptr);
  }
  auto [cpu, cached] = CacheCpuSlab();
  if (ABSL_PREDICT_FALSE(cached)) {
    if (ABSL_PREDICT_FALSE(cpu < 0)) {
      // The cpu is stopped.
      return ReleaseToBackingCache(size_class, {&ptr, 1});
    }
    if (ABSL_PREDICT_FALSE(DeallocateFast(ptr, size_class))) {
      return;
    }
  }
  RecordCacheMissStat(cpu, false);
  const size_t target = (capacity_pi_ == CapacityControlMode::kPI)
                            ? UpdateCapacityPI(cpu, size_class, true)
                            : UpdateCapacityClassic(cpu, size_class, true);
  size_t total = 0;
  size_t count = 1;
  void* batch[kMaxObjectsToMove];
  batch[0] = ptr;
  do {
    size_t want = std::min(kMaxObjectsToMove, target - total);
    if (count < want) {
      count += freelist_.PopBatch(size_class, batch + count, want - count);
    }
    if (ABSL_PREDICT_FALSE(!count)) break;

    total += count;
    ReleaseToBackingCache(size_class, absl::Span<void*>(batch, count));
    if (count != kMaxObjectsToMove) break;
    count = 0;
  } while (total < target);
}

template <class Forwarder>
inline uint64_t CpuCache<Forwarder>::Allocated(int target_cpu) const {
  TC_ASSERT_GE(target_cpu, 0);
  if (!HasPopulated(target_cpu)) {
    return 0;
  }

  uint64_t total = 0;
  for (int size_class = 1; size_class < kNumClasses; size_class++) {
    int size = forwarder_.class_to_size(size_class);
    total += size * freelist_.Capacity(target_cpu, size_class);
  }
  return total;
}

template <class Forwarder>
inline uint64_t CpuCache<Forwarder>::UsedBytes(int target_cpu) const {
  TC_ASSERT_GE(target_cpu, 0);
  if (!HasPopulated(target_cpu)) {
    return 0;
  }

  uint64_t total = 0;
  for (int size_class = 1; size_class < kNumClasses; size_class++) {
    int size = forwarder_.class_to_size(size_class);
    total += size * freelist_.Length(target_cpu, size_class);
  }
  return total;
}

template <class Forwarder>
inline bool CpuCache<Forwarder>::HasPopulated(int target_cpu) const {
  TC_ASSERT_GE(target_cpu, 0);
  TC_ASSERT_LT(target_cpu, NumCPUs());
  return resize_[target_cpu].populated.load(std::memory_order_relaxed);
}

template <class Forwarder>
inline PerCPUMetadataState CpuCache<Forwarder>::MetadataMemoryUsage() const {
  return freelist_.MetadataMemoryUsage();
}

template <class Forwarder>
inline uint64_t CpuCache<Forwarder>::TotalUsedBytes() const {
  uint64_t total = 0;
  for (int cpu = 0, num_cpus = NumCPUs(); cpu < num_cpus; ++cpu) {
    total += UsedBytes(cpu);
  }
  return total;
}

template <class Forwarder>
inline uint64_t CpuCache<Forwarder>::TotalObjectsOfClass(
    size_t size_class) const {
  TC_ASSERT_LT(size_class, kNumClasses);
  uint64_t total_objects = 0;
  if (size_class > 0) {
    for (int cpu = 0, n = NumCPUs(); cpu < n; cpu++) {
      if (!HasPopulated(cpu)) {
        continue;
      }
      total_objects += freelist_.Length(cpu, size_class);
    }
  }
  return total_objects;
}

template <class Forwarder>
inline uint64_t CpuCache<Forwarder>::Unallocated(int cpu) const {
  return std::max<int64_t>(
      0, resize_[cpu].available.load(std::memory_order_relaxed));
}

template <class Forwarder>
inline uint64_t CpuCache<Forwarder>::Capacity(int cpu) const {
  return resize_[cpu].capacity();
}

template <class Forwarder>
inline uint64_t CpuCache<Forwarder>::CacheLimit() const {
  return max_per_cpu_cache_size_.load(std::memory_order_relaxed);
}

template <class Forwarder>
inline void CpuCache<Forwarder>::SetCacheLimit(uint64_t v) {
  if (v > std::numeric_limits<int64_t>::max()) {
    return;
  }

  AllocationGuardSpinLockHolder l(resize_lock_);
  if (capacity_pi_ == CapacityControlMode::kPI) {
    // The PI controller does not use cache limits.
    return;
  }
  const uint64_t prev =
      max_per_cpu_cache_size_.exchange(v, std::memory_order_relaxed);
  if (resize_ == nullptr || prev == v) {
    return;
  }

  const int num_cpus = NumCPUs();
  if (prev < v) {
    const size_t delta = v - prev;
    for (int cpu = 0; cpu < num_cpus; ++cpu) {
      resize_[cpu].AddCapacity(resize_lock_, delta);
      resize_[cpu].available.fetch_add(delta, std::memory_order_relaxed);
      resize_[cpu].AssertAvailableWithinCapacity(resize_lock_);
    }
    return;
  }

  // Shrinking resets every CPU to exactly v, discarding any redistribution by
  // ShuffleCpuCaches: CPUs below v are topped up, and CPUs above v give up the
  // excess, draining when their unallocated bytes do not cover it.
  for (int cpu = 0; cpu < num_cpus; ++cpu) {
    const size_t capacity = resize_[cpu].capacity();
    if (capacity < v) {
      const size_t delta = v - capacity;
      resize_[cpu].AddCapacity(resize_lock_, delta);
      resize_[cpu].available.fetch_add(delta, std::memory_order_relaxed);
      resize_[cpu].AssertAvailableWithinCapacity(resize_lock_);
      continue;
    } else if (capacity == v) {
      continue;
    }
    const size_t delta = capacity - v;
    // Reclaim unallocated capacity lock-free when slack covers delta.  Taking
    // from available before capacity keeps available <= capacity for readers
    // outside resize_lock_; capacity = available + allocated over-counts by
    // delta until SubtractCapacity, as it does in StealFromOtherCache.
    if (subtract_at_least(&resize_[cpu].available, delta, delta) == delta) {
      resize_[cpu].SubtractCapacity(resize_lock_, delta);
      resize_[cpu].AssertAvailableWithinCapacity(resize_lock_);
      continue;
    }

    AllocationGuardSpinLockHolder h(resize_[cpu].lock);
    // Retry under the lock in case ResizeCpuSizeClasses temporarily held
    // available at 0; otherwise drain the CPU to reclaim allocated capacity.
    if (subtract_at_least(&resize_[cpu].available, delta, delta) < delta) {
      // Subtract delta before draining so available is at most v when Drain
      // restarts the CPU; available may be negative while DrainLocksHeld or an
      // in-flight Grow() returns its bytes.
      resize_[cpu].available.fetch_sub(delta, std::memory_order_relaxed);
      DrainLocksHeld(resize_[cpu].lock, cpu);
    }
    resize_[cpu].SubtractCapacity(resize_lock_, delta);
    resize_[cpu].AssertAvailableWithinCapacity(resize_lock_);
  }
}

template <class CpuCache>
struct DrainHandler {
  void operator()(int cpu, size_t size_class, void** batch, size_t count,
                  size_t cap) const {
    const size_t size = cache.forwarder_.class_to_size(size_class);
    const size_t batch_length =
        cache.forwarder_.num_objects_to_move(size_class);
    if (bytes != nullptr) *bytes += count * size;
    if (cache.capacity_pi_ == CapacityControlMode::kPI) {
      // Reset the PI controller.
      typename CpuCache::PerCpuResizeData* data =
          cache.resize_[cpu].data.load(std::memory_order_relaxed);
      TC_ASSERT_NE(data, nullptr);
      typename CpuCache::PIControllerCapacityState& state =
          data->pi.pi_capacity[size_class];
      state.cur_value = 0.0f;
      state.last_out_of_schedule_resize.Reset();
      state.last_out_of_schedule_rate_check.Reset();
    } else {
      TC_ASSERT_EQ(cache.capacity_pi_, CapacityControlMode::kClassic);
      // Drain resets capacity to 0, so return the allocated capacity to that
      // CPU's slack.
      cache.resize_[cpu].available.fetch_add(cap * size,
                                             std::memory_order_relaxed);
    }
    for (size_t i = 0; i < count; i += batch_length) {
      size_t n = std::min(batch_length, count - i);
      cache.ReleaseToBackingCache(size_class, absl::Span<void*>(batch + i, n));
    }
  }

  CpuCache& cache;
  uint64_t* bytes;
};

template <class Forwarder>
inline uint64_t CpuCache<Forwarder>::Drain(int cpu) {
  if (ABSL_PREDICT_FALSE(cpu < 0 || cpu >= NumCPUs())) {
    return 0;
  }
  AllocationGuardSpinLockHolder h(resize_[cpu].lock);
  return DrainLocksHeld(resize_[cpu].lock, cpu);
}

template <class Forwarder>
inline uint64_t CpuCache<Forwarder>::DrainLocksHeld(
    absl::base_internal::SpinLock& cpu_lock, int cpu) {
  TC_ASSERT_EQ(&cpu_lock, &resize_[cpu].lock);

  // If we haven't populated this core, freelist_.Drain() will touch the memory
  // (for writing) as part of its locking process.  Avoid faulting new pages as
  // part of a release process.
  if (!HasPopulated(cpu)) {
    return 0;
  }

  uint64_t bytes = 0;
  freelist_.Drain(cpu, DrainHandler<CpuCache>{*this, &bytes});

  // Record that the drain occurred for this CPU.
  resize_[cpu].num_drains.store(
      resize_[cpu].num_drains.load(std::memory_order_relaxed) + 1,
      std::memory_order_relaxed);
  // Resetting the whole array of last miss timestamps is infrequent on idle
  // CPUs; it prevents 32-bit cycle counter epoch exhaustion if no longer
  // updated when idle.
  PerCpuResizeData* data = resize_[cpu].data.load(std::memory_order_relaxed);
  TC_ASSERT_NE(data, nullptr);
  for (int size_class = 0; size_class < kNumClasses; ++size_class) {
    data->last_miss[size_class].last_overflow_cycles.Reset();
    data->last_miss[size_class].last_underflow_cycles.Reset();
  }

  return bytes;
}
template <class Forwarder>
inline uint64_t CpuCache<Forwarder>::GetNumResizes(int cpu) const {
  return resize_[cpu].num_size_class_resizes.load(std::memory_order_relaxed);
}

template <class Forwarder>
inline uint64_t CpuCache<Forwarder>::GetNumResizes() const {
  uint64_t resizes = 0;
  const int num_cpus = NumCPUs();
  for (int cpu = 0; cpu < num_cpus; ++cpu)
    resizes +=
        resize_[cpu].num_size_class_resizes.load(std::memory_order_relaxed);
  return resizes;
}

template <class Forwarder>
inline uint64_t CpuCache<Forwarder>::GetNumDrains(int cpu) const {
  return resize_[cpu].num_drains.load(std::memory_order_relaxed);
}

template <class Forwarder>
inline uint64_t CpuCache<Forwarder>::GetNumDrains() const {
  uint64_t drains = 0;
  const int num_cpus = NumCPUs();
  for (int cpu = 0; cpu < num_cpus; ++cpu)
    drains += resize_[cpu].num_drains.load(std::memory_order_relaxed);
  return drains;
}

template <class Forwarder>
inline uint64_t CpuCache<Forwarder>::GetNumUnpopulates(int cpu) const {
  return resize_[cpu].num_unpopulates.load(std::memory_order_relaxed);
}

template <class Forwarder>
inline uint64_t CpuCache<Forwarder>::GetNumUnpopulates() const {
  uint64_t drains = 0;
  const int num_cpus = NumCPUs();
  for (int cpu = 0; cpu < num_cpus; ++cpu)
    drains += resize_[cpu].num_unpopulates.load(std::memory_order_relaxed);
  return drains;
}

template <class Forwarder>
inline int CpuCache<Forwarder>::CountTouchedCpus() const {
  if (resize_ == nullptr) return 0;
  int count = 0;
  const int num_cpus = NumCPUs();
  for (int cpu = 0; cpu < num_cpus; ++cpu) {
    if (resize_[cpu].touched.load(std::memory_order_relaxed)) {
      count++;
    }
  }
  return count;
}

template <class Forwarder>
inline int CpuCache<Forwarder>::MaxTouchedCpu() const {
  if (resize_ == nullptr) return 0;
  const int num_cpus = NumCPUs();
  for (int cpu = num_cpus - 1; cpu >= 0; --cpu) {
    if (resize_[cpu].touched.load(std::memory_order_relaxed)) {
      return cpu + 1;
    }
  }
  return 0;
}

template <class Forwarder>
inline void CpuCache<Forwarder>::ClearTouchedCpus() {
  if (resize_ == nullptr) return;
  const int num_cpus = NumCPUs();
  for (int cpu = 0; cpu < num_cpus; ++cpu) {
    resize_[cpu].touched.store(false, std::memory_order_relaxed);
  }
}

// Names the anonymous VMA for a CpuCache slab region [ptr, ptr + size).
//
// VMA labels indicate the slab status and hugepage boundary alignment:
// - Base label:
//   - "tcmalloc_cpu_slab_<suffix>" for active/allocated slabs.
//   - "tcmalloc_cpu_slab_drained_<suffix>" for slabs that have been drained /
//     madvised away and are at rest.
// - Alignment suffix:
//   Ranges are rounded up from below and down from above to kHugePageSize
//   boundaries to avoid fragmenting transparent hugepage coverage:
//   - "_exact": Exact alignment (neither bound required rounding).
//   - "_up": Lower bound was unaligned and rounded up.
//   - "_down": Upper bound was unaligned and rounded down.
//   - "_both": Both lower and upper bounds were unaligned and rounded.
template <class Forwarder>
inline void CpuCache<Forwarder>::SetSlabAnonVmaName(void* ptr, size_t size,
                                                    bool is_drained) {
  if (ptr == nullptr || size == 0) return;

  uintptr_t start = reinterpret_cast<uintptr_t>(ptr);
  if (start > UINTPTR_MAX - kHugePageSize + 1) return;
  uintptr_t end = start + size;

  uintptr_t rounded_start =
      system_allocator_internal::RoundUp(start, kHugePageSize);
  uintptr_t rounded_end =
      system_allocator_internal::RoundDown(end, kHugePageSize);

  if (rounded_end <= rounded_start) {
    return;
  }

  bool rounded_up = (rounded_start > start);
  bool rounded_down = (rounded_end < end);

  absl::string_view drained = is_drained ? "_drained" : "";
  absl::string_view suffix;
  if (rounded_up && rounded_down) {
    suffix = "both";
  } else if (rounded_up) {
    suffix = "up";
  } else if (rounded_down) {
    suffix = "down";
  } else {
    suffix = "exact";
  }

  char buf[64];
  int ret = absl::SNPrintF(buf, sizeof(buf), "tcmalloc_cpu_slab%s_%s", drained,
                           suffix);
  TC_CHECK_LT(ret, sizeof(buf));

  absl::string_view name(buf, ret);
  forwarder_.SetAnonVmaName(reinterpret_cast<void*>(rounded_start),
                            rounded_end - rounded_start, name);
}

template <class Forwarder>
inline std::pair<void*, size_t> CpuCache<Forwarder>::AllocOrReuseSlabs(
    absl::FunctionRef<void*(size_t, std::align_val_t)> alloc,
    subtle::percpu::Shift shift, int num_cpus, uint8_t shift_offset,
    uint8_t resize_offset) {
  TC_ASSERT_LT(resize_offset, kResizeSlabCopies);
  TC_ASSERT_LT(shift_offset, kNumPossiblePerCpuShifts);
  int slab_offset = kNumPossiblePerCpuShifts * resize_offset + shift_offset;
  TC_ASSERT_LT(slab_offset, kTotalPossibleSlabs);
  void*& reused_slabs = slabs_by_shift_[slab_offset];
  const size_t size = GetSlabsAllocSize(shift, num_cpus);
  const bool can_reuse = reused_slabs != nullptr;
  if (can_reuse) {
    // Enable huge pages for reused slabs.
    // TODO(b/214241843): we should be able to remove this once the kernel
    // enables huge zero pages.
    ErrnoRestorer errno_restorer;
    madvise(reused_slabs, size, MADV_HUGEPAGE);
  } else {
    reused_slabs = alloc(size, subtle::percpu::SlabAlignment(shift));
    // MSan does not see writes in assembly.
    ANNOTATE_MEMORY_IS_INITIALIZED(reused_slabs, size);
  }
  SetSlabAnonVmaName(reused_slabs, size, /*is_drained=*/false);
  return {reused_slabs, can_reuse ? size : 0};
}

template <class Forwarder>
inline typename CpuCache<Forwarder>::DynamicSlabResize
CpuCache<Forwarder>::ShouldResizeSlab() {
  const int num_cpus = NumCPUs();
  CpuCacheMissStats total_misses{};
  for (int cpu = 0; cpu < num_cpus; ++cpu) {
    total_misses +=
        GetAndUpdateIntervalCacheMissStats(cpu, MissCount::kSlabResize);
  }

  // As a simple heuristic, we decide to grow if the total number of overflows
  // is large compared to total number of underflows during the growth period.
  // If the slab size was infinite, we would expect 0 overflows. If the slab
  // size was 0, we would expect approximately equal numbers of underflows and
  // overflows.
  // Increase counts by 1 during comparison so that we can still compare the
  // ratio to the threshold when underflows is zero.
  if (total_misses.overflows + 1 >
      (total_misses.underflows + 1) *
          forwarder_.per_cpu_caches_dynamic_slab_grow_threshold()) {
    return DynamicSlabResize::kGrow;
  } else if (total_misses.overflows <
             total_misses.underflows *
                 forwarder_.per_cpu_caches_dynamic_slab_shrink_threshold()) {
    return DynamicSlabResize::kShrink;
  }

  return DynamicSlabResize::kNoop;
}

template <class Forwarder>
void CpuCache<Forwarder>::ResizeSlabIfNeeded() ABSL_NO_THREAD_SAFETY_ANALYSIS {
  uint8_t per_cpu_shift = freelist_.GetShift();

  const int num_cpus = NumCPUs();
  const DynamicSlabResize resize = ShouldResizeSlab();

  if (resize == DynamicSlabResize::kGrow) {
    if (per_cpu_shift == shift_bounds_.max_shift) return;
    ++per_cpu_shift;
    dynamic_slab_info_
        .grow_count[ShiftOffset(per_cpu_shift, shift_bounds_.initial_shift)]
        .fetch_add(1, std::memory_order_relaxed);
  } else if (resize == DynamicSlabResize::kShrink) {
    if (per_cpu_shift == shift_bounds_.initial_shift) return;
    --per_cpu_shift;
    dynamic_slab_info_
        .shrink_count[ShiftOffset(per_cpu_shift, shift_bounds_.initial_shift)]
        .fetch_add(1, std::memory_order_relaxed);
  } else {
    return;
  }

  const auto new_shift = subtle::percpu::ToShiftType(per_cpu_shift);
  const int64_t new_slabs_size =
      subtle::percpu::GetSlabsAllocSize(new_shift, num_cpus);
  // Account for impending allocation/reusing of new slab so that we can avoid
  // going over memory limit.
  forwarder_.ArenaUpdateAllocatedAndNonresident(new_slabs_size, 0);

  // Since the slab size is changing, the old max capacity won't
  // make sense anymore; calculate new for the new size, so that
  // the callback in CreateNewSlabs() gets the correct new ones.
  // Note that this erases any learned information from the
  // previous size, but we resize slabs so rarely that it shouldn't
  // be a big problem. Also note that we cannot modify max_capacity_
  // at this point, since the CPUs are only stopped by CreateNewSlabs().
  std::atomic<uint16_t> new_max_capacity[kNumClasses] = {0};
  CalculateMaxCapacityForAllClasses(per_cpu_shift, new_max_capacity);

  // Prepares the new slabs for new_shift.  A different shift already
  // selects a different slab within the copy currently in use, so
  // resize_slab_offset_ stays as it is.
  auto prepare_slabs = [&] {
    const uint8_t resize_offset =
        resize_slab_offset_.load(std::memory_order_relaxed);
    return AllocOrReuseSlabs(
        [&](size_t size, std::align_val_t align) {
          return forwarder_.AllocReportedImpending(size, align);
        },
        new_shift, num_cpus,
        ShiftOffset(per_cpu_shift, shift_bounds_.initial_shift), resize_offset);
  };
  // With every resize_[cpu].lock held: stops all CPUs, switches to
  // new_shift and the new slabs, installs the capacities computed for
  // the new shift into max_capacity_, then drains each populated CPU's
  // old slab to the transfer caches and returns the old slabs for
  // ReplaceSlabs to madvise away.
  auto resize_slabs = [&](void* new_slabs) {
    return freelist_.CreateNewSlabs(
        new_shift, new_slabs, MaxCapacityFunctor{new_max_capacity},
        [this, &new_max_capacity] {
          for (size_t i = 0; i < kNumClasses; ++i) {
            max_capacity_[i].store(
                new_max_capacity[i].load(std::memory_order_relaxed),
                std::memory_order_relaxed);
          }
        },
        [this](int cpu) { return HasPopulated(cpu); },
        DrainHandler<CpuCache>{*this, nullptr});
  };
  ReplaceSlabs(prepare_slabs, resize_slabs);
}

template <class Forwarder>
inline void CpuCache<Forwarder>::RecordCacheMissStat(const int cpu,
                                                     const bool is_alloc) {
  MissCounts& misses =
      is_alloc ? resize_[cpu].underflows : resize_[cpu].overflows;
  auto& c = misses[MissCount::kTotal];
  c.store(c.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
}

template <class Forwarder>
inline typename CpuCache<Forwarder>::CpuCacheMissStats
CpuCache<Forwarder>::GetTotalCacheMissStats(int cpu) const {
  CpuCacheMissStats stats;
  stats.underflows = resize_[cpu].underflows[MissCount::kTotal].load(
      std::memory_order_relaxed);
  stats.overflows =
      resize_[cpu].overflows[MissCount::kTotal].load(std::memory_order_relaxed);
  return stats;
}

template <class Forwarder>
inline typename CpuCache<Forwarder>::CpuCacheMissStats
CpuCache<Forwarder>::GetTotalCacheMissStats() const {
  CpuCacheMissStats stats;
  const int num_cpus = NumCPUs();
  for (int cpu = 0; cpu < num_cpus; ++cpu) stats += GetTotalCacheMissStats(cpu);
  return stats;
}

template <class Forwarder>
inline typename CpuCache<Forwarder>::CpuCacheMissStats
CpuCache<Forwarder>::GetIntervalCacheMissStats(int cpu,
                                               MissCount miss_count) const {
  TC_ASSERT_NE(miss_count, MissCount::kTotal);
  TC_ASSERT_LT(miss_count, MissCount::kNumCounts);
  const auto get_safe_miss_diff = [miss_count](MissCounts& misses) {
    const size_t total_misses =
        misses[MissCount::kTotal].load(std::memory_order_relaxed);
    const size_t interval_misses =
        misses[miss_count].load(std::memory_order_relaxed);
    // In case of a size_t overflow, we wrap around to 0.
    return total_misses > interval_misses ? total_misses - interval_misses : 0;
  };
  return {get_safe_miss_diff(resize_[cpu].underflows),
          get_safe_miss_diff(resize_[cpu].overflows)};
}

template <class Forwarder>
void CpuCache<Forwarder>::UpdateIntervalCacheMissStats(int cpu,
                                                       MissCount miss_count) {
  CpuCacheMissStats total_stats = GetTotalCacheMissStats(cpu);
  // Takes a snapshot of misses at the end of this interval so that we can
  // calculate the misses that occurred in the next interval.
  //
  // Interval updates occur on a single thread so relaxed stores to interval
  // miss stats are safe.
  resize_[cpu].underflows[miss_count].store(total_stats.underflows,
                                            std::memory_order_relaxed);
  resize_[cpu].overflows[miss_count].store(total_stats.overflows,
                                           std::memory_order_relaxed);
}

template <class Forwarder>
inline typename CpuCache<Forwarder>::CpuCacheMissStats
CpuCache<Forwarder>::GetAndUpdateIntervalCacheMissStats(int cpu,
                                                        MissCount miss_count) {
  // Note: it's possible for cache misses to occur between these two calls, but
  // there's likely to be few of them so we don't handle them specially.
  CpuCacheMissStats interval_stats = GetIntervalCacheMissStats(cpu, miss_count);
  UpdateIntervalCacheMissStats(cpu, miss_count);
  return interval_stats;
}

template <class Forwarder>
size_t CpuCache<Forwarder>::GetIntervalSizeClassMisses(
    int cpu, size_t size_class, PerClassMissType total_type,
    PerClassMissType interval_type) {
  PerCpuResizeData* data = resize_[cpu].data.load(std::memory_order_acquire);
  if (data == nullptr) {
    return 0;
  }
  if (capacity_pi_ == CapacityControlMode::kPI) {
    if (total_type == PerClassMissType::kOverflowsTotal &&
        interval_type == PerClassMissType::kOverflowsResize) {
      return data->pi.overflows[size_class].GetIntervalOverflows();
    }
    // PI mode does not track max-capacity misses.
    return 0;
  }
  return data->classic.misses[size_class].GetIntervalMisses(total_type,
                                                            interval_type);
}

template <class Forwarder>
inline typename CpuCache<Forwarder>::SizeClassCapacityStats
CpuCache<Forwarder>::GetSizeClassCapacityStats(size_t size_class) const {
  SizeClassCapacityStats stats;
  int num_populated = 0;
  // We use a local variable here, instead of directly updating min_capacity in
  // SizeClassCapacityStats struct to make sure we do not end up with SIZE_MAX
  // in stats.min_capacity when num_populated is equal to zero.
  size_t min_capacity = SIZE_MAX;
  const Clock::Snapshot clock_snap = forwarder_.clock().GetSnapshot();

  // Scan through all per-CPU caches and calculate minimum, average and maximum
  // capacities for the size class <size_class> across all the populated caches.
  for (int cpu = 0, num_cpus = NumCPUs(); cpu < num_cpus; ++cpu) {
    // We do not include stats for non-populated cpus in our average.
    if (!HasPopulated(cpu)) {
      continue;
    }
    const PerCpuResizeData* data =
        resize_[cpu].data.load(std::memory_order_acquire);
    if (data == nullptr) {
      continue;
    }

    ++num_populated;

    const LastMiss& last_miss = data->last_miss[size_class];

    size_t cap = freelist_.Capacity(cpu, size_class);
    stats.max_capacity = std::max(stats.max_capacity, cap);
    min_capacity = std::min(min_capacity, cap);
    stats.avg_capacity += cap;

    if (capacity_pi_ == CapacityControlMode::kPI) {
      stats.overflows_underflows +=
          data->pi.overflows[size_class].GetIntervalOverflows();
    }

    const uint32_t last_underflow_raw = last_miss.last_underflow_cycles.raw();
    const uint32_t last_overflow_raw = last_miss.last_overflow_cycles.raw();
    if (last_underflow_raw == 0 || last_overflow_raw == 0) {
      // Don't consider the underflow/overflow time on this CPU if it is
      // uninitialized (e.g. recently drained or never missed).
      continue;
    }

    if (cap == 0) {
      // Or if the capacity is empty.  We may simply not be allocating this size
      // class.
      continue;
    }

    const absl::Duration last_underflow =
        Cycles32(last_underflow_raw).AsDuration(clock_snap);
    const absl::Duration last_overflow =
        Cycles32(last_overflow_raw).AsDuration(clock_snap);

    if (last_overflow < stats.min_last_overflow) {
      stats.min_last_overflow = last_overflow;
      stats.min_last_overflow_cpu_id = cpu;
    }
    if (last_overflow > stats.max_last_overflow) {
      stats.max_last_overflow = last_overflow;
      stats.max_last_overflow_cpu_id = cpu;
    }
    if (last_underflow < stats.min_last_underflow) {
      stats.min_last_underflow = last_underflow;
      stats.min_last_underflow_cpu_id = cpu;
    }
    if (last_underflow > stats.max_last_underflow) {
      stats.max_last_underflow = last_underflow;
      stats.max_last_underflow_cpu_id = cpu;
    }
    if (capacity_pi_ == CapacityControlMode::kClassic) {
      stats.max_capacity_misses +=
          data->classic.misses[size_class].GetIntervalMisses(
              PerClassMissType::kMaxCapacityTotal,
              PerClassMissType::kMaxCapacityResize);
    }
  }
  if (num_populated > 0) {
    stats.avg_capacity /= num_populated;
    stats.min_capacity = min_capacity;
  }
  return stats;
}

template <class Forwarder>
inline void CpuCache<Forwarder>::Print(Printer& out) const {
  out.printf("------------------------------------------------\n");
  out.printf("Bytes in per-CPU caches (per cpu limit: %u bytes)\n",
             CacheLimit());
  out.printf("------------------------------------------------\n");

  const CpuSet allowed_cpus = FillActiveCpuMask();
  const int num_cpus = NumCPUs();

  for (int cpu = 0; cpu < num_cpus; ++cpu) {
    static constexpr double MiB = 1048576.0;

    uint64_t rbytes = UsedBytes(cpu);
    bool populated = HasPopulated(cpu);
    uint64_t unallocated = Unallocated(cpu);
    out.printf(
        "cpu %3d: %12u"
        " bytes (%7.1f MiB) with"
        "%12u bytes unallocated %s%s\n",
        cpu, rbytes, rbytes / MiB, unallocated,
        allowed_cpus.IsSet(cpu) ? " active" : "",
        populated ? " populated" : "");
  }

  out.printf("------------------------------------------------\n");
  out.printf("Size class capacity statistics in per-cpu caches\n");
  out.printf("------------------------------------------------\n");

  for (int size_class = 1; size_class < kNumClasses; ++size_class) {
    SizeClassCapacityStats stats = GetSizeClassCapacityStats(size_class);
    out.printf(
        "class %3d [ %8zu bytes ] : "
        "%6zu (minimum), %7.1f (average), %6zu (maximum), ",
        size_class, forwarder_.class_to_size(size_class), stats.min_capacity,
        stats.avg_capacity, stats.max_capacity);

    if (capacity_pi_ == CapacityControlMode::kPI) {
      out.printf(
          "%.3f (maximum desired), %6zu maximum allowed capacity, "
          "over-/underflows %8zu, ",
          max_uncapped_capacity_desire_for_stats_[size_class].load(
              std::memory_order_relaxed),
          GetMaxCapacity(size_class), stats.overflows_underflows);
    } else {
      TC_ASSERT_EQ(capacity_pi_, CapacityControlMode::kClassic);
      out.printf(
          "%6zu maximum allowed capacity, maximum capacity misses %8zu, ",
          GetMaxCapacity(size_class), stats.max_capacity_misses);
    }

    out.printf(
        "(underflow: [%d us CPU %d, %d us CPU %d]; "
        "overflow [%d us CPU %d, %d us CPU %d]\n",
        absl::ToInt64Microseconds(stats.min_last_underflow),
        stats.min_last_underflow_cpu_id,
        absl::ToInt64Microseconds(stats.max_last_underflow),
        stats.max_last_underflow_cpu_id,
        absl::ToInt64Microseconds(stats.min_last_overflow),
        stats.min_last_overflow_cpu_id,
        absl::ToInt64Microseconds(stats.max_last_overflow),
        stats.max_last_overflow_cpu_id);
  }

  out.printf("------------------------------------------------\n");
  out.printf("Number of per-CPU cache underflows, overflows, and drains\n");
  out.printf("------------------------------------------------\n");
  const auto print_miss_stats = [&out](CpuCacheMissStats miss_stats,
                                       uint64_t drains, uint64_t resizes) {
    out.printf(
        "%12u underflows,"
        "%12u overflows, overflows / underflows: %5.2f, "
        "%12u drains (reclaims),"
        "%12u resizes\n",
        miss_stats.underflows, miss_stats.overflows,
        safe_div(miss_stats.overflows, miss_stats.underflows), drains, resizes);
  };
  out.printf("Total  :");
  print_miss_stats(GetTotalCacheMissStats(), GetNumDrains(), GetNumResizes());
  for (int cpu = 0; cpu < num_cpus; ++cpu) {
    out.printf("cpu %3d:", cpu);
    print_miss_stats(GetTotalCacheMissStats(cpu), GetNumDrains(cpu),
                     GetNumResizes(cpu));
  }

  out.printf("------------------------------------------------\n");
  out.printf("Per-CPU cache slab resizing info:\n");
  out.printf("------------------------------------------------\n");
  uint8_t current_shift = freelist_.GetShift();
  out.printf("Current shift: %3d (slab size: %4d KiB)\n", current_shift,
             (1 << current_shift) / 1024);
  for (int shift = 0; shift < kNumPossiblePerCpuShifts; ++shift) {
    out.printf("shift %3d:", shift + shift_bounds_.initial_shift);
    out.printf(
        "%12u growths, %12u shrinkages\n",
        dynamic_slab_info_.grow_count[shift].load(std::memory_order_relaxed),
        dynamic_slab_info_.shrink_count[shift].load(std::memory_order_relaxed));
  }
  out.printf(
      "%12u bytes for which MADVISE_DONTNEED failed\n",
      dynamic_slab_info_.madvise_failed_bytes.load(std::memory_order_relaxed));

  if (capacity_pi_ == CapacityControlMode::kPI) {
    out.printf(
        "Last per-CPU slab fill grade: %.3f\n",
        dynamic_slab_info_.last_fill_grade.load(std::memory_order_relaxed));
  }
}

template <class Forwarder>
inline void CpuCache<Forwarder>::PrintInPbtxt(PbtxtRegion& region) const {
  const CpuSet allowed_cpus = FillActiveCpuMask();

  int total_populated = 0;
  for (int cpu = 0, num_cpus = NumCPUs(); cpu < num_cpus; ++cpu) {
    PbtxtRegion entry = region.CreateSubRegion("cpu_cache");
    uint64_t rbytes = UsedBytes(cpu);
    bool populated = HasPopulated(cpu);
    total_populated += populated;
    uint64_t unallocated = Unallocated(cpu);
    CpuCacheMissStats miss_stats = GetTotalCacheMissStats(cpu);
    uint64_t drains = GetNumDrains(cpu);
    uint64_t resizes = GetNumResizes(cpu);
    entry.PrintI64("cpu", cpu);
    entry.PrintI64("used", rbytes);
    entry.PrintI64("unused", unallocated);
    entry.PrintBool("active", allowed_cpus.IsSet(cpu));
    entry.PrintBool("populated", populated);
    entry.PrintI64("underflows", miss_stats.underflows);
    entry.PrintI64("overflows", miss_stats.overflows);
    // Name kept for backward compatibility.
    entry.PrintI64("reclaims", drains);
    entry.PrintI64("size_class_resizes", resizes);
  }

  // Record size class capacity statistics.
  for (int size_class = 1; size_class < kNumClasses; ++size_class) {
    SizeClassCapacityStats stats = GetSizeClassCapacityStats(size_class);
    PbtxtRegion entry = region.CreateSubRegion("size_class_capacity");
    entry.PrintI64("sizeclass", forwarder_.class_to_size(size_class));
    entry.PrintI64("min_capacity", stats.min_capacity);
    entry.PrintDouble("avg_capacity", stats.avg_capacity);
    entry.PrintI64("max_capacity", stats.max_capacity);
    if (capacity_pi_ == CapacityControlMode::kPI) {
      entry.PrintDouble(
          "max_uncapped_capacity_desire",
          max_uncapped_capacity_desire_for_stats_[size_class].load(
              std::memory_order_relaxed));
    }
    entry.PrintI64("max_allowed_capacity", GetMaxCapacity(size_class));

    entry.PrintI64("min_last_underflow_ns",
                   absl::ToInt64Nanoseconds(stats.min_last_underflow));
    entry.PrintI64("max_last_underflow_ns",
                   absl::ToInt64Nanoseconds(stats.max_last_underflow));
    entry.PrintI64("min_last_overflow_ns",
                   absl::ToInt64Nanoseconds(stats.min_last_overflow));
    entry.PrintI64("max_last_overflow_ns",
                   absl::ToInt64Nanoseconds(stats.max_last_overflow));
    if (capacity_pi_ == CapacityControlMode::kPI) {
      entry.PrintI64("overflows_underflows", stats.overflows_underflows);
    } else {
      TC_ASSERT_EQ(capacity_pi_, CapacityControlMode::kClassic);
      entry.PrintI64("max_capacity_misses", stats.max_capacity_misses);
    }
  }

  // Record dynamic slab statistics.
  region.PrintI64("dynamic_per_cpu_slab_size", 1 << freelist_.GetShift());
  for (int shift = 0; shift < kNumPossiblePerCpuShifts; ++shift) {
    PbtxtRegion entry = region.CreateSubRegion("dynamic_slab");
    entry.PrintI64("shift", shift + shift_bounds_.initial_shift);
    entry.PrintI64("grow_count", dynamic_slab_info_.grow_count[shift].load(
                                     std::memory_order_relaxed));
    entry.PrintI64("shrink_count", dynamic_slab_info_.shrink_count[shift].load(
                                       std::memory_order_relaxed));
    if (capacity_pi_ == CapacityControlMode::kPI) {
      entry.PrintDouble(
          "last_fill_grade",
          dynamic_slab_info_.last_fill_grade.load(std::memory_order_relaxed));
    }
  }
  region.PrintI64(
      "dynamic_slab_madvise_failed_bytes",
      dynamic_slab_info_.madvise_failed_bytes.load(std::memory_order_relaxed));

  region.PrintI64("cpu_caches_touched", CountTouchedCpus());
  region.PrintI64("max_cpu_cache_touched", MaxTouchedCpu());
  region.PrintI64("cpu_caches_populated", total_populated);
}

template <class Forwarder>
inline uint8_t CpuCache<Forwarder>::PartitionShift() const {
  TC_ASSERT(!(forwarder_.numa_topology().numa_aware() &&
              forwarder_.multiple_non_numa_partitions()),
            "NUMA-awareness should never be enabled with non-NUMA partitions.");
  if (forwarder_.active_partitions() > 1) {
    return absl::bit_width(forwarder_.active_partitions() - 1);
  }
  return 0;
}

template <class Forwarder>
inline bool CpuCache<Forwarder>::PerClassState::Update(bool overflow, bool grow,
                                                       uint32_t* successive) {
  int32_t raw = state_.load(std::memory_order_relaxed);
  State state;
  memcpy(&state, &raw, sizeof(state));
  const bool overflow_then_underflow = !overflow && state.overflow;
  grow |= overflow_then_underflow;
  // Reset quiescent ticks for Steal clock algorithm if we are going to grow.
  State new_state;
  new_state.overflow = overflow;
  new_state.quiescent_ticks = grow ? 0 : state.quiescent_ticks;
  new_state.successive = overflow == state.overflow ? state.successive + 1 : 0;
  memcpy(&raw, &new_state, sizeof(raw));
  state_.store(raw, std::memory_order_relaxed);
  *successive = new_state.successive;
  return overflow_then_underflow;
}

template <class Forwarder>
inline uint32_t CpuCache<Forwarder>::PerClassState::Tick() {
  int32_t raw = state_.load(std::memory_order_relaxed);
  State state;
  memcpy(&state, &raw, sizeof(state));
  state.quiescent_ticks++;
  memcpy(&raw, &state, sizeof(raw));
  state_.store(raw, std::memory_order_relaxed);
  return state.quiescent_ticks - 1;
}

template <class Forwarder>
inline void CpuCache<Forwarder>::ClassicPerClassMissCounts::RecordMiss(
    PerClassMissType type) {
  TC_ASSERT_LT(type, PerClassMissType::kNumTypes);
  auto& c = misses[static_cast<size_t>(type)];
  c.store(c.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
}

template <class Forwarder>
inline size_t CpuCache<Forwarder>::ClassicPerClassMissCounts::GetTotalMisses(
    PerClassMissType type) const {
  TC_ASSERT_LT(type, PerClassMissType::kNumTypes);
  return misses[static_cast<size_t>(type)].load(std::memory_order_relaxed);
}

template <class Forwarder>
inline size_t
CpuCache<Forwarder>::ClassicPerClassMissCounts::GetAndUpdateIntervalMisses(
    PerClassMissType total_type, PerClassMissType interval_type) {
  TC_ASSERT_LT(total_type, PerClassMissType::kNumTypes);
  TC_ASSERT_LT(interval_type, PerClassMissType::kNumTypes);

  const size_t total_misses =
      misses[static_cast<size_t>(total_type)].load(std::memory_order_relaxed);
  const size_t interval_misses =
      misses[static_cast<size_t>(interval_type)].load(
          std::memory_order_relaxed);
  misses[static_cast<size_t>(interval_type)].store(total_misses,
                                                   std::memory_order_relaxed);
  // In case of a size_t overflow, we wrap around to 0.
  return total_misses > interval_misses ? total_misses - interval_misses : 0;
}

template <class Forwarder>
inline size_t CpuCache<Forwarder>::ClassicPerClassMissCounts::GetIntervalMisses(
    PerClassMissType total_type, PerClassMissType interval_type) const {
  TC_ASSERT_LT(total_type, PerClassMissType::kNumTypes);
  TC_ASSERT_LT(interval_type, PerClassMissType::kNumTypes);

  const size_t total_misses =
      misses[static_cast<size_t>(total_type)].load(std::memory_order_relaxed);
  const size_t interval_misses =
      misses[static_cast<size_t>(interval_type)].load(
          std::memory_order_relaxed);
  // In case of a size_t overflow, we wrap around to 0.
  return total_misses > interval_misses ? total_misses - interval_misses : 0;
}

template <class Forwarder>
void CpuCache<Forwarder>::ClassicPerClassMissCounts::UpdateIntervalMisses(
    PerClassMissType total_type, PerClassMissType interval_type) {
  TC_ASSERT_LT(interval_type, PerClassMissType::kNumTypes);
  const size_t total_misses = GetTotalMisses(total_type);
  // Takes a snapshot of misses at the end of this interval so that we can
  // calculate the misses that occurred in the next interval.
  //
  // Interval updates occur on a single thread so relaxed stores to interval
  // miss stats are safe.
  misses[static_cast<size_t>(interval_type)].store(total_misses,
                                                   std::memory_order_relaxed);
}

template <class Forwarder>
inline void CpuCache<Forwarder>::PIPerClassMissCounts::RecordOverflow() {
  total.store(total.load(std::memory_order_relaxed) + 1,
              std::memory_order_relaxed);
}

template <class Forwarder>
inline size_t CpuCache<Forwarder>::PIPerClassMissCounts::GetIntervalOverflows()
    const {
  const size_t total_misses = total.load(std::memory_order_relaxed);
  const size_t interval_misses = resize.load(std::memory_order_relaxed);
  // In case of a size_t overflow, we wrap around to 0.
  return total_misses > interval_misses ? total_misses - interval_misses : 0;
}

template <class Forwarder>
inline size_t
CpuCache<Forwarder>::PIPerClassMissCounts::GetAndUpdateIntervalOverflows() {
  const size_t total_misses = total.load(std::memory_order_relaxed);
  const size_t interval_misses = resize.load(std::memory_order_relaxed);
  resize.store(total_misses, std::memory_order_relaxed);
  // In case of a size_t overflow, we wrap around to 0.
  return total_misses > interval_misses ? total_misses - interval_misses : 0;
}

template <class Forwarder>
inline void CpuCache<Forwarder>::PIPerClassMissCounts::UpdateIntervalOverflows(
    size_t interval_misses) {
  resize.fetch_add(interval_misses, std::memory_order_relaxed);
}

template <typename State>
inline bool UsePerCpuCache(State& state) {
  // We expect a fast path of per-CPU caches being active and the thread being
  // registered with rseq.
  if (ABSL_PREDICT_FALSE(!state.CpuCacheActive())) {
    return false;
  }

  if (ABSL_PREDICT_TRUE(subtle::percpu::IsFastNoInit())) {
    return true;
  }

  // When rseq is not registered, use this transition edge to shutdown the
  // thread cache for this thread.
  //
  // We call IsFast() on every non-fastpath'd malloc or free since IsFast() has
  // the side-effect of initializing the per-thread state needed for "unsafe"
  // per-cpu operations in case this is the first time a new thread is calling
  // into tcmalloc.
  //
  // If the per-CPU cache for a thread is not initialized, we push ourselves
  // onto the slow path until this occurs.  See fast_alloc's use of
  // TryRecordAllocationFast.
  if (ABSL_PREDICT_TRUE(subtle::percpu::IsFast())) {
    MallocExtension_Internal_MarkThreadIdle();
    return true;
  }

  return false;
}

}  // namespace tcmalloc_internal
}  // namespace tcmalloc
GOOGLE_MALLOC_SECTION_END
#endif  // TCMALLOC_CPU_CACHE_H_

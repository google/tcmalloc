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

#ifndef TCMALLOC_INTERNAL_PERCPU_TCMALLOC_H_
#define TCMALLOC_INTERNAL_PERCPU_TCMALLOC_H_

#if defined(__linux__)
#include <linux/param.h>
#else
#include <sys/param.h>
#endif
#include <sys/mman.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <new>
#include <utility>

#include "absl/base/attributes.h"
#include "absl/base/casts.h"
#include "absl/base/dynamic_annotations.h"
#include "absl/base/internal/cycleclock.h"
#include "absl/base/optimization.h"
#include "absl/functional/function_ref.h"
#include "absl/numeric/bits.h"
#include "tcmalloc/internal/delay_injection.h"
#include "tcmalloc/internal/is_aligned_to.h"
#include "tcmalloc/internal/logging.h"
#include "tcmalloc/internal/mincore.h"
#include "tcmalloc/internal/optimization.h"
#include "tcmalloc/internal/pause.h"
#include "tcmalloc/internal/percpu.h"
#include "tcmalloc/internal/prefetch.h"
#include "tcmalloc/internal/sysinfo.h"

#if defined(__GNUC__) && !defined(__clang__) && defined(__x86_64__)
// Work around https://gcc.gnu.org/bugzilla/show_bug.cgi?id=125526
// by force-loading the address of the thread-local rseq_cs_addr into
// a register instead of giving it as a "m" constraint.
//
// TODO: Remove this when GCC releases a fixed version.
#define TCMALLOC_INTERNAL_PERCPU_USE_TLS_WORKAROUND 1
#else
#define TCMALLOC_INTERNAL_PERCPU_USE_TLS_WORKAROUND 0
#endif

#ifndef TCMALLOC_INTERNAL_WRITE_PREFETCH
#define TCMALLOC_INTERNAL_WRITE_PREFETCH 1
#endif

GOOGLE_MALLOC_SECTION_BEGIN
namespace tcmalloc {
namespace tcmalloc_internal {

struct PerCPUMetadataState {
  size_t virtual_size;
  size_t resident_size;
};

struct ResizeSlabsInfo {
  void* old_slabs;
  size_t old_slabs_size;
};

namespace subtle {
namespace percpu {

enum class Shift : uint8_t;
[[nodiscard]] constexpr uint8_t ToUint8(Shift shift) {
  return static_cast<uint8_t>(shift);
}
[[nodiscard]] constexpr Shift ToShiftType(size_t shift) {
  TC_ASSERT_EQ(ToUint8(static_cast<Shift>(shift)), shift);
  return static_cast<Shift>(shift);
}

// The allocation size for the slabs array.
[[nodiscard]] inline size_t GetSlabsAllocSize(Shift shift, int num_cpus) {
  return static_cast<size_t>(num_cpus) << ToUint8(shift);
}

// Since we lazily initialize our slab, we expect it to be mmap'd and not
// resident.  We align it to the slab size so that it is easier to make
// entire hugepages nonresident when we get to clearing out metadata
// from drained CPUs.
[[nodiscard]] constexpr std::align_val_t SlabAlignment(Shift shift) {
  constexpr std::align_val_t kPhysicalPageAlign{EXEC_PAGESIZE};
  return std::max(std::align_val_t{size_t{1} << ToUint8(shift)},
                  kPhysicalPageAlign);
}

// Tcmalloc slab for per-cpu caching mode.
// Conceptually it is equivalent to an array of NumClasses PerCpuSlab's,
// and in fallback implementation it is implemented that way. But optimized
// implementation uses more compact layout and provides faster operations.
//
// Methods of this type must only be used in threads where it is known that the
// percpu primitives are available and percpu::IsFast() has previously returned
// 'true'.
template <size_t NumClasses>
class TcmallocSlab {
 public:
  using DrainHandler = absl::FunctionRef<void(
      int cpu, size_t size_class, void** batch, size_t size, size_t cap)>;
  using ShrinkHandler =
      absl::FunctionRef<void(size_t size_class, void** batch, size_t size)>;

  // We use a single continuous region of memory for all slabs on all CPUs.
  // This region is split into NumCPUs regions of a power-of-2 size
  // (32/64/128/256/512k).
  // First NumClasses words of each CPU region are occupied by slab
  // headers (Header struct). The remaining memory contain slab arrays.
  // struct Slabs {
  //  std::atomic<int32_t> header[NumClasses];
  //  void* mem[];
  // };

  constexpr TcmallocSlab() = default;

  // Init must be called before any other methods.
  // <slabs> is memory for the slabs with size corresponding to <shift>.
  // <capacity> callback returns max capacity for size class <size_class>.
  // <shift> indicates the number of bits to shift the CPU ID in order to
  //     obtain the location of the per-CPU slab.
  //
  // Initial capacity is 0 for all slabs.
  void Init(absl::FunctionRef<void*(size_t, std::align_val_t)> alloc,
            void* slabs, absl::FunctionRef<size_t(size_t)> capacity,
            Shift shift);

  void InitSlabs(void* slabs, Shift shift,
                 absl::FunctionRef<size_t(size_t)> max_capacity);

  // Lazily initializes the slab for a specific cpu.
  // <capacity> callback returns max capacity for size class <size_class>.
  //
  // Prior to InitCpu being called on a particular `cpu`, non-const operations
  // other than Push/Pop/PushBatch/PopBatch are invalid.
  void InitCpu(int cpu, absl::FunctionRef<size_t(size_t)> capacity);

  // Creates new slabs, either to grow/shrink them, change max capacities,
  // or both. Returns a pointer to old slabs to be madvised away along with
  // the size of the old slabs and the number of bytes that were reused.
  // The old data and capacities are moved to the new slab, to the extent
  // allowed by the new max capacities.
  //
  // <max_capacity> should return the new maximum capacity for the given size
  //   class, regardless of whether <commit_new_capacities> has been called
  //   or not.
  // <commit_new_capacities> callback is called with the CPUs stopped,
  //   allowing the caller to persist the new max capacities without
  //   other CPUs interfering.
  // <populated> returns whether the corresponding CPU has been populated.
  // <drain_handler> callback drains the old slab.
  //
  // Caller must ensure that there are no concurrent calls to InitCpu,
  // ShrinkOtherCache, or Drain.
  [[nodiscard]] ResizeSlabsInfo CreateNewSlabs(
      Shift new_shift, void* new_slabs,
      absl::FunctionRef<size_t(size_t)> max_capacity,
      absl::FunctionRef<void()> commit_new_capacities,
      absl::FunctionRef<bool(size_t)> populated, DrainHandler drain_handler);

  struct InPlaceResizeStatistics {
    // Always 1 from TcmallocSlab, but CpuCache wants to aggregate
    // many of them.
    uint64_t num_in_place_resizes = 0;

    // Total number of operations that were planned (and presumably
    // executed in one form or the other).
    uint64_t num_operations_planned = 0;

    // Number of operations that we could do without fencing anything
    // since they were pure expands.
    uint64_t num_concurrent_operations_due_to_expand = 0;

    // Similar, because their old max capacity was zero (which usually
    // also means that the new max capacity is zero).
    uint64_t num_concurrent_operations_due_to_zero_old_max_cap = 0;

    // Number of FenceAllCpu() calls we made (should be on the order of
    // one for each operation planned).
    uint64_t num_fences = 0;

    // Number of times we had to run fencing again because we were unlucky
    // with exchange() racing with the rseq step.
    uint64_t num_fences_repeated_due_to_race = 0;

    // Number of times we had to stop CPUs because we were even more unlucky
    // with racing with a read-modify-write operation. Can only happen on
    // x86-64.
    uint64_t num_cpu_stops_due_to_race = 0;

    // Number of times we had to run a drain while one or more CPUs were
    // stopped, because our on-stack pointer list was not large enough.
    uint64_t num_drains_while_stopped = 0;

    // Number of times we ran a drain after CPUs were started again
    // (i.e., concurrently with normal operations).
    uint64_t num_drains_while_running = 0;

    void Add(const InPlaceResizeStatistics& other) {
      num_in_place_resizes += other.num_in_place_resizes;
      num_operations_planned += other.num_operations_planned;
      num_concurrent_operations_due_to_expand +=
          other.num_concurrent_operations_due_to_expand;
      num_concurrent_operations_due_to_zero_old_max_cap +=
          other.num_concurrent_operations_due_to_zero_old_max_cap;
      num_fences += other.num_fences;
      num_fences_repeated_due_to_race += other.num_fences_repeated_due_to_race;
      num_cpu_stops_due_to_race += other.num_cpu_stops_due_to_race;
      num_drains_while_stopped += other.num_drains_while_stopped;
      num_drains_while_running += other.num_drains_while_running;
    }
  };

  // Changes max capacities without allocating a new slab or stopping the CPUs
  // entirely. It stops one size class at a time (by pointing it to the special
  // zero-length locked slot), moves the freelist around as needed, restarts
  // the class and then goes to the next one. This makes it ideally completely
  // wait-free (other CPUs only need to wait, or go to the TC/CFL, if they
  // allocate/deallocate from the specific size class that is being worked on),
  // although each size class change requires one membarrier() (which involves
  // an IPI), so it still has some impact, but usually less than a full
  // ReplaceSlabs().
  //
  // Cannot change the slab size. Returns statistics that may be useful
  // for monitoring.
  InPlaceResizeStatistics ResizeMaxCapacitiesInPlace(
      absl::FunctionRef<size_t(size_t)> old_max_capacity,
      absl::FunctionRef<size_t(size_t)> new_max_capacity,
      absl::FunctionRef<void()> lock_cpus,
      absl::FunctionRef<void()> unlock_cpus,
      absl::FunctionRef<void(size_t, size_t)> set_new_max_capacity,
      absl::FunctionRef<void(int, size_t, size_t)> release_capacity,
      absl::FunctionRef<bool(size_t)> populated, ShrinkHandler shrink_handler);

  // Exposed for tests.
  struct InPlaceMove {
    // Which size class to move.
    uint16_t size_class;

    // Whether to write the begin mark (SetBeginMark()) one slot before
    // the new start of the freelist. Normally, we want this; however,
    // if the mark is shared with some other list (this means that one or
    // both must be a zero-size list), the marker would already be in a place
    // and we could write to that slot while it was read from. This would
    // be harmless in practice (writing the same value that was already there),
    // but strictly speaking UB, and sanitizers would trip on it. So if
    // the mark is already there, we set this to false and skip the problem.
    bool write_begin_mark;
  };
  [[nodiscard]] static unsigned PlanInPlaceMaxCapacityResize(
      absl::FunctionRef<size_t(size_t)> old_max_capacity,
      absl::FunctionRef<size_t(size_t)> new_max_capacity,
      const std::atomic<uint16_t>* old_begins,
      const std::array<uint16_t, NumClasses>& new_begins,
      std::array<InPlaceMove, NumClasses>& plan);

  // For tests. Returns the freed slabs pointer.
  void* Destroy(absl::FunctionRef<void(void*, size_t, std::align_val_t)> free);

  // Number of elements in cpu/size_class slab.
  [[nodiscard]] size_t Length(int cpu, size_t size_class) const;

  // Number of elements (currently) allowed in cpu/size_class slab.
  [[nodiscard]] size_t Capacity(int cpu, size_t size_class) const;

  // If running on cpu, increment the cpu/size_class slab's capacity to no
  // greater than min(capacity+len, max_capacity(<shift>)) and return the
  // increment applied. Otherwise return 0.
  // <max_capacity> is a callback that takes the current slab shift as input and
  // returns the max capacity of <size_class> for that shift value - this is in
  // order to ensure that the shift value used is consistent with the one used
  // in the rest of this function call. Note: max_capacity must be the same as
  // returned by capacity callback passed to Init.
  [[nodiscard]] size_t Grow(int cpu, size_t size_class, size_t len,
                            absl::FunctionRef<size_t()> max_capacity);

  // Add an item (which must be non-zero) to the current CPU's slab. Returns
  // true if add succeeds. Otherwise invokes <overflow_handler> and returns
  // false (assuming that <overflow_handler> returns negative value).
  [[nodiscard]] bool Push(size_t size_class, void* item);

  // Remove an item (LIFO) from the current CPU's slab. If the slab is empty,
  // invokes <underflow_handler> and returns its result.
  // `size` is the requested allocation size, used only as a prefetch hint.
  [[nodiscard]] void* Pop(size_t size_class, size_t size);

  // Add up to <len> items to the current cpu slab from the array located at
  // <batch>. Returns the number of items that were added (possibly 0). All
  // items not added will be returned at the start of <batch>. Items are not
  // added if there is no space on the current cpu, or if the thread was
  // re-scheduled since last Push/Pop.
  // REQUIRES: len > 0.
  [[nodiscard]] size_t PushBatch(size_t size_class, void** batch, size_t len);

  // Pop up to <len> items from the current cpu slab and return them in <batch>.
  // Returns the number of items actually removed. If the thread was
  // re-scheduled since last Push/Pop, the function returns 0.
  // REQUIRES: len > 0.
  [[nodiscard]] size_t PopBatch(size_t size_class, void** batch, size_t len);

  // Caches the current cpu slab offset in tcmalloc_slabs if it wasn't
  // cached and the cpu is not stopped. Returns the current cpu and the flag
  // if the offset was previously uncached and is now cached. If the cpu
  // is stopped, returns {-1, true}.
  [[nodiscard]] std::pair<int, bool> CacheCpuSlab();

  // Uncaches the slab offset for the current thread, so that the next Push/Pop
  // operation will return false.
  void UncacheCpuSlab();

  // Synchronization protocol between local and remote operations.
  // This class supports a set of cpu local operations (Push/Pop/
  // PushBatch/PopBatch/Grow), and a set of remote operations that
  // operate on non-current cpu's slab (GrowOtherCache/ShrinkOtherCache/
  // Drain/Resize). Local operations always use a restartable sequence
  // that aborts if the slab pointer (tcamlloc_slab) is uncached.
  //
  // Caching of the slab pointer after rescheduling checks if
  // state_[cpu].stopped is unset. Remote operations set state_[cpu].stopped
  // and then execute Fence, this ensures that any local operation
  // on the cpu will abort without changing any state and that the
  // slab pointer won't be cached on the cpu.
  //
  // This part uses relaxed atomic operations on state_[cpu].stopped because the
  // Fence provides all necessary synchronization between remote and local
  // threads.  When a remote operation finishes, it unsets state_[cpu].stopped
  // using release memory ordering.  This ensures that any new local operation
  // on the cpu that observes unset state_[cpu].stopped with acquire memory
  // ordering, will also see all side-effects of the remote operation, and won't
  // interfere with it.  StopCpu/StartCpu implement the corresponding parts of
  // the remote synchronization protocol.
  void StopCpu(int cpu);
  void StartCpu(int cpu);

  // Stop/start all cpus at once. StopAllCpus also executes the Fence for all
  // cpus, so that no local operation is in flight when it returns.
  void StopAllCpus();
  void StartAllCpus();

  // Asserts that <cpu> is currently stopped, as required by remote operations.
  void AssertCpuStopped(int cpu) const;

  // Grows the cpu/size_class slab's capacity to no greater than
  // min(capacity+len, max_capacity(<shift>)) and returns the increment
  // applied.
  // <max_capacity> is a callback that takes the current slab shift as input and
  // returns the max capacity of <size_class> for that shift value - this is in
  // order to ensure that the shift value used is consistent with the one used
  // in the rest of this function call. Note: max_capacity must be the same as
  // returned by capacity callback passed to Init.
  // This may be called from another processor, not just the <cpu>.
  [[nodiscard]] size_t GrowOtherCache(int cpu, size_t size_class, size_t len,
                                      absl::FunctionRef<size_t()> max_capacity);

  // Decrements the cpu/size_class slab's capacity to no less than
  // max(capacity-len, 0) and returns the actual decrement applied. It attempts
  // to shrink any unused capacity (i.e end-current) in cpu/size_class's slab;
  // if it does not have enough unused items, it pops up to <len> items from
  // cpu/size_class slab and then shrinks the freed capacity.
  //
  // May be called from another processor, not just the <cpu>.
  // REQUIRES: len > 0.
  [[nodiscard]] size_t ShrinkOtherCache(int cpu, size_t size_class, size_t len,
                                        ShrinkHandler shrink_handler);

  // Remove all items (of all classes) from <cpu>'s slab; reset capacity for all
  // classes to zero.  Then, for each sizeclass, invoke
  // DrainHandler(size_class, <items from slab>, <previous slab capacity>);
  //
  // It is invalid to concurrently execute Drain() for the same CPU; calling
  // Push/Pop/Grow/Shrink concurrently (even on the same CPU) is safe.
  void Drain(int cpu, DrainHandler drain_handler);

  enum HugePageStatus : uint8_t { kNotTouched = 0, kCannotFree, kShouldFree };

  // Find whether enough consecutive CPUs are drained so that their metadata
  // spans an entire hugepage, and if so, release their metadata.
  //
  // All CPUs' ResizeInfo must be locked before calling this function.
  // The function stops them itself.
  void ReleaseSlabMetadataForDrainedCpus(
      absl::FunctionRef<bool(size_t)> populated,
      absl::FunctionRef<void(size_t)> unpopulate,
      absl::FunctionRef<void(void*, size_t)> madvise_away_slabs);

  [[nodiscard]] PerCPUMetadataState MetadataMemoryUsage() const;

  // Estimate how many bytes would be needed for a per-CPU slab with the given
  // class capacities. Used in asserts and tests to verify we don't overflow.
  [[nodiscard]] static size_t EstimateSlabBytes(
      absl::FunctionRef<size_t(size_t)> capacity);

  // Gets the current shift of the slabs. Intended for use by the thread that
  // calls CreateNewSlabs().
  [[nodiscard]] uint8_t GetShift() const {
    return ToUint8(GetSlabsAndShift(std::memory_order_relaxed).second);
  }

  [[nodiscard]] constexpr static size_t GetCpuStateSize() {
    return sizeof(CpuState);
  }

  [[nodiscard]] constexpr static size_t GetTotalClassHeaderSize() {
    return (sizeof(Header) * NumClasses + sizeof(void*) - 1) / sizeof(void*) *
           sizeof(void*);
  }

  [[nodiscard]] constexpr static size_t GetBytesAvailable(Shift shift) {
    // Using the entire slab would cause overflow in the "current" field
    // and the last representable value (0xffff) is reserved, so our slab
    // should never grow to exactly 512 kB.
    return std::min<size_t>(1 << ToUint8(shift),
                            (Header::kReservedIndexValue - 1) * sizeof(void*));
  }

  // Returns which size class in-place slab resizing is currently working on for
  // this CPU, or 0 if none. This is so that a caller can detect that situation
  // and spin a bit (to wait for in-place resizing to finish) instead of going
  // to the TC/CFL for the request, which is likely to be slower.
  [[nodiscard]] size_t TemporarilyStoppedSizeClass(int cpu) const {
    return state_[cpu].stopped_size_class.load(std::memory_order_relaxed);
  }

  // Wait for the given size class to be restarted (see
  // TemporarilyStoppedSizeClass()). The limit of 1 ms is purely for safety;
  // normally, we should be done with the work in microseconds.
  //
  // Note that we use no floating-point in this path, similar to how
  // CpuCache avoids it for the out-of-schedule growth path.
  void SpinUntilSizeClassRestartedOrTimeout(int cpu, size_t size_class) const {
    const int64_t start = absl::base_internal::CycleClock::Now();
    while (TemporarilyStoppedSizeClass(cpu) == size_class &&
           absl::base_internal::CycleClock::Now() - start <
               max_cycles_spin_on_size_class_resized_) {
      PauseCPU();
    }
  }

 private:
  // In order to support dynamic slab metadata sizes, we need to be able to
  // atomically update both the slabs pointer and the shift value so we store
  // both together in an atomic SlabsAndShift, which manages the bit operations.
  class SlabsAndShift {
   public:
    // These masks allow for distinguishing the shift bits from the slabs
    // pointer bits. The maximum shift value is less than kShiftMask and
    // kShiftMask is less than kPhysicalPageAlign.
    static constexpr size_t kShiftMask = 0xFF;
    static constexpr size_t kSlabsMask = ~kShiftMask;

    constexpr explicit SlabsAndShift() noexcept : raw_(0) {}
    SlabsAndShift(const void* slabs, Shift shift)
        : raw_(reinterpret_cast<uintptr_t>(slabs) | ToUint8(shift)) {
      TC_ASSERT_EQ(raw_ & kShiftMask, ToUint8(shift));
      TC_ASSERT_EQ(reinterpret_cast<void*>(raw_ & kSlabsMask), slabs);
    }

    [[nodiscard]] std::pair<void*, Shift> Get() const {
      static_assert(kShiftMask >= 0 && kShiftMask <= UCHAR_MAX,
                    "kShiftMask must fit in a uint8_t");
      // Avoid expanding the width of Shift else the compiler will insert an
      // additional instruction to zero out the upper bits on the critical path
      // of alloc / free.  Not zeroing out the bits is safe because both ARM and
      // x86 only use the lowest byte for shift count in variable shifts.
      return {reinterpret_cast<void*>(raw_ & kSlabsMask),
              static_cast<Shift>(raw_ & kShiftMask)};
    }

    bool operator!=(const SlabsAndShift& other) const {
      return raw_ != other.raw_;
    }

   private:
    uintptr_t raw_;
  };

  // Slab header (packed, atomically updated 32-bit).
  // Current is a pointer offset from the per-CPU region start
  // (in units of sizeof(void*)). The slot array is prefixed
  // with an item that has low bit set and ends at
  // (current+remaining_capacity), and the occupied slots are
  // up to current.
  //
  // If you modify this definition, remember that it is also processed
  // by hand-written assembly code that also needs updating (look for
  // asm statements in this file, as well as in internal/percpu_rseq_*.S).
  struct Header {
    // The end offset of the currently occupied slots.
    // 0xffff is an invalid value, because it would disturb our overflow logic.
    uint16_t current;
    static constexpr uint16_t kReservedIndexValue = 0xffff;

    // The amount of elements left we can allocate before hitting our
    // class capacity. May be changed by Grow() or Shrink(), up until
    // storage limits in the slab.
    uint16_t remaining_capacity;

    void set_current(uint16_t val) {
      TC_ASSERT_NE(val, kReservedIndexValue);
      current = val;
    }
    [[nodiscard]] uint16_t capacity(uint16_t begin) const {
      if (current < begin) {
        // Uninitialized; special case.
        return 0;
      }
      return (current - begin) + remaining_capacity;
    }

    // Number of elements currently in this freelist.
    [[nodiscard]] uint16_t length(uint16_t begin) const {
      if (current < begin) {
        // Uninitialized; special case.
        return 0;
      }
      return current - begin;
    }
  };

  using AtomicHeader = std::atomic<int32_t>;

  // We cast Header to AtomicHeader.
  static_assert(sizeof(Header) == sizeof(AtomicHeader));

  // The start of a special freelist that sits before all other slots,
  // which is zero length and filled only with the marker element.
  // Used to temporarily lock/disable a given size class, for concurrent
  // max capacity resizing; we distinguish it from a “normal” empty
  // freelist (by its start index) so that we can check whether
  // our attempt at fencing the CPU was successful or not.
  //
  // NOTE: For corner-case reasons explained in ResizeMaxCapacityOnAllCPUs(),
  // we actually have _two_ consecutive locked slots, both marked with
  // BeginMark.
  //
  // Note that this is an index one _past_ the (second) reserved slot,
  // as is common for our sizeclass headers. The first nonempty size class
  // has begins_ (and thus, initial current) two slots past this
  // (three slots past the last header).
  uint16_t reserved_locked_slot_idx_;

  // We mark the pointer that's stored right before size class object range
  // in the slabs array with this mask. When we reach pointer marked with this
  // mask when popping, we understand that we reached the beginning of the
  // range (the slab is empty). The pointer is also a valid pointer for
  // prefetching, so it allows us to always prefetch the previous element
  // when popping.
  static constexpr uintptr_t kBeginMark = 1;

  // This item serves both as the marker of slab begin (Pop checks for low bit
  // set to understand that it reached begin), and as prefetching stub
  // (Pop prefetches the previous element and prefetching an invalid pointer
  // is slow, this is a valid pointer for prefetching).
  void SetBeginMark(void** ptr) {
    *ptr =
        reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(ptr) | kBeginMark);
  }

  // It's important that we use consistent values for slabs/shift rather than
  // loading from the atomic repeatedly whenever we use one of the values.
  [[nodiscard]] std::pair<void*, Shift> GetSlabsAndShift(
      std::memory_order order) const {
    return slabs_and_shift_.load(order).Get();
  }

  [[nodiscard]] static void* CpuMemoryStart(void* slabs, Shift shift, int cpu);
  [[nodiscard]] static AtomicHeader* GetHeader(void* slabs, Shift shift,
                                               int cpu, size_t size_class);
  [[nodiscard]] static Header LoadHeader(AtomicHeader* hdrp);
  static void StoreHeader(AtomicHeader* hdrp, Header hdr);
  static void StoreHeaderRelease(AtomicHeader* hdrp, Header hdr);
  void DrainCpu(void* slabs, Shift shift, int cpu, DrainHandler drain_handler);
  [[nodiscard]] bool CpuIsDrained(void* slabs, Shift shift, int cpu);
  void DrainOldSlabs(void* slabs, Shift shift, int cpu,
                     const std::array<uint16_t, NumClasses>& old_begins,
                     DrainHandler drain_handler);
  void TransferFreelistsToNewSlabs(
      void* old_slabs, void* new_slabs,
      const std::array<uint16_t, NumClasses>& old_begins, Shift old_shift,
      Shift new_shift, absl::FunctionRef<size_t(size_t)> max_capacity,
      absl::FunctionRef<bool(size_t)> populated);

  // Implementation of InitCpu() allowing for reuse in CreateNewSlabs().
  void InitCpuImpl(void* slabs, Shift shift, int cpu,
                   absl::FunctionRef<size_t(size_t)> capacity);

  // Lay out the freelists in a slab, based on the given max capacity.
  void CalculateNewBegins(Shift shift,
                          absl::FunctionRef<size_t(size_t)> max_capacity,
                          std::array<uint16_t, NumClasses>& begins,
                          uint16_t& reserved_locked_slot_idx);

  void ResizeMaxCapacityOnAllCPUs(
      size_t size_class, uint16_t old_begin, uint16_t new_begin,
      size_t old_max_cap, size_t new_max_cap, bool write_begin_mark,
      void* slabs, Shift shift, int n_cpus,
      const std::bitset<kMaxCpus>& populated_cpus, unsigned num_populated_cpus,
      absl::FunctionRef<void(size_t, size_t)> set_new_max_capacity,
      absl::FunctionRef<void(int, size_t, size_t)> release_capacity,
      ShrinkHandler shrink_handler, InPlaceResizeStatistics& stats);

  [[nodiscard]] ABSL_ATTRIBUTE_NOINLINE std::pair<int, bool> CacheCpuSlabSlow();

  // We store both a pointer to the array of slabs and the shift value together
  // so that we can atomically update both with a single store.
  std::atomic<SlabsAndShift> slabs_and_shift_{};

  [[nodiscard]] size_t num_cpus() const { return state_.size(); }

  struct CpuState {
    // Remote Cpu operation (Resize/Drain/Grow/Shrink) is running so any local
    // operations (Push/Pop) should fail.
    std::atomic<bool> stopped{false};
    std::atomic<uint16_t> stopped_size_class{0};
  };
  absl::Span<CpuState> state_ = {};

  // begins_[size_class] is offset of the size_class region in the slabs area.
  std::atomic<uint16_t>* begins_ = nullptr;

  // Maximum number of cycles (as defined by absl::base_internal::CycleClock)
  // SpinUntilSizeClassRestartedOrTimeout() should wait before giving up;
  // equivalent to 1 ms. Computed in Init(), so that we don't have to do
  // floating-point operations in the spin path (even before the loop).
  int64_t max_cycles_spin_on_size_class_resized_ = 0;
};

// RAII for StopCpu/StartCpu.
template <size_t NumClasses>
class ScopedSlabCpuStop {
 public:
  ScopedSlabCpuStop(TcmallocSlab<NumClasses>& slab, int cpu)
      : slab_(slab), cpu_(cpu) {
    slab_.StopCpu(cpu_);
  }

  ~ScopedSlabCpuStop() { slab_.StartCpu(cpu_); }

 private:
  TcmallocSlab<NumClasses>& slab_;
  const int cpu_;

  ScopedSlabCpuStop(const ScopedSlabCpuStop&) = delete;
  ScopedSlabCpuStop& operator=(const ScopedSlabCpuStop&) = delete;
};

template <size_t NumClasses>
inline size_t TcmallocSlab<NumClasses>::Length(int cpu,
                                               size_t size_class) const {
  const auto [slabs, shift] = GetSlabsAndShift(std::memory_order_relaxed);
  Header hdr = LoadHeader(GetHeader(slabs, shift, cpu, size_class));
  if (hdr.current <= reserved_locked_slot_idx_) {
    return 0;
  }
  uint16_t begin = begins_[size_class].load(std::memory_order_relaxed);
  // We can read inconsistent hdr/begin during Resize, to avoid surprising
  // callers return 0 instead of overflows values.
  return std::max<ssize_t>(0, hdr.current - begin);
}

template <size_t NumClasses>
inline size_t TcmallocSlab<NumClasses>::Capacity(int cpu,
                                                 size_t size_class) const {
  const auto [slabs, shift] = GetSlabsAndShift(std::memory_order_relaxed);
  Header hdr = LoadHeader(GetHeader(slabs, shift, cpu, size_class));
  if (hdr.current <= reserved_locked_slot_idx_) {
    return 0;
  }
  uint16_t begin = begins_[size_class].load(std::memory_order_relaxed);
  return std::max<ssize_t>(0, hdr.capacity(begin));
}

#if defined(__x86_64__)
#define TCMALLOC_RSEQ_RELOC_TYPE "R_X86_64_NONE"
// Encode the 4-byte rseq signature as the displacement of a 7-byte
// `nopl disp32(%rip)` so linear disassembly stays synchronized across
// trampolines in `.text.unlikely`.
#define TCMALLOC_RSEQ_SIGN_ABORT ".byte 0x0f, 0x1f, 0x05\n"
#define TCMALLOC_RSEQ_JUMP "jmp"

#if TCMALLOC_INTERNAL_PERCPU_USE_TLS_WORKAROUND
#if !defined(__PIC__) && !defined(__PIE__)
#define TCMALLOC_RSEQ_SET_CS(name) \
  "movq $__rseq_cs_" #name "_%=, (%[rseq_cs_addr_addr])\n"
#else
#define TCMALLOC_RSEQ_SET_CS(name)    \
  "mov __rseq_cs_" #name              \
  "_%=@GOTPCREL(%%rip), %[scratch]\n" \
  "movq %[scratch], (%[rseq_cs_addr_addr])\n"
#endif
#define TCMALLOC_RSEQ_CS_INPUT [rseq_cs_addr_addr] "r"(&__rseq_abi.rseq_cs)
#else
#if !defined(__PIC__) && !defined(__PIE__)
#define TCMALLOC_RSEQ_SET_CS(name) \
  "movq $__rseq_cs_" #name "_%=, %[rseq_cs_addr]\n"
#else
#define TCMALLOC_RSEQ_SET_CS(name)    \
  "mov __rseq_cs_" #name              \
  "_%=@GOTPCREL(%%rip), %[scratch]\n" \
  "movq %[scratch], %[rseq_cs_addr]\n"
#endif
#define TCMALLOC_RSEQ_CS_INPUT [rseq_cs_addr] "m"(__rseq_abi.rseq_cs)
#endif

#elif defined(__aarch64__)
// The trampoline uses a non-local branch to restart critical sections.
// The trampoline is located in the .text.unlikely section, and the maximum
// distance of B and BL branches in ARM64 is limited to 128MB. If the linker
// detects the distance being too large, it injects a thunk which may clobber
// the x16 or x17 register according to the ARMv8 ABI standard.
// The actual clobbering is hard to trigger in a test, so instead of waiting
// for clobbering to happen in production binaries, we proactively always
// clobber x16 and x17 to shake out bugs earlier.
// RSEQ critical section asm blocks should use TCMALLOC_RSEQ_CLOBBER
// in the clobber list to account for this.
#ifndef NDEBUG
#define TCMALLOC_RSEQ_TRAMPLINE_SMASH \
  "mov x16, #-2097\n"                 \
  "mov x17, #-2099\n"
#else
#define TCMALLOC_RSEQ_TRAMPLINE_SMASH
#endif
#define TCMALLOC_RSEQ_CLOBBER "x16", "x17"
#define TCMALLOC_RSEQ_RELOC_TYPE "R_AARCH64_NONE"
#define TCMALLOC_RSEQ_SIGN_ABORT ""
#define TCMALLOC_RSEQ_JUMP "b"
// clang-format off
#define TCMALLOC_RSEQ_SET_CS(name)                                   \
  TCMALLOC_RSEQ_TRAMPLINE_SMASH                                      \
  "adrp %[scratch], :got:__rseq_cs_" #name "_%=\n"                   \
  "ldr %[scratch], [%[scratch], :got_lo12:__rseq_cs_" #name "_%=]\n" \
  "str %[scratch], %[rseq_cs_addr]\n"
// clang-format on
#endif  // defined(__aarch64__)

#if !defined(__clang_major__) || __clang_major__ >= 9
#define TCMALLOC_RSEQ_RELOC ".reloc 0, " TCMALLOC_RSEQ_RELOC_TYPE ", 1f\n"
#else
#define TCMALLOC_RSEQ_RELOC
#endif

// Common rseq asm prologue.
// It uses labels 1-4 and assumes the critical section ends with label 5.
// The prologue assumes there is [scratch] input with a scratch register.
#define TCMALLOC_RSEQ_PROLOGUE(name)                                          \
  /* __rseq_cs only needs to be writeable to allow for relocations.*/         \
  ".pushsection __rseq_cs, \"aw?\"\n"                                         \
  ".balign 32\n"                                                              \
  ".local __rseq_cs_" #name                                                   \
  "_%=\n"                                                                     \
  ".type __rseq_cs_" #name                                                    \
  "_%=,@object\n"                                                             \
  ".size __rseq_cs_" #name                                                    \
  "_%=,32\n"                                                                  \
  "__rseq_cs_" #name                                                          \
  "_%=:\n"                                                                    \
  ".long 0x0\n"                                                               \
  ".long 0x0\n"                                                               \
  ".quad 4f\n"                                                                \
  ".quad 5f - 4f\n"                                                           \
  ".quad 2f\n"                                                                \
  ".popsection\n" TCMALLOC_RSEQ_RELOC                                         \
  ".pushsection __rseq_cs_ptr_array, \"aw?\"\n"                               \
  "1:\n"                                                                      \
  ".balign 8\n"                                                               \
  ".quad __rseq_cs_" #name                                                    \
  "_%=\n" /* Force this section to be retained.                               \
             It is for debugging, but is otherwise not referenced. */         \
  ".popsection\n"                                                             \
  ".pushsection .text.unlikely, \"ax?\"\n" /* This is part of the upstream    \
                                              rseq ABI.  The 4 bytes prior to \
                                              the abort IP must match         \
                                              TCMALLOC_PERCPU_RSEQ_SIGNATURE  \
                                              (as configured by our rseq      \
                                              syscall's signature parameter). \
                                              This signature is used to       \
                                              annotate valid abort IPs (since \
                                              rseq_cs could live in a         \
                                              user-writable segment). */      \
      TCMALLOC_RSEQ_SIGN_ABORT                                                \
  ".long %c[rseq_sig]\n"                                                      \
  ".local " #name                                                             \
  "_trampoline_PREEMPTION_OR_SIGNAL_BASED_PROFILER_ACTIVE_%=\n"               \
  ".type " #name                                                              \
  "_trampoline_PREEMPTION_OR_SIGNAL_BASED_PROFILER_ACTIVE_%=,@function\n"     \
  "" #name                                                                    \
  "_trampoline_PREEMPTION_OR_SIGNAL_BASED_PROFILER_ACTIVE_%=:\n"              \
  "2:\n" TCMALLOC_RSEQ_JUMP                                                   \
  " 3f\n"                                                                     \
  ".size " #name                                                              \
  "_trampoline_PREEMPTION_OR_SIGNAL_BASED_PROFILER_ACTIVE_%=, . - " #name     \
  "_trampoline_PREEMPTION_OR_SIGNAL_BASED_PROFILER_ACTIVE_%=\n"               \
  ".popsection\n"                   /* Prepare */                             \
  "3:\n" TCMALLOC_RSEQ_SET_CS(name) /* Start */                               \
      "4:\n"
#ifdef __aarch64__
// Note that we calculate thread local variable offsets relative to the address
// of the sampler. The sampler is already accessed first on the path to Pop(),
// and calculating the address of other thread local variables relative to it is
// faster than doing independent TLS references for Arm.
#define TCMALLOC_RSEQ_INPUTS                                                 \
  [sampler_addr] "r"(subtle::percpu::GetThreadSamplerAddress()),             \
      [rseq_cs_addr] "m"(__rseq_abi.rseq_cs),                                \
      [rseq_sig] "n"(                                                        \
          TCMALLOC_PERCPU_RSEQ_SIGNATURE), /* Also pass common consts, there \
                                              is no cost to passing unused   \
                                              consts. */                     \
      [cached_slabs_bit] "n"(TCMALLOC_CACHED_SLABS_BIT),                     \
      [sampler_slabs_offset] "n"(TCMALLOC_SAMPLER_SLABS_OFFSET)
#else
#define TCMALLOC_RSEQ_INPUTS                                                 \
  TCMALLOC_RSEQ_CS_INPUT,                                                    \
      [rseq_slabs_addr] "m"(*reinterpret_cast<volatile char*>(               \
          reinterpret_cast<uintptr_t>(&__rseq_abi) +                         \
          TCMALLOC_RSEQ_SLABS_OFFSET)),                                      \
      [rseq_sig] "n"(                                                        \
          TCMALLOC_PERCPU_RSEQ_SIGNATURE), /* Also pass common consts, there \
                                              is no cost to passing unused   \
                                              consts. */                     \
      [cached_slabs_bit] "n"(TCMALLOC_CACHED_SLABS_BIT)
#endif
// Store v to p (*p = v) if the current thread wasn't rescheduled
// (still has the slab pointer cached). Otherwise returns false.
template <typename T>
[[nodiscard]] inline ABSL_ATTRIBUTE_ALWAYS_INLINE bool StoreCurrentCpu(
    volatile void* p, T v) {
  uintptr_t scratch = 0;
#if TCMALLOC_INTERNAL_PERCPU_USE_RSEQ && defined(__x86_64__)
  asm(TCMALLOC_RSEQ_PROLOGUE(TcmallocSlab_Internal_StoreCurrentCpu)
          R"(
      xorq %[scratch], %[scratch]
      btq $%c[cached_slabs_bit], %[rseq_slabs_addr]
      jnc 5f
      movl $1, %k[scratch]
      mov %[v], %[p]
      5 :)"
      : [scratch] "=&r"(scratch)
      : TCMALLOC_RSEQ_INPUTS, [p] "m"(*static_cast<void* volatile*>(p)),
        [v] "r"(v)
      : "cc", "memory");
#elif TCMALLOC_INTERNAL_PERCPU_USE_RSEQ && defined(__aarch64__)
  uintptr_t tmp;
  // Aarch64 requires different argument references for different sizes
  // for the STR instruction (%[v] vs %w[v]), so we have to duplicate
  // the asm block.
  if constexpr (sizeof(T) == sizeof(uint64_t)) {
    asm(TCMALLOC_RSEQ_PROLOGUE(TcmallocSlab_Internal_StoreCurrentCpu)
            R"(
        mov %[scratch], #0
        ldr %[tmp], [%[sampler_addr], #%c[sampler_slabs_offset]]
        tbz %[tmp], #%c[cached_slabs_bit], 5f
        mov %[scratch], #1
        str %[v], %[p]
        5 :)"
        : [scratch] "=&r"(scratch), [tmp] "=&r"(tmp)
        : TCMALLOC_RSEQ_INPUTS, [p] "m"(*static_cast<uint64_t* volatile*>(p)),
          [v] "r"(v)
        : TCMALLOC_RSEQ_CLOBBER, "cc", "memory");
  } else {
    static_assert(sizeof(T) == sizeof(uint32_t));
    asm(TCMALLOC_RSEQ_PROLOGUE(TcmallocSlab_Internal_StoreCurrentCpu)
            R"(
        mov %[scratch], #0
        ldr %[tmp], [%[sampler_addr], #%c[sampler_slabs_offset]]
        tbz %[tmp], #%c[cached_slabs_bit], 5f
        mov %[scratch], #1
        str %w[v], %[p]
        5 :)"
        : [scratch] "=&r"(scratch), [tmp] "=&r"(tmp)
        : TCMALLOC_RSEQ_INPUTS, [p] "m"(*static_cast<uint32_t* volatile*>(p)),
          [v] "r"(v)
        : TCMALLOC_RSEQ_CLOBBER, "cc", "memory");
  }
#endif
  return scratch;
}

// Prefetch slabs memory for the case of repeated pushes/pops.
// Note: this prefetch slows down micro-benchmarks, but provides ~0.1-0.5%
// speedup for larger real applications.
inline ABSL_ATTRIBUTE_ALWAYS_INLINE void PrefetchSlabMemory(uintptr_t ptr) {
  PrefetchWT0(reinterpret_cast<void*>(ptr));
}

#if TCMALLOC_INTERNAL_PERCPU_USE_RSEQ && defined(__x86_64__)
// Note: These helpers must be "static inline" to avoid ODR violations due to
// different labels emitted in TCMALLOC_RSEQ_PROLOGUE.
[[nodiscard]] static inline ABSL_ATTRIBUTE_ALWAYS_INLINE bool
TcmallocSlab_Internal_Push(size_t size_class, void* item) {
  uintptr_t scratch, current;
  uint32_t tmp;
  asm goto(
      TCMALLOC_RSEQ_PROLOGUE(TcmallocSlab_Internal_Push)
      // scratch = tcmalloc_slabs;
      "movq %[rseq_slabs_addr], %[scratch]\n"
      // if (scratch & TCMALLOC_CACHED_SLABS_MASK>) goto overflow_label;
      // scratch &= ~TCMALLOC_CACHED_SLABS_MASK;
      "btrq $%c[cached_slabs_bit], %[scratch]\n"
      "jnc %l[overflow_label]\n"
      // tmp = [slabs->current, slabs->remaining_capacity];
      "movl (%[scratch], %[size_class], 4), %[tmp]\n"
      "movzwq %w[tmp], %[current]\n"
      // tmp.remaining_capacity--;
      // tmp.current++;
      "addl $0xffff0001, %[tmp]\n"
      // if (tmp.remaining_capacity < 0) { goto overflow_label; }
      // (The only way we can _not_ get the carry flag set
      // is if remaining_capacity was 0; every other value will
      // wrap past 0 and become a decrease. This test will have
      // a false negative if remaining_capacity == 0 and
      // current == 0xffff, which is why we forbid that value
      // for current.)
      "jnc %l[overflow_label]\n"
      "movq %[item], (%[scratch], %[current], 8)\n"
      // [slabs->current, slabs->remaining_capacity] = tmp;
      "movl %[tmp], (%[scratch], %[size_class], 4)\n"
      // Commit
      "5:\n"
      : [scratch] "=&r"(scratch), [current] "=&r"(current), [tmp] "=&r"(tmp)
      : TCMALLOC_RSEQ_INPUTS, [size_class] "r"(size_class), [item] "r"(item)
      : "cc", "memory"
      : overflow_label);
  // Current now points to the slot we just pushed to.
  PrefetchSlabMemory(scratch + (current + 1) * sizeof(void*));
  return true;
overflow_label:
  return false;
}
#endif  // defined(__x86_64__)

#if TCMALLOC_INTERNAL_PERCPU_USE_RSEQ && defined(__aarch64__)
[[nodiscard]] static inline ABSL_ATTRIBUTE_ALWAYS_INLINE bool
TcmallocSlab_Internal_Push(size_t size_class, void* item) {
  uintptr_t region_start, scratch, current;
  asm goto(
      TCMALLOC_RSEQ_PROLOGUE(TcmallocSlab_Internal_Push)
      // region_start = tcmalloc_slabs;
      "ldr %[region_start], [%[sampler_addr], #%c[sampler_slabs_offset]]\n"
      // if (region_start & TCMALLOC_CACHED_SLABS_MASK) goto overflow_label;
      // region_start is unmasked on aarch64, since Top Byte Ignore is enabled
      // in user space by default
      "tbz %[region_start], #%c[cached_slabs_bit], %l[overflow_label]\n"
      // scratch = slab_headers[size_class] (current index, remaining capacity)
      "ldr %w[scratch], [%[region_start], %[size_class], LSL #2]\n"
      "and %w[current], %w[scratch], #0xffff\n"
      // scratch.remaining_capacity--;
      // scratch.current++;
      "subs %w[scratch], %w[scratch], %w[kAdjustment]\n"
      // if (scratch.remaining_capacity < 0)) { goto overflow_label; }
      // (See x86-64 code for reasoning)
      "b.cc %l[overflow_label]\n"
      "str %[item], [%[region_start], %[current], LSL #3]\n"
      "str %w[scratch], [%[region_start], %[size_class], LSL #2]\n"
      // Commit
      "5:\n"
      // If we do (current + 1) in the C++ code below, the compiler
      // will start CSE-ing the tail of the this function with the slow path,
      // it does not properly understand that the fast path should not
      // have a branch (i.e., it picks the wrong one for fallthrough).
      // So we simply do that one instruction in assembler.
      "add %[current], %[current], #1\n"
      : [scratch] "=&r"(scratch), [current] "=&r"(current),
        [region_start] "=&r"(region_start)
      : TCMALLOC_RSEQ_INPUTS, [size_class] "r"(size_class), [item] "r"(item),
        [kAdjustment] "r"(0xffff)
      : TCMALLOC_RSEQ_CLOBBER, "memory", "cc"
      : overflow_label);

  // Current now points to the slot we are going to push to next.
  PrefetchSlabMemory(reinterpret_cast<uintptr_t>(region_start) +
                     current * sizeof(void*));
  return true;
overflow_label:
  return false;
}
#endif  // defined (__aarch64__)

template <size_t NumClasses>
inline ABSL_ATTRIBUTE_ALWAYS_INLINE bool TcmallocSlab<NumClasses>::Push(
    size_t size_class, void* item) {
  TC_ASSERT_NE(size_class, 0);
  TC_ASSERT_NE(item, nullptr);
  TC_ASSERT_EQ(reinterpret_cast<uintptr_t>(item) & kBeginMark, 0);
  // Speculatively annotate item as released to TSan.  We may not succeed in
  // pushing the item, but if we wait for the restartable sequence to succeed,
  // it may become visible to another thread before we can trigger the
  // annotation.
  TSANRelease(item);
#if TCMALLOC_INTERNAL_PERCPU_USE_RSEQ
  return TcmallocSlab_Internal_Push(size_class, item);
#else
  return false;
#endif
}

// PrefetchNextObject provides a common code path across architectures for
// generating a prefetch of the next object.
//
// It is in a distinct, always-lined method to make its cost more transparent
// when profiling with debug information.
inline ABSL_ATTRIBUTE_ALWAYS_INLINE void PrefetchNextObject(
    void* prefetch_target, [[maybe_unused]] size_t size) {
  // A note about prefetcht0 in Pop:  While this prefetch may appear costly,
  // trace analysis shows the target is frequently used (b/70294962). Stalling
  // on a TLB miss at the prefetch site (which has no deps) and prefetching the
  // line async is better than stalling at the use (which may have deps) to fill
  // the TLB and the cache miss.
  //
  // See "Beyond malloc efficiency to fleet efficiency"
  // (https://research.google/pubs/pub50370/), section 6.4 for additional
  // details.
#if TCMALLOC_INTERNAL_WRITE_PREFETCH
  // Prefetch the first two cache lines of the next object with write intent,
  // capped by `size` without branches (compiles to CMOV/CSEL): for objects <= 1
  // cache line this stays on the same line (or covers a straddled boundary),
  // while larger objects prefetch the second cache line.
  // Do the arithmetic in uintptr_t (with left-associative `(p + min) - 1`) to
  // avoid C++ pointer-arithmetic UB when `size == 0`; prefetching `p - 1` for
  // rare zero-sized allocations is intentional to avoid adding instructions to
  // the hot path. Callers pass small sizes (<= kMaxSize), which fit in
  // uint32_t without truncation.
  const uintptr_t p = reinterpret_cast<uintptr_t>(prefetch_target);
  PrefetchWT0(prefetch_target);
  PrefetchWT0(reinterpret_cast<const void*>(
      p +
      std::min<uint32_t>(static_cast<uint32_t>(size), ABSL_CACHELINE_SIZE + 1) -
      1));
#else
  // TODO(b/214608320): Evaluate prefetch for write.
  __builtin_prefetch(prefetch_target, 0, 3);
#endif
}

#if TCMALLOC_INTERNAL_PERCPU_USE_RSEQ && defined(__x86_64__)
template <size_t NumClasses>
inline ABSL_ATTRIBUTE_ALWAYS_INLINE void* TcmallocSlab<NumClasses>::Pop(
    size_t size_class, size_t size) {
  TC_ASSERT_NE(size_class, 0);
  void* next;
  void* result;
  uintptr_t tcmalloc_slabs_addr, current;

  asm goto(TCMALLOC_RSEQ_PROLOGUE(TcmallocSlab_Internal_Pop)
           // scratch = tcmalloc_slabs;
           "movq %[rseq_slabs_addr], %[scratch]\n"
           // if (scratch & TCMALLOC_CACHED_SLABS_MASK) goto overflow_label;
           // scratch &= ~TCMALLOC_CACHED_SLABS_MASK;
           "btrq $%c[cached_slabs_bit], %[scratch]\n"
           "jnc %l[underflow_path]\n"
           // current = scratch->header[size_class].current;
           "movzwq (%[scratch], %[size_class], 4), %[current]\n"
           "movq -8(%[scratch], %[current], 8), %[result]\n"
           "testb $%c[begin_mark_mask], %b[result]\n"
           "jnz %l[underflow_path]\n"
           "movq -16(%[scratch], %[current], 8), %[next]\n"
           // scratch->header[size_class].remaining_capacity++;
           // scratch->header[size_class].current--;
           "subl $0xffff0001, (%[scratch], %[size_class], 4)\n"
           // Commit
           "5:\n"
           : [result] "=&r"(result), [scratch] "=&r"(tcmalloc_slabs_addr),
             [current] "=&r"(current), [next] "=&r"(next)
           : TCMALLOC_RSEQ_INPUTS, [begin_mark_mask] "n"(kBeginMark),
             [size_class] "r"(size_class)
           : "cc", "memory"
           : underflow_path);
  TC_ASSERT(next);
  TC_ASSERT(result);
  TSANAcquire(result);

  // The next pop will be from current-2, but because we prefetch the previous
  // element we've already just read that, so prefetch current-3.
  PrefetchSlabMemory(tcmalloc_slabs_addr + (current - 3) * sizeof(void*));
  PrefetchNextObject(next, size);
  return AssumeNotNull(result);
underflow_path:
  return nullptr;
}
#endif  // defined(__x86_64__)

#if TCMALLOC_INTERNAL_PERCPU_USE_RSEQ && defined(__aarch64__)
template <size_t NumClasses>
inline ABSL_ATTRIBUTE_ALWAYS_INLINE void* TcmallocSlab<NumClasses>::Pop(
    size_t size_class, size_t size) {
  TC_ASSERT_NE(size_class, 0);
  void* result;
  void* region_start;
  void* prefetch;
  uintptr_t scratch;
  uintptr_t current_plus_slabs_addr;
  asm goto(
      TCMALLOC_RSEQ_PROLOGUE(TcmallocSlab_Internal_Pop)
      // region_start = tcmalloc_slabs;

      "ldr %[region_start], [%[sampler_addr], #%c[sampler_slabs_offset]]\n"
      // if (region_start & TCMALLOC_CACHED_SLABS_MASK) goto overflow_label;
      // region_start is unmasked on aarch64, since Top Byte Ignore is enabled
      // in user space by default
      "tbz %[region_start], #%c[cached_slabs_bit], %l[underflow_path]\n"
      // scratch = slab_headers[size_class] (current index, remaining capacity)
      "ldr %w[scratch], [%[region_start], %[size_class], LSL #2]\n"
      // current = scratch.current
      "and %w[current], %w[scratch], #0xffff\n"
      // scratch.remaining_capacity++;
      // scratch.current--;
      "add %w[scratch], %w[scratch], %w[kAdjustment]\n"
      "add %[current], %[region_start], %[current], LSL #3\n"
      // Use two 8-byte loads rather than a 16-byte ldp so that popping slots
      // written via 8-byte str in TcmallocSlab_Internal_Push forwards cleanly
      // from the store buffer without partial-forwarding RAW flushes.
      "ldur %[result], [%[current], #-8]\n"
      "tbnz %[result], #%c[begin_mark_bit], %l[underflow_path]\n"
      "ldur %[prefetch], [%[current], #-16]\n"
      "str %w[scratch], [%[region_start], %[size_class], LSL #2]\n"
      // Commit
      "5:\n"
      : [result] "=&r"(result), [prefetch] "=&r"(prefetch),
        [current] "=&r"(current_plus_slabs_addr),
        // Temps
        [region_start] "=&r"(region_start), [scratch] "=&r"(scratch)
      // Real inputs
      : TCMALLOC_RSEQ_INPUTS,
        [begin_mark_bit] "n"(absl::countr_zero(kBeginMark)),
        [size_class] "r"(size_class), [kAdjustment] "r"(0xffff)
      : TCMALLOC_RSEQ_CLOBBER, "memory", "cc"
      : underflow_path);
  TSANAcquire(result);

  // The next pop will be from current-2, but because we prefetch the previous
  // element we've already just read that, so prefetch current-3.
  PrefetchSlabMemory(current_plus_slabs_addr - 3 * sizeof(void*));
  PrefetchNextObject(prefetch, size);
  return AssumeNotNull(result);
underflow_path:
  return nullptr;
}
#endif  // defined(__aarch64__)

#if !TCMALLOC_INTERNAL_PERCPU_USE_RSEQ
template <size_t NumClasses>
inline ABSL_ATTRIBUTE_ALWAYS_INLINE void* TcmallocSlab<NumClasses>::Pop(
    [[maybe_unused]] size_t size_class, [[maybe_unused]] size_t size) {
  return nullptr;
}
#endif

template <size_t NumClasses>
inline size_t TcmallocSlab<NumClasses>::Grow(
    int cpu, size_t size_class, size_t len,
    absl::FunctionRef<size_t()> max_capacity) {
  const auto [slabs, shift] = GetSlabsAndShift(std::memory_order_relaxed);
  const size_t max_cap = max_capacity();
  auto* hdrp = GetHeader(slabs, shift, cpu, size_class);
  Header hdr = LoadHeader(hdrp);
  TC_ASSERT_GT(hdr.current, reserved_locked_slot_idx_);
  uint16_t begin = begins_[size_class].load(std::memory_order_relaxed);
  ssize_t have = static_cast<ssize_t>(max_cap - hdr.capacity(begin));
  if (have <= 0) {
    return 0;
  }
  uint16_t n = std::min<uint16_t>(len, have);
  // 0xffff is a reserved index, so the capacity must stop short of it.  Grow()
  // is allowed to run without the resize lock (we test this, even though the
  // current Grow() takes the lock): on a 2^19-byte slab whose legal layouts end
  // at slot 0xfffe, pairing a header from one layout with <begin> or
  // <max_capacity> from a concurrent resize can reach 0xffff before
  // StoreCurrentCpu() rejects the store.  Decline rather than assert.
  if (ABSL_PREDICT_FALSE(static_cast<int>(hdr.current) +
                             hdr.remaining_capacity + n >=
                         Header::kReservedIndexValue)) {
    return 0;
  }
  hdr.remaining_capacity += n;
  return StoreCurrentCpu(hdrp, hdr) ? n : 0;
}

template <size_t NumClasses>
inline std::pair<int, bool> TcmallocSlab<NumClasses>::CacheCpuSlab() {
#if TCMALLOC_INTERNAL_PERCPU_USE_RSEQ
  if (ABSL_PREDICT_FALSE((tcmalloc_slabs & TCMALLOC_CACHED_SLABS_MASK) == 0)) {
    return CacheCpuSlabSlow();
  }
  // We already have slab offset cached, so the slab is indeed full/empty.
#endif
  return {VirtualCpu::GetAfterSynchronize(), false};
}

template <size_t NumClasses>
inline void TcmallocSlab<NumClasses>::UncacheCpuSlab() {
#if TCMALLOC_INTERNAL_PERCPU_USE_RSEQ
  tcmalloc_slabs = 0;
#endif
}

template <size_t NumClasses>
inline size_t TcmallocSlab<NumClasses>::PushBatch(size_t size_class,
                                                  void** batch, size_t len) {
  TC_ASSERT_NE(size_class, 0);
  TC_ASSERT_NE(len, 0);
#if TCMALLOC_INTERNAL_PERCPU_USE_RSEQ
  // We need to annotate batch[...] as released before running the restartable
  // sequence, since those objects become visible to other threads the moment
  // the restartable sequence is complete and before the annotation potentially
  // runs.
  //
  // This oversynchronizes slightly, since PushBatch may succeed only partially.
  TSANReleaseBatch(batch, len);
  return TcmallocSlab_Internal_PushBatch(size_class, batch, len);
#else
  return 0;
#endif
}

template <size_t NumClasses>
inline size_t TcmallocSlab<NumClasses>::PopBatch(size_t size_class,
                                                 void** batch, size_t len) {
  TC_ASSERT_NE(size_class, 0);
  TC_ASSERT_NE(len, 0);
#if TCMALLOC_INTERNAL_PERCPU_USE_RSEQ
  const size_t n = TcmallocSlab_Internal_PopBatch(size_class, batch, len);
  TC_ASSERT_LE(n, len);

  // PopBatch is implemented in assembly, msan does not know that the returned
  // batch is initialized.
  ANNOTATE_MEMORY_IS_INITIALIZED(batch, n * sizeof(batch[0]));
  TSANAcquireBatch(batch, n);
  return n;
#else
  return 0;
#endif
}

template <size_t NumClasses>
inline void* TcmallocSlab<NumClasses>::CpuMemoryStart(void* slabs, Shift shift,
                                                      int cpu) {
  return &static_cast<char*>(slabs)[cpu << ToUint8(shift)];
}

template <size_t NumClasses>
inline auto TcmallocSlab<NumClasses>::GetHeader(void* slabs, Shift shift,
                                                int cpu, size_t size_class)
    -> AtomicHeader* {
  TC_ASSERT_NE(size_class, 0);
  return &static_cast<AtomicHeader*>(
      CpuMemoryStart(slabs, shift, cpu))[size_class];
}

template <size_t NumClasses>
inline auto TcmallocSlab<NumClasses>::LoadHeader(AtomicHeader* hdrp) -> Header {
  return absl::bit_cast<Header>(hdrp->load(std::memory_order_relaxed));
}

template <size_t NumClasses>
inline void TcmallocSlab<NumClasses>::StoreHeader(AtomicHeader* hdrp,
                                                  Header hdr) {
  hdrp->store(absl::bit_cast<int32_t>(hdr), std::memory_order_relaxed);
}

// This is a variant of StoreHeader() that runs with release semantics.
// This means the compiler and CPUs cannot reorder any memory accesses
// (such as our memmove() calls during in-place resizing) after it.
//
// Note that we also depend on our hand-written assembler to uphold
// the other reordering side of the equation (it is not C++ code,
// so we cannot rely on the standard's memory ordering); reading hdr
// on other CPUs needs to be ordered before reads from the freelist,
// and a Push() that reads the new (non-locked) hdr cannot send freelist
// items “back in time” so that they are seen by our memmove().
// Both x86-64 and A64 guarantee that this is so because the freelist
// address that we read from or write to depends on the contents of hdr.
// Other architectures with very weak memory models (e.g. Alpha)
// may need an explicit acquire on the header load.
//
// The non-rseq code that reads hdr does not use acquire semantics,
// but is safe because it only runs after the resize unlocks, which
// serialize everything.
template <size_t NumClasses>
inline void TcmallocSlab<NumClasses>::StoreHeaderRelease(AtomicHeader* hdrp,
                                                         Header hdr) {
  hdrp->store(absl::bit_cast<int32_t>(hdr), std::memory_order_release);
}

template <size_t NumClasses>
void TcmallocSlab<NumClasses>::Init(
    absl::FunctionRef<void*(size_t, std::align_val_t)> alloc, void* slabs,
    absl::FunctionRef<size_t(size_t)> max_capacity, Shift shift) {
  const size_t num_cpus = NumCPUs();
  state_ = absl::MakeSpan(new (alloc(sizeof(state_[0]) * num_cpus,
                                     std::align_val_t{ABSL_CACHELINE_SIZE}))
                              CpuState[num_cpus](),
                          num_cpus);
  begins_ = static_cast<std::atomic<uint16_t>*>(alloc(
      sizeof(begins_[0]) * NumClasses, std::align_val_t{ABSL_CACHELINE_SIZE}));
  max_cycles_spin_on_size_class_resized_ =
      std::lrint(absl::base_internal::CycleClock::Frequency() * 1e-3);
  InitSlabs(slabs, shift, max_capacity);

#if TCMALLOC_INTERNAL_PERCPU_USE_RSEQ
  // This is needed only for tests that create/destroy slabs,
  // w/o this cpu_id_start may contain wrong offset for a new slab.
  __rseq_abi.cpu_id_start = 0;
  FenceAllCpus();
#endif
}

template <size_t NumClasses>
void TcmallocSlab<NumClasses>::CalculateNewBegins(
    Shift shift, absl::FunctionRef<size_t(size_t)> max_capacity,
    std::array<uint16_t, NumClasses>& begins,
    uint16_t& reserved_locked_slot_idx) {
  size_t consumed_bytes = GetTotalClassHeaderSize();

  // Make room for the reserved locked slots (for ResizeMaxCapacitiesInPlace()).
  reserved_locked_slot_idx = consumed_bytes / sizeof(void*) + 2;
  consumed_bytes += sizeof(void*) * 2;

  bool prev_empty = false;
  for (size_t size_class = 1; size_class < NumClasses; ++size_class) {
    size_t cap = max_capacity(size_class);
    TC_CHECK_EQ(static_cast<uint16_t>(cap), cap);
    // One extra element for prefetch/begin marker.
    if (!prev_empty) {
      consumed_bytes += sizeof(void*);
    }
    prev_empty = cap == 0;
    begins[size_class] = consumed_bytes / sizeof(void*);
    consumed_bytes += cap * sizeof(void*);
  }

  if (consumed_bytes > (1 << ToUint8(shift))) {
    TC_BUG("per-CPU memory exceeded, have %v, need %v", 1 << ToUint8(shift),
           consumed_bytes);
  }

  // Verify that EstimateSlabBytes() is correct.
  TC_ASSERT_EQ(consumed_bytes, EstimateSlabBytes(max_capacity));
}

template <size_t NumClasses>
void TcmallocSlab<NumClasses>::InitSlabs(
    void* slabs, Shift shift, absl::FunctionRef<size_t(size_t)> max_capacity) {
  slabs_and_shift_.store({slabs, shift}, std::memory_order_relaxed);
  std::array<uint16_t, NumClasses> new_begins;
  CalculateNewBegins(shift, max_capacity, new_begins,
                     reserved_locked_slot_idx_);
  for (size_t size_class = 1; size_class < NumClasses; ++size_class) {
    begins_[size_class].store(new_begins[size_class],
                              std::memory_order_relaxed);
  }
}

template <size_t NumClasses>
void TcmallocSlab<NumClasses>::InitCpu(
    int cpu, absl::FunctionRef<size_t(size_t)> capacity) {
  ScopedSlabCpuStop<NumClasses> cpu_stop(*this, cpu);
  const auto [slabs, shift] = GetSlabsAndShift(std::memory_order_relaxed);
  InitCpuImpl(slabs, shift, cpu, capacity);
}

// Keep EstimateSlabBytes() below in sync with this.
template <size_t NumClasses>
void TcmallocSlab<NumClasses>::InitCpuImpl(
    void* slabs, Shift shift, int cpu,
    absl::FunctionRef<size_t(size_t)> capacity) {
  TC_CHECK(slabs != GetSlabsAndShift(std::memory_order_relaxed).first ||
           state_[cpu].stopped.load(std::memory_order_relaxed));
  TC_CHECK_LE((1 << ToUint8(shift)), (1 << 16) * sizeof(void*));

  // Initialize prefetch target and compute the offsets for the
  // boundaries of each size class' cache.
  void* curr_slab = CpuMemoryStart(slabs, shift, cpu);
  void** elems = reinterpret_cast<void**>(
      (reinterpret_cast<uintptr_t>(GetHeader(slabs, shift, cpu, NumClasses)) +
       sizeof(void*) - 1) &
      ~(sizeof(void*) - 1));

  // The special locked slots, for ResizeMaxCapacitiesInPlace().
  SetBeginMark(elems++);
  SetBeginMark(elems++);

  bool prev_empty = false;
  for (size_t size_class = 1; size_class < NumClasses; ++size_class) {
    size_t cap = capacity(size_class);
    TC_CHECK_EQ(static_cast<uint16_t>(cap), cap);

    // This item serves both as the marker of slab begin (Pop checks for low bit
    // set to understand that it reached begin), and as prefetching stub
    // (Pop prefetches the previous element and prefetching an invalid pointer
    // is slow, this is a valid pointer for prefetching).
    if (!prev_empty) {
      SetBeginMark(elems);
      ++elems;
    }
    prev_empty = cap == 0;

    Header hdr = {};
    hdr.set_current(elems - reinterpret_cast<void**>(curr_slab));
    hdr.remaining_capacity = 0;
    StoreHeader(GetHeader(slabs, shift, cpu, size_class), hdr);

    elems += cap;
  }

  const size_t bytes_used_on_curr_slab =
      reinterpret_cast<char*>(elems) - reinterpret_cast<char*>(curr_slab);
  if (bytes_used_on_curr_slab > (1 << ToUint8(shift))) {
    TC_BUG("per-CPU memory exceeded, have %v, need %v", 1 << ToUint8(shift),
           bytes_used_on_curr_slab);
  }

  // Verify that EstimateSlabBytes() is correct.
  TC_ASSERT_EQ(bytes_used_on_curr_slab, EstimateSlabBytes(capacity));
}

// A dry-run variant of InitCpuImpl() that tracks its logic closely but does not
// write anything (nor form invalid pointers).
template <size_t NumClasses>
size_t TcmallocSlab<NumClasses>::EstimateSlabBytes(
    absl::FunctionRef<size_t(size_t)> capacity) {
  // Follows the same increment logic as elems, above. (We could compute the
  // initial value here using GetHeader() instead of GetTotalClassHeaderSize(),
  // but we'd then need to invent fake shift and cpu values, which doesn't make
  // a lot of sense.)
  size_t bytes_used_on_curr_slab = GetTotalClassHeaderSize();

  // Take into account the locked slots.
  bytes_used_on_curr_slab += sizeof(void*) * 2;

  bool prev_empty = false;
  for (size_t size_class = 1; size_class < NumClasses; ++size_class) {
    size_t cap = capacity(size_class);
    TC_CHECK_EQ(static_cast<uint16_t>(cap), cap);

    // This item serves both as the marker of slab begin (Pop checks for low bit
    // set to understand that it reached begin), and as prefetching stub
    // (Pop prefetches the previous element and prefetching an invalid pointer
    // is slow, this is a valid pointer for prefetching).
    if (!prev_empty) {
      bytes_used_on_curr_slab += sizeof(void*);
    }
    prev_empty = cap == 0;

    bytes_used_on_curr_slab += cap * sizeof(void*);
  }

  return bytes_used_on_curr_slab;
}

#if TCMALLOC_INTERNAL_PERCPU_USE_RSEQ
template <size_t NumClasses>
std::pair<int, bool> TcmallocSlab<NumClasses>::CacheCpuSlabSlow() {
  TC_ASSERT(!(tcmalloc_slabs & TCMALLOC_CACHED_SLABS_MASK));
  int vcpu = -1;
  for (;;) {
    tcmalloc_slabs = TCMALLOC_CACHED_SLABS_MASK;
    CompilerBarrier();
    vcpu = VirtualCpu::Synchronize();
    TC_ASSERT_GE(vcpu, 0);
    TC_ASSERT_LT(vcpu, num_cpus());
    auto slabs_and_shift = slabs_and_shift_.load(std::memory_order_relaxed);
    const auto [slabs, shift] = slabs_and_shift.Get();
    void* start = CpuMemoryStart(slabs, shift, vcpu);
    uintptr_t new_val =
        reinterpret_cast<uintptr_t>(start) | TCMALLOC_CACHED_SLABS_MASK;
    if (!StoreCurrentCpu(&tcmalloc_slabs, new_val)) {
      continue;
    }
    // If CreateNewSlabs is concurrently modifying slabs_and_shift_, we may
    // cache the offset with the shift that won't match slabs pointer used
    // by Push/Pop operations later. To avoid this, we check
    // state_[vcpu].stopped after the calculation. Coupled with setting of
    // stopped_ and a Fence in CreateNewSlabs, this prevents possibility of
    // mismatching shift/slabs.
    CompilerBarrier();
    if (state_[vcpu].stopped.load(std::memory_order_acquire)) {
      tcmalloc_slabs = 0;
      return {-1, true};
    }
    // Ensure that we've cached the current slabs pointer.
    // Without this check the following bad interleaving is possible.
    //
    // Thread 1: Executes CreateNewSlabs, stops all CPUs and executes Fence.
    //
    // Thread 2: Executes CacheCpuSlabSlow, reads old slabs and caches
    //           the pointer.
    //
    // Thread 1: Stores the new slabs pointer and resets state_[cpu].stopped.
    //
    // Thread 2: Resumes, checks that state_[cpu].stopped is not set and
    //           proceeds with using the old slabs pointer. Since we use
    //           acquire/release on state_[cpu].stopped, if this thread observes
    //           reset state_[cpu].stopped, it's also guaranteed to observe the
    //           new value of slabs and retry.
    //
    // In the very unlikely case that slabs are resized twice in between (to new
    // slabs and then back to old slabs), the check below will not lead to a
    // retry, but changing slabs back also implies another Fence, so this thread
    // won't have old slabs cached already (Fence invalidates the cached
    // pointer).
    if (slabs_and_shift != slabs_and_shift_.load(std::memory_order_relaxed)) {
      continue;
    }
    return {vcpu, true};
  }
}
#endif

template <size_t NumClasses>
void TcmallocSlab<NumClasses>::DrainCpu(void* slabs, Shift shift, int cpu,
                                        DrainHandler drain_handler) {
  AssertCpuStopped(cpu);
  for (size_t size_class = 1; size_class < NumClasses; ++size_class) {
    uint16_t begin = begins_[size_class].load(std::memory_order_relaxed);
    auto* hdrp = GetHeader(slabs, shift, cpu, size_class);
    Header hdr = LoadHeader(hdrp);
    if (hdr.current == 0) {
      continue;
    }
    const size_t size = hdr.current - begin;
    const size_t cap = hdr.capacity(begin);

    void** batch =
        reinterpret_cast<void**>(CpuMemoryStart(slabs, shift, cpu)) + begin;
    TSANAcquireBatch(batch, size);
    drain_handler(cpu, size_class, batch, size, cap);
    hdr.set_current(begin);
    hdr.remaining_capacity = 0;
    StoreHeader(hdrp, hdr);
  }
}

template <size_t NumClasses>
bool TcmallocSlab<NumClasses>::CpuIsDrained(void* slabs, Shift shift, int cpu) {
  for (size_t size_class = 1; size_class < NumClasses; ++size_class) {
    uint16_t begin = begins_[size_class].load(std::memory_order_relaxed);
    auto* hdrp = GetHeader(slabs, shift, cpu, size_class);
    Header hdr = LoadHeader(hdrp);
    if (hdr.capacity(begin) != 0) {
      return false;
    }
  }
  return true;
}

template <size_t NumClasses>
void TcmallocSlab<NumClasses>::DrainOldSlabs(
    void* slabs, Shift shift, int cpu,
    const std::array<uint16_t, NumClasses>& old_begins,
    DrainHandler drain_handler) {
  for (size_t size_class = 1; size_class < NumClasses; ++size_class) {
    uint16_t begin = old_begins[size_class];
    auto* hdrp = GetHeader(slabs, shift, cpu, size_class);
    Header hdr = LoadHeader(hdrp);
    if (hdr.current == 0) {
      continue;
    }
    const size_t size = hdr.current - begin;
    const size_t cap = hdr.capacity(begin);

    void** batch =
        reinterpret_cast<void**>(CpuMemoryStart(slabs, shift, cpu)) + begin;
    TSANAcquireBatch(batch, size);
    drain_handler(cpu, size_class, batch, size, cap);
    hdr.set_current(begin);
    hdr.remaining_capacity = 0;
    StoreHeader(hdrp, hdr);
  }
}

// Note that since we are always moving and never copying or dropping,
// none of these will change the amount of RAM that we are using,
// so we will not need to call back into CpuCache to update the available
// counter, nor will we need to worry about going over that limit.
template <size_t NumClasses>
void TcmallocSlab<NumClasses>::TransferFreelistsToNewSlabs(
    void* old_slabs, void* new_slabs,
    const std::array<uint16_t, NumClasses>& old_begins, Shift old_shift,
    Shift new_shift, absl::FunctionRef<size_t(size_t)> max_capacity,
    absl::FunctionRef<bool(size_t)> populated) {
  const int n_cpus = num_cpus();
  for (size_t cpu = 0; cpu < n_cpus; ++cpu) {
    if (!populated(cpu)) continue;

    void** old_start =
        reinterpret_cast<void**>(CpuMemoryStart(old_slabs, old_shift, cpu));
    void** new_start =
        reinterpret_cast<void**>(CpuMemoryStart(new_slabs, new_shift, cpu));
    for (int size_class = 1; size_class < NumClasses; ++size_class) {
      uint16_t new_max_capacity = max_capacity(size_class);
      if (new_max_capacity == 0) {
        // Nothing to transfer.
        continue;
      }

      auto* ohdrp = GetHeader(old_slabs, old_shift, cpu, size_class);
      Header ohdr = LoadHeader(ohdrp);
      uint16_t pointers_in_list = ohdr.length(old_begins[size_class]);
      if (pointers_in_list == 0 && ohdr.remaining_capacity == 0) {
        // Nothing to transfer.
        continue;
      }

      auto* nhdrp = GetHeader(new_slabs, new_shift, cpu, size_class);
      Header nhdr = LoadHeader(nhdrp);

      // First move any elements in the freelist that we can. Note that we also
      // move them together with their capacities, since we don't update
      // remaining_capacity on either side.
      uint16_t elems_to_copy = std::min(pointers_in_list, new_max_capacity);
      if (elems_to_copy > 0) {
        memcpy(new_start + nhdr.current,
               old_start + ohdr.current - elems_to_copy,
               elems_to_copy * sizeof(*new_start));
        ohdr.current -= elems_to_copy;
        nhdr.current += elems_to_copy;
        TC_ASSERT_NE(nhdr.current, Header::kReservedIndexValue);
      }

      // Now transfer any unused capacity that we can. Most of the time, this
      // will be all capacity in the old slab, leaving it empty, but if it were
      // close to full capacity and we shrunk this size class, there may be
      // something left that draining will take care of below.
      uint16_t capacity_to_move = std::min<uint16_t>(
          ohdr.remaining_capacity, new_max_capacity - elems_to_copy);
      if (capacity_to_move > 0) {
        ohdr.remaining_capacity -= capacity_to_move;
        nhdr.remaining_capacity += capacity_to_move;
      }

      StoreHeader(ohdrp, ohdr);
      StoreHeader(nhdrp, nhdr);
    }
  }
}

template <size_t NumClasses>
ResizeSlabsInfo TcmallocSlab<NumClasses>::CreateNewSlabs(
    Shift new_shift, void* new_slabs,
    absl::FunctionRef<size_t(size_t)> max_capacity,
    absl::FunctionRef<void()> commit_new_capacities,
    absl::FunctionRef<bool(size_t)> populated, DrainHandler drain_handler) {
  // Phase 1: Collect begins, initialize any CPUs in the new
  // slab that have already been populated in the old slab,
  // then stop all CPUs.
  const auto [old_slabs, old_shift] =
      GetSlabsAndShift(std::memory_order_relaxed);
  std::array<uint16_t, NumClasses> old_begins;
  for (int size_class = 1; size_class < NumClasses; ++size_class) {
    old_begins[size_class] =
        begins_[size_class].load(std::memory_order_relaxed);
  }

  TC_ASSERT_NE(new_slabs, old_slabs);
  const int n_cpus = num_cpus();
  for (size_t cpu = 0; cpu < n_cpus; ++cpu) {
    if (populated(cpu)) {
      InitCpuImpl(new_slabs, new_shift, cpu, max_capacity);
    }
  }

  StopAllCpus();

#ifdef TCMALLOC_INTERNAL_LATENCY_INJECTION
  // TODO(b/29448043): Remove latency injection.
  ScopedDelay delay(new_shift == old_shift
                        ? ScopedDelay::update_max_capacities_delay
                        : ScopedDelay::resize_slabs_delay);
#endif

  // Phase 2: Atomically update slabs and shift.
  InitSlabs(new_slabs, new_shift, max_capacity);

  // Phase 3: Update the global max_capacity_ array, now that the CPUs
  // are stopped.
  commit_new_capacities();

  // Phase 4: Copy the old capacities and pointers to the new slabs,
  // subject to possibly reduced new limits.
  TransferFreelistsToNewSlabs(old_slabs, new_slabs, old_begins, old_shift,
                              new_shift, max_capacity, populated);

  // Phase 5: Re-start all CPUs.
  StartAllCpus();

  // Phase 6: Return pointers from the old slab to the TransferCache.
  for (size_t cpu = 0; cpu < n_cpus; ++cpu) {
    if (!populated(cpu)) continue;
    DrainOldSlabs(old_slabs, old_shift, cpu, old_begins, drain_handler);
  }

  return {old_slabs, GetSlabsAllocSize(old_shift, n_cpus)};
}

template <size_t NumClasses>
unsigned TcmallocSlab<NumClasses>::PlanInPlaceMaxCapacityResize(
    absl::FunctionRef<size_t(size_t)> old_max_capacity,
    absl::FunctionRef<size_t(size_t)> new_max_capacity,
    const std::atomic<uint16_t>* old_begins,
    const std::array<uint16_t, NumClasses>& new_begins,
    std::array<InPlaceMove, NumClasses>& plan) {
  // Keep track of the state we'd have after doing all our operations so far.
  std::array<size_t, NumClasses> cur_max_capacity;
  std::array<uint16_t, NumClasses> cur_begins;
  for (size_t size_class = 1; size_class < NumClasses; ++size_class) {
    cur_max_capacity[size_class] = old_max_capacity(size_class);
    cur_begins[size_class] =
        old_begins[size_class].load(std::memory_order_relaxed);
  }

  // We have only four distinct operations that we would need to perform:
  //
  //  - Expand: A size class has the correct begin, and needs to get larger.
  //    This only includes committing the new capacity, so is trivial
  //    (from now on, we'll count expands as part of other operations
  //    implicitly trivial).
  //  - Shrink: A size class has the correct begin, but needs to get smaller,
  //    i.e., potentially reducing capacity, including moving elements to the
  //    TC/CFL.
  //  - Move-right: A size class needs to move its begin to the right (later),
  //    possibly including shrink.
  //  - Move-left: A size class needs to move its begin to the left (earlier),
  //    possibly including shrink.
  //
  // Each size class is either in the correct state already, or needs exactly
  // one of these. If we order our operations appropriately, we can always
  // perform at least one of them (guaranteeing forward progress), without any
  // partial in-between states. This is fairly easy to see:
  //
  //  - A shrink can always be performed.
  //  - At least one move-right (if one remains) can always be performed:
  //    If a move-right collides with another size class, that size class
  //    itself needs to be moved right (because size classes never swap
  //    places; in other words, a move-right never needs to wait for a
  //    move-left). Proceed recursively; eventually we'll either find one that
  //    collides with nothing or which is the rightmost size class (which can
  //    always be moved/shrunk).
  //  - At least one move-left (if one remains) can always be performed:
  //    Same argument as with right, except that the colliding class could
  //    need to be just shrunk instead (which can, again, always be
  //    performed).
  //
  // Finally, at least one expand can always be performed, due to the same
  // argument as move-right (it can only be blocked by a move-right). But we
  // don't actually care about blocking expands, we just do them, even if it
  // leaves us is an inconsistent state during the resize (nothing will use the
  // newly added max capacity for anything, since we hold all the resize locks).
  //
  // So we can just scan through for eligible operations until we are done.
  // Each of these operations require locking exactly one size class, and then
  // puts that size class in its final, correct state. (The planning itself
  // will finish in O(n²), for n in the triple digits, i.e., very quickly.)
  unsigned num_operations = 0;
  unsigned num_left = NumClasses - 1;
  std::bitset<NumClasses> done;
  while (num_left > 0) {
    unsigned old_num_left = num_left;
    for (size_t size_class = 1; size_class < NumClasses; ++size_class) {
      if (done.test(size_class)) {
        continue;
      }
      uint16_t old_begin = cur_begins[size_class];
      uint16_t new_begin = new_begins[size_class];
      size_t new_max_cap = new_max_capacity(size_class);

      if (new_begin == old_begin) {
        if (cur_max_capacity[size_class] == new_max_cap) {
          // Absolutely no change; we can just skip this.
          done.set(size_class);
          --num_left;
          continue;
        }

        // Shrink or expand, without moving. (Even for expand, we need to run
        // set_new_max_capacity().)
      } else if (new_begin > old_begin) {
        // Move-right.
        if (size_class == NumClasses - 1) {
          // Moving the rightmost class can never collide with anything.
        } else if (new_begin + new_max_cap == cur_begins[size_class + 1]) {
          // Coinciding begin with the next class' begin is only allowed
          // if we are empty; otherwise, our last be overlapping with the
          // marker element.
          if (new_max_cap != 0) {
            continue;
          }
        } else if (new_begin + new_max_cap > cur_begins[size_class + 1]) {
          // The class to the right needs to move out of the way first.
          continue;
        }
      } else {
        // Move-left.
        if (size_class == 1) {
          // Moving the leftmost class can never collide with anything.
        } else if (cur_begins[size_class - 1] +
                       cur_max_capacity[size_class - 1] ==
                   new_begin) {
          // Coinciding begin with the previous class' begin is only allowed
          // if that class is empty; otherwise, our last be overlapping with the
          // marker element.
          if (cur_max_capacity[size_class - 1] != 0) {
            continue;
          }
        } else if (cur_begins[size_class - 1] +
                       cur_max_capacity[size_class - 1] >
                   new_begin) {
          // The class to the left needs to move out of the way first
          // (or be shrunk).
          continue;
        }
      }

      plan[num_operations].size_class = size_class;
      if (new_begin == old_begin) {
        plan[num_operations].write_begin_mark = false;
      } else if (size_class > 1 && new_begin == cur_begins[size_class - 1]) {
        // Moving left into a marker that is already there
        // (this can only happen if the class to the left of us
        // is zero-sized).
        plan[num_operations].write_begin_mark = false;
      } else if (size_class < NumClasses - 1 &&
                 new_begin == cur_begins[size_class + 1]) {
        // Moving right into a marker that is already there.
        TC_ASSERT_EQ(new_max_cap, 0);
        plan[num_operations].write_begin_mark = false;
      } else {
        plan[num_operations].write_begin_mark = true;
      }

      ++num_operations;

      cur_begins[size_class] = new_begin;
      cur_max_capacity[size_class] = new_max_cap;

      done.set(size_class);
      --num_left;
    }
    TC_CHECK_LT(num_left, old_num_left);
  }

  return num_operations;
}

struct ElementsToDelayReturn {
  std::array<void*, 128> delayed_elems;
  unsigned num_delayed = 0;
};

// If we can avoid to, we don't really want to do this while
// the size class is stopped; since draining takes TC/CFL locks,
// and the CPU we stopped needs to go directly to the TC/CFL for
// elements, this is a recipe for bad contention. Thus, we just move
// the pointers out to a temporary store, unless there's unusually
// many of them (this should almost never happen).
static inline void ShrinkPossiblyDelayed(
    size_t size_class, void** ptr, size_t len,
    absl::FunctionRef<void(size_t size_class, void** batch, size_t count)>
        shrink_handler,
    ElementsToDelayReturn& delay, uint64_t& num_drains) {
  while (len > 0) {
    size_t to_move =
        std::min<size_t>(len, delay.delayed_elems.size() - delay.num_delayed);
    memcpy(delay.delayed_elems.data() + delay.num_delayed, ptr,
           to_move * sizeof(void*));
    ptr += to_move;
    delay.num_delayed += to_move;
    len -= to_move;
    if (delay.num_delayed == delay.delayed_elems.size() && len > 0) {
      // We don't like to do this while the size classes are stopped,
      // but we don't have a choice; the buffer is full and we still
      // have more elements left to shrink.
      shrink_handler(size_class, delay.delayed_elems.data(),
                     delay.delayed_elems.size());
      delay.num_delayed = 0;
      ++num_drains;
    }
  }
}

template <size_t NumClasses>
void TcmallocSlab<NumClasses>::ResizeMaxCapacityOnAllCPUs(
    size_t size_class, uint16_t old_begin, uint16_t new_begin,
    size_t old_max_cap, size_t new_max_cap, bool write_begin_mark, void* slabs,
    Shift shift, int n_cpus, const std::bitset<kMaxCpus>& populated_cpus,
    unsigned num_populated_cpus,
    absl::FunctionRef<void(size_t, size_t)> set_new_max_capacity,
    absl::FunctionRef<void(int, size_t, size_t)> release_capacity,
    ShrinkHandler shrink_handler, InPlaceResizeStatistics& stats) {
  if (old_max_cap == 0) {
    // An zero-size class is already effectively stopped, so we know
    // exactly what the header will be, and nothing can change it while we
    // run.
    for (size_t cpu = 0; cpu < n_cpus; ++cpu) {
      if (!populated_cpus.test(cpu)) {
        continue;
      }
      if (write_begin_mark) {
        void** to =
            reinterpret_cast<void**>(CpuMemoryStart(slabs, shift, cpu)) +
            new_begin;
        SetBeginMark(to - 1);
      }

      auto* hdrp = GetHeader(slabs, shift, cpu, size_class);
      Header hdr;
      hdr.set_current(new_begin);
      hdr.remaining_capacity = 0;

      // We need to make the changes to the freelist visible before the header
      // is visible, so we need release semantics.
      StoreHeaderRelease(hdrp, hdr);
    }
    begins_[size_class].store(new_begin, std::memory_order_relaxed);
    set_new_max_capacity(size_class, new_max_cap);
    ++stats.num_concurrent_operations_due_to_zero_old_max_cap;
    return;
  }

  std::array<Header, kMaxCpus> old_hdrs;
  std::bitset<kMaxCpus> cpus_left = populated_cpus;
  unsigned num_cpus_left = num_populated_cpus;
  ElementsToDelayReturn delay;
  while (num_cpus_left > 0) {
    for (size_t cpu = 0; cpu < n_cpus; ++cpu) {
      if (!cpus_left.test(cpu)) {
        continue;
      }
      state_[cpu].stopped_size_class.store(size_class,
                                           std::memory_order_relaxed);
      auto* hdrp = GetHeader(slabs, shift, cpu, size_class);
      Header hdr;
      // Stop all allocations/deallocations against the current size class
      // by assigning the special locked value to it, atomically. An rseq
      // sequence that reads this value will see a freelist where it
      // cannot allocate nor deallocate anything (and if it tries to grow
      // it, we already hold the resize lock, so that won't do anything
      // either).
      hdr.set_current(reserved_locked_slot_idx_);
      hdr.remaining_capacity = 0;
      old_hdrs[cpu] = absl::bit_cast<Header>(hdrp->exchange(
          absl::bit_cast<int32_t>(hdr), std::memory_order_relaxed));
    }

    // A CPU could be exactly within the rseq, in which case it will
    // already have read the header and won't see ours. Force it out of
    // that state; after FenceAllCpus(), we are guaranteed that it either
    // completed or aborted the rseq.
    //
    // Ideally, we'd like to fence only one CPU, moving them one at a time.
    // However, with virtual CPUs (which is the typical case for us when
    // per-CPU slabs are active), any FenceCpu() call will fence all CPUs,
    // so we can just as well do all at the same time; we get longer stop
    // times, but reduce the number of barriers significantly.
    FenceAllCpus();
    ++stats.num_fences;

    for (size_t cpu = 0; cpu < n_cpus; ++cpu) {
      if (!cpus_left.test(cpu)) {
        continue;
      }
      void** slots =
          reinterpret_cast<void**>(CpuMemoryStart(slabs, shift, cpu));
      auto* hdrp = GetHeader(slabs, shift, cpu, size_class);

      // NOTE: live_hdr must be read before the load in
      // locked_slot_is_overwritten(), thus the memory_order_acquire.
      Header live_hdr =
          absl::bit_cast<Header>(hdrp->load(std::memory_order_acquire));
      auto locked_slot_is_overwritten = [&] {
        void** locked_slot_ptr = slots + reserved_locked_slot_idx_ - 1;
#ifdef __cpp_lib_atomic_ref  // C++20.
        void* val = std::atomic_ref<void*>(*locked_slot_ptr)
                        .load(std::memory_order_relaxed);
#else
        void* val = __atomic_load_n(locked_slot_ptr, __ATOMIC_RELAXED);
#endif
        return !(reinterpret_cast<uintptr_t>(val) & kBeginMark);
      };
      if (live_hdr.current == reserved_locked_slot_idx_ - 1 ||
          (live_hdr.current == reserved_locked_slot_idx_ &&
           locked_slot_is_overwritten())) {
        // We ended up in a corner-case of the corner-case (the regular
        // corner-case is in the next if). x86-64 Pop() does not read
        // the header once and then write it back; it reads the header,
        // uses that to get the object to return, then updates
        // the header in-place (current--, remaining_capacity++) with
        // a read-modify-write (rmw) operation, assuming that nobody
        // wrote to it in the meantime.
        //
        // This means that we could end up in a situation where a CPU had
        // read the old header, returned the right object, but then ended up
        // modifying our exchanged header. This made the CPU “trapped”
        // instead of fully locked; it would be stuck into a fake one-element
        // mini-freelist, which it could use as if nothing had happened.
        // Since it's not stopped and we cannot work concurrently with it,
        // we need to bite the bullet here and actually stop it properly;
        // this should be very rare (the race window is ~4 instructions),
        // so it primarily needs to care about correctness. After it's
        // stopped, we can clean up the special case, lock it properly,
        // restart the CPU (although still kept in a locked state)
        // and proceed as if this never happened.
#if !defined(__x86_64__)
        TC_BUG(
            "CPU %v ended up in a half-locked state, this should only happen "
            "on x86",
            cpu);
#endif
        void** locked_slot_ptr = slots + reserved_locked_slot_idx_ - 1;

        ScopedSlabCpuStop<NumClasses> cpu_stop(*this, cpu);
        live_hdr = LoadHeader(hdrp);  // Needs to be reloaded.
        if (live_hdr.current == reserved_locked_slot_idx_) {
          // There's a single element pushed onto the mini-freelist.
          // Remove it (we will correct the freelist below).
          TSANAcquireBatch(locked_slot_ptr, 1);
          ShrinkPossiblyDelayed(size_class, locked_slot_ptr, /*len=*/1,
                                shrink_handler, delay,
                                stats.num_drains_while_stopped);
        }

        // Restore the locked mini-freelist. (The first slot is fine,
        // it's only the second slot that could be overwritten.)
        SetBeginMark(locked_slot_ptr);
        live_hdr.set_current(reserved_locked_slot_idx_);
        live_hdr.remaining_capacity = 0;
        StoreHeader(hdrp, live_hdr);

        // The rmw operation ran on the wrong header, so we need to redo
        // what it should have been doing (remove the element that was
        // popped off). Of course, the element will still be there,
        // but we do not care about the contents of unused slots in the
        // freelists in general.
        TC_ASSERT_GT(old_hdrs[cpu].current, old_begin);
        old_hdrs[cpu].set_current(old_hdrs[cpu].current - 1);
        ++old_hdrs[cpu].remaining_capacity;

        // Now we can restart the CPU (which is now properly within its
        // locked zero-size freelist) and do the rest of the operation
        // as planned.
        ++stats.num_cpu_stops_due_to_race;
      } else if (live_hdr.current != reserved_locked_slot_idx_) {
        // If we were unlucky (though not as unlucky as the previous case!),
        // it had read the header before we did our exchange (rare but
        // possible), _and_ managed to complete the rseq before the
        // membarrier arrived (likely if had gotten to that first point).
        // If so, it has written a new value to the header and never
        // read the one we tried to write, so the exchange we did above
        // had absolutely no effect. It could have done any amount of
        // changes to the size class afterwards (we have no way of knowing),
        // so we need to restart the entire operation again, with a new
        // fence and all.
        ++stats.num_fences_repeated_due_to_race;
        continue;
      }
      TC_ASSERT_EQ(live_hdr.remaining_capacity, 0);

      Header& hdr = old_hdrs[cpu];
      uint16_t length = hdr.current - old_begin;

      // First of all, we need to pop the elements we don't have space for.
      if (length > new_max_cap) {
        uint16_t excess_elements = length - new_max_cap;
        void** drain_ptr = &slots[old_begin + new_max_cap];
        TSANAcquireBatch(drain_ptr, excess_elements);
        ShrinkPossiblyDelayed(size_class, drain_ptr, excess_elements,
                              shrink_handler, delay,
                              stats.num_drains_while_stopped);
        length -= excess_elements;
        TC_ASSERT_EQ(length, new_max_cap);
        hdr.current -= excess_elements;
        hdr.remaining_capacity += excess_elements;  // Will be truncated below.
      }

      // Truncate capacity if needed.
      if (new_max_cap - length < hdr.remaining_capacity) {
        release_capacity(cpu, size_class,
                         hdr.remaining_capacity - (new_max_cap - length));
        hdr.remaining_capacity = new_max_cap - length;
      }

      if (new_begin != old_begin) {
        // Now move the elements into the right place, and set a new
        // marker element.
        //
        // Note that this is not ordered wrt. the stopped_size_class
        // store below, but that is harmless (stopped_size_class is just
        // a hint for waiting a bit for us to be done instead of going
        // directly to the TC/CFL).
        void** from = slots + old_begin;
        void** to = slots + new_begin;
        memmove(to, from, length * sizeof(void*));
        if (write_begin_mark) {
          SetBeginMark(to - 1);  // Must happen after the memmove.
        }
        hdr.set_current(new_begin + length);
      }

      // Restart the CPU (by writing the updated header). It is
      // inconsistent with begins_ and max_capacity_, but nothing else
      // uses that while we have the locks, so it doesn't matter.
      //
      // We need to make the changes to the freelist visible before the header
      // is visible, so we need release semantics.
      StoreHeaderRelease(hdrp, hdr);
      state_[cpu].stopped_size_class.store(0, std::memory_order_relaxed);

      cpus_left.reset(cpu);
      --num_cpus_left;
    }
  }

  // Update the metadata, now that all headers are correct.
  begins_[size_class].store(new_begin, std::memory_order_relaxed);
  set_new_max_capacity(size_class, new_max_cap);

  // This size class is now in its correct state, and can be freely used.

  // Now that the CPU is active again for this size class, we can return
  // the delayed elements with less risk of running into contention.
  if (delay.num_delayed > 0) {
    shrink_handler(size_class, delay.delayed_elems.data(), delay.num_delayed);
    ++stats.num_drains_while_running;
  }
}

template <size_t NumClasses>
TcmallocSlab<NumClasses>::InPlaceResizeStatistics
TcmallocSlab<NumClasses>::ResizeMaxCapacitiesInPlace(
    absl::FunctionRef<size_t(size_t)> old_max_capacity,
    absl::FunctionRef<size_t(size_t)> new_max_capacity,
    absl::FunctionRef<void()> lock_cpus, absl::FunctionRef<void()> unlock_cpus,
    absl::FunctionRef<void(size_t, size_t)> set_new_max_capacity,
    absl::FunctionRef<void(int, size_t, size_t)> release_capacity,
    absl::FunctionRef<bool(size_t)> populated, ShrinkHandler shrink_handler) {
  InPlaceResizeStatistics stats;
  stats.num_in_place_resizes = 1;

  const size_t n_cpus = num_cpus();
  const auto [slabs, shift] = GetSlabsAndShift(std::memory_order_relaxed);

  std::array<uint16_t, NumClasses> new_begins;
  uint16_t unused_reserved_locked_slot_idx;
  std::array<InPlaceMove, NumClasses> plan;

  CalculateNewBegins(shift, new_max_capacity, new_begins,
                     unused_reserved_locked_slot_idx);
  unsigned num_operations = PlanInPlaceMaxCapacityResize(
      old_max_capacity, new_max_capacity, begins_, new_begins, plan);
  stats.num_operations_planned += num_operations;

  lock_cpus();
  AllocationGuard enforce_no_alloc;

  std::bitset<kMaxCpus> populated_cpus;
  unsigned num_populated_cpus = 0;
  for (size_t cpu = 0; cpu < n_cpus; ++cpu) {
    if (populated(cpu)) {
      populated_cpus.set(cpu);
      ++num_populated_cpus;
    }
  }

  for (unsigned i = 0; i < num_operations; ++i) {
    size_t size_class = plan[i].size_class;
    bool write_begin_mark = plan[i].write_begin_mark;
    uint16_t old_begin = begins_[size_class].load(std::memory_order_relaxed);
    uint16_t new_begin = new_begins[size_class];
    size_t new_max_cap = new_max_capacity(size_class);
    size_t old_max_cap = old_max_capacity(size_class);

    if (new_begin == old_begin && new_max_cap >= old_max_cap) {
      // Expands don't need to stop CPUs or do any header operations.
      set_new_max_capacity(size_class, new_max_cap);
      TC_ASSERT(!write_begin_mark);
      ++stats.num_concurrent_operations_due_to_expand;
      continue;
    }

    ResizeMaxCapacityOnAllCPUs(size_class, old_begin, new_begin, old_max_cap,
                               new_max_cap, write_begin_mark, slabs, shift,
                               n_cpus, populated_cpus, num_populated_cpus,
                               set_new_max_capacity, release_capacity,
                               shrink_handler, stats);
  }

  unlock_cpus();
  return stats;
}

template <size_t NumClasses>
void* TcmallocSlab<NumClasses>::Destroy(
    absl::FunctionRef<void(void*, size_t, std::align_val_t)> free) {
  const size_t n_cpus = num_cpus();

  free(state_.data(), sizeof(state_[0]) * n_cpus,
       std::align_val_t{ABSL_CACHELINE_SIZE});
  state_ = {};

  free(begins_, sizeof(begins_[0]) * NumClasses,
       std::align_val_t{ABSL_CACHELINE_SIZE});
  begins_ = nullptr;
  const auto [slabs, shift] = GetSlabsAndShift(std::memory_order_relaxed);
  size_t slabs_size = GetSlabsAllocSize(shift, n_cpus);
  free(slabs, slabs_size, SlabAlignment(shift));
  slabs_and_shift_.store({nullptr, shift}, std::memory_order_relaxed);
  FenceAllCpus();
  return slabs;
}

template <size_t NumClasses>
size_t TcmallocSlab<NumClasses>::GrowOtherCache(
    int cpu, size_t size_class, size_t len,
    absl::FunctionRef<size_t()> max_capacity) {
  AssertCpuStopped(cpu);
  const auto [slabs, shift] = GetSlabsAndShift(std::memory_order_relaxed);
  const size_t max_cap = max_capacity();
  auto* hdrp = GetHeader(slabs, shift, cpu, size_class);
  Header hdr = LoadHeader(hdrp);
  TC_ASSERT_GT(hdr.current, reserved_locked_slot_idx_);
  uint16_t begin = begins_[size_class].load(std::memory_order_relaxed);
  uint16_t to_grow = std::min<uint16_t>(len, max_cap - hdr.capacity(begin));
  hdr.remaining_capacity += to_grow;
  // 0xffff is an invalid value, so we must not be able to grow to or past that.
  TC_ASSERT_LT(static_cast<int>(hdr.current) + hdr.remaining_capacity,
               Header::kReservedIndexValue);
  StoreHeader(hdrp, hdr);
  return to_grow;
}

template <size_t NumClasses>
size_t TcmallocSlab<NumClasses>::ShrinkOtherCache(
    int cpu, size_t size_class, size_t len, ShrinkHandler shrink_handler) {
  AssertCpuStopped(cpu);
  const auto [slabs, shift] = GetSlabsAndShift(std::memory_order_relaxed);

  auto* hdrp = GetHeader(slabs, shift, cpu, size_class);
  Header hdr = LoadHeader(hdrp);
  TC_ASSERT_GT(hdr.current, reserved_locked_slot_idx_);

  // If we do not have len number of items to shrink, we try to pop items from
  // the list first to create enough capacity that can be shrunk.
  // If we pop items, we also execute callbacks.
  const uint16_t unused = hdr.remaining_capacity;
  uint16_t begin = begins_[size_class].load(std::memory_order_relaxed);
  if (unused < len && hdr.current != begin) {
    uint16_t pop = std::min<uint16_t>(len - unused, hdr.current - begin);
    void** batch = reinterpret_cast<void**>(CpuMemoryStart(slabs, shift, cpu)) +
                   hdr.current - pop;
    TSANAcquireBatch(batch, pop);
    shrink_handler(size_class, batch, pop);
    hdr.current -= pop;
    hdr.remaining_capacity += pop;
  }

  // Shrink the capacity.
  const uint16_t to_shrink = std::min<uint16_t>(len, hdr.remaining_capacity);
  hdr.remaining_capacity -= to_shrink;
  StoreHeader(hdrp, hdr);
  return to_shrink;
}

template <size_t NumClasses>
void TcmallocSlab<NumClasses>::Drain(int cpu, DrainHandler drain_handler) {
  ScopedSlabCpuStop<NumClasses> cpu_stop(*this, cpu);
  const auto [slabs, shift] = GetSlabsAndShift(std::memory_order_relaxed);
  DrainCpu(slabs, shift, cpu, drain_handler);
}

template <size_t NumClasses>
void TcmallocSlab<NumClasses>::ReleaseSlabMetadataForDrainedCpus(
    absl::FunctionRef<bool(size_t)> populated,
    absl::FunctionRef<void(size_t)> unpopulate,
    absl::FunctionRef<void(void*, size_t)> madvise_away_slabs) {
  const int n_cpus = num_cpus();

  // For each hugepage touched by our slabs, track whether there is something
  // there that needs to be freed (because all CPUs belonging to that hugepage
  // are drained).
  //
  // // The max per-CPU metadata size is smaller than a hugepage (asserted
  // below) and we are aligned to it (also checked below), so it's fine to
  // allocate tracking for as many hugepages as we can have CPUs. Still,
  // we add + 1 as a buffer.
  constexpr int kMaxHugePagesTouched = kMaxCpus + 1;
  std::array<HugePageStatus, kMaxHugePagesTouched> hugepage_status;
  std::fill(hugepage_status.begin(), hugepage_status.end(), kNotTouched);

  // We can't allocate while holding the per-cpu spinlocks.
  AllocationGuard enforce_no_alloc;

  // Stop all CPUs. They must also be locked, since we are touching the
  // populated bit later.
  StopAllCpus();

  // See which ones are actually drained, and which hugepages we can free.
  const auto [slabs, shift] = GetSlabsAndShift(std::memory_order_relaxed);
  const size_t slab_size_bytes = 1ULL << static_cast<uint8_t>(shift);
  TC_CHECK_LT(slab_size_bytes, kHugePageSize);
  // If the slab is not aligned to its own size, freeing any hugepage would tear
  // through a CPU's data, and we can do nothing.
  TC_CHECK(IsAlignedTo(slabs, slab_size_bytes));

  auto address_to_hugepage_number = [](const void* addr) {
    return reinterpret_cast<uintptr_t>(addr) >> kHugePageShift;
  };
  const size_t base_hugepage_nr = address_to_hugepage_number(slabs);

  void* slabs_start = CpuMemoryStart(slabs, shift, 0);
  if (!IsAlignedTo(slabs_start, kHugePageSize)) {
    // If our slab doesn't doesn't start hugepage-aligned,
    // we cannot free the first hugepage.
    hugepage_status[0] = kCannotFree;
  }

  // We cannot free the last page page either, if the slabs doesn't
  // end perfectly on a hugepage boundary. (At the very least,
  // we'd risk tearing a hugepage.)
  void* slabs_end = CpuMemoryStart(slabs, shift, n_cpus);
  hugepage_status[address_to_hugepage_number(slabs_end) - base_hugepage_nr] =
      kCannotFree;

  // Go through all the CPUs and figure out which hugepage its slab
  // lives in. (Because we've already tested that slabs are slab-aligned
  // and not larger than a hugepage, and they are also powers of two,
  // it can never cross hugepages.)
  for (size_t cpu = 0; cpu < n_cpus; ++cpu) {
    if (!populated(cpu)) {
      continue;
    }

    size_t slab_hugepage =
        address_to_hugepage_number(CpuMemoryStart(slabs, shift, cpu));
    TC_CHECK_GE(slab_hugepage, base_hugepage_nr);
    HugePageStatus& status = hugepage_status[slab_hugepage - base_hugepage_nr];

    if (status == kCannotFree) {
      // No need to check, don't do anything.
    } else if (CpuIsDrained(slabs, shift, cpu)) {
      status = kShouldFree;
    } else {
      status = kCannotFree;
    }
  }

  for (size_t hugepage_idx = 0; hugepage_idx < hugepage_status.size();
       ++hugepage_idx) {
    if (hugepage_status[hugepage_idx] != kShouldFree) {
      continue;
    }

    void* hugepage_start = reinterpret_cast<void*>(
        (base_hugepage_nr + hugepage_idx) * kHugePageSize);

    // Coalesce neighboring madvises.
    size_t bytes_to_free = kHugePageSize;
    while (hugepage_idx + 1 < hugepage_status.size() &&
           hugepage_status[hugepage_idx + 1] == kShouldFree) {
      bytes_to_free += kHugePageSize;
      ++hugepage_idx;
    }

    madvise_away_slabs(hugepage_start, bytes_to_free);
    size_t first_cpu = (reinterpret_cast<uintptr_t>(hugepage_start) -
                        reinterpret_cast<uintptr_t>(slabs)) /
                       slab_size_bytes;
    for (unsigned i = 0; i < bytes_to_free / slab_size_bytes; ++i) {
      if (populated(first_cpu + i)) {
        unpopulate(first_cpu + i);
      }
    }
  }

  // Restart the CPUs again.
  StartAllCpus();
}

template <size_t NumClasses>
void TcmallocSlab<NumClasses>::StopCpu(int cpu) {
  TC_ASSERT(cpu >= 0 && cpu < num_cpus(), "cpu=%d", cpu);
  TC_CHECK(!state_[cpu].stopped.load(std::memory_order_relaxed));
  state_[cpu].stopped.store(true, std::memory_order_relaxed);
  FenceCpu(cpu);
}

template <size_t NumClasses>
void TcmallocSlab<NumClasses>::StartCpu(int cpu) {
  TC_ASSERT(cpu >= 0 && cpu < num_cpus(), "cpu=%d", cpu);
  AssertCpuStopped(cpu);
  state_[cpu].stopped.store(false, std::memory_order_release);
}

template <size_t NumClasses>
void TcmallocSlab<NumClasses>::StopAllCpus() {
  for (auto& state : state_) {
    TC_CHECK(!state.stopped.load(std::memory_order_relaxed));
    state.stopped.store(true, std::memory_order_relaxed);
  }
  FenceAllCpus();
}

template <size_t NumClasses>
void TcmallocSlab<NumClasses>::StartAllCpus() {
  for (auto& state : state_) {
    state.stopped.store(false, std::memory_order_release);
  }
}

template <size_t NumClasses>
void TcmallocSlab<NumClasses>::AssertCpuStopped(int cpu) const {
  TC_ASSERT(state_[cpu].stopped.load(std::memory_order_relaxed));
}

template <size_t NumClasses>
PerCPUMetadataState TcmallocSlab<NumClasses>::MetadataMemoryUsage() const {
  PerCPUMetadataState result;
  const auto [slabs, shift] = GetSlabsAndShift(std::memory_order_relaxed);
  const size_t n_cpus = num_cpus();
  size_t slabs_size = GetSlabsAllocSize(shift, n_cpus);
  size_t state_size = n_cpus * sizeof(state_[0]);
  size_t begins_size = NumClasses * sizeof(begins_[0]);
  result.virtual_size = state_size + slabs_size + begins_size;
  result.resident_size = MInCore::residence(slabs, slabs_size);
  return result;
}

}  // namespace percpu
}  // namespace subtle
}  // namespace tcmalloc_internal
}  // namespace tcmalloc
GOOGLE_MALLOC_SECTION_END

#endif  // TCMALLOC_INTERNAL_PERCPU_TCMALLOC_H_

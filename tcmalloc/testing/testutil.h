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

#ifndef TCMALLOC_TESTING_TESTUTIL_H_
#define TCMALLOC_TESTING_TESTUTIL_H_

#include <setjmp.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cstddef>
#include <cstdint>
#include <new>
#include <string>
#include <type_traits>
#include <utility>

#include "benchmark/benchmark.h"
#include "absl/base/attributes.h"
#include "absl/strings/match.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "tcmalloc/internal/logging.h"
#include "tcmalloc/internal/parameter_accessors.h"
#include "tcmalloc/internal/percpu.h"
#include "tcmalloc/malloc_extension.h"

// When compiled 64-bit and run on systems with swap several unittests will end
// up trying to consume all of RAM+swap, and that can take quite some time.  By
// limiting the address-space size we get sufficient coverage without blowing
// out job limits.
void SetTestResourceLimit(size_t limit);
[[nodiscard]] size_t GetTestResourceLimit();

namespace tcmalloc {

inline void sized_delete(void* ptr, size_t size) {
#ifdef __cpp_sized_deallocation
  ::operator delete(ptr, size);
#else
  (void)size;
  ::operator delete(ptr);
#endif
}

inline void sized_aligned_delete(void* ptr, size_t size,
                                 std::align_val_t alignment) {
#ifdef __cpp_sized_deallocation
  ::operator delete(ptr, size, alignment);
#else
  (void)size;
  ::operator delete(ptr, alignment);
#endif
}

inline void sized_array_delete(void* ptr, size_t size) {
#ifdef __cpp_sized_deallocation
  ::operator delete[](ptr, size);
#else
  (void)size;
  ::operator delete[](ptr);
#endif
}

inline void sized_array_aligned_delete(void* ptr, size_t size,
                                       std::align_val_t alignment) {
#ifdef __cpp_sized_deallocation
  ::operator delete[](ptr, size, alignment);
#else
  (void)size;
  ::operator delete[](ptr, alignment);
#endif
}

// Get the TCMalloc stats in textproto format.
[[nodiscard]] std::string GetStatsInPbTxt();
extern "C" [[nodiscard]] ABSL_ATTRIBUTE_WEAK int
MallocExtension_Internal_GetStatsInPbtxt(char* buffer, int buffer_length);

class ScopedProfileSamplingInterval {
 public:
  explicit ScopedProfileSamplingInterval(int64_t temporary_value)
      : previous_(MallocExtension::GetProfileSamplingInterval()) {
    MallocExtension::SetProfileSamplingInterval(temporary_value);
    // Reset the per-thread sampler.  It may have a very large gap if sampling
    // had been disabled.
    void* ptr = ::operator new(256 * 1024 * 1024);
    ::operator delete(ptr);
  }

  ~ScopedProfileSamplingInterval() {
    MallocExtension::SetProfileSamplingInterval(previous_);
    void* ptr = ::operator new(256 * 1024 * 1024);
    ::operator delete(ptr);
  }

 private:
  int64_t previous_;
};

// Saves the current value of a parameter on construction, sets it to a new
// value, and restores the previous value on destruction.
template <auto Getter, auto Setter>
class ScopedParameter {
 public:
  using ValueType = decltype(Getter());

  explicit ScopedParameter(ValueType value) : previous_(Getter()) {
    Setter(value);
  }

  ~ScopedParameter() { Setter(previous_); }

  ScopedParameter(const ScopedParameter&) = delete;
  ScopedParameter& operator=(const ScopedParameter&) = delete;

 private:
  ValueType previous_;
};

// Sets custom background thread actions enable/disable when in scope.
using ScopedBackgroundProcessActionsEnabled =
    ScopedParameter<MallocExtension::GetBackgroundProcessActionsEnabled,
                    MallocExtension::SetBackgroundProcessActionsEnabled>;

// Sets a custom background release rate when in scope.
using ScopedBackgroundReleaseRate =
    ScopedParameter<MallocExtension::GetBackgroundReleaseRate,
                    MallocExtension::SetBackgroundReleaseRate>;

// Sets a custom background thread process sleep interval when in scope.
using ScopedBackgroundProcessSleepInterval =
    ScopedParameter<MallocExtension::GetBackgroundProcessSleepInterval,
                    MallocExtension::SetBackgroundProcessSleepInterval>;

using ScopedSkipSubreleaseShortInterval =
    ScopedParameter<MallocExtension::GetSkipSubreleaseShortInterval,
                    MallocExtension::SetSkipSubreleaseShortInterval>;

using ScopedSkipSubreleaseLongInterval =
    ScopedParameter<MallocExtension::GetSkipSubreleaseLongInterval,
                    MallocExtension::SetSkipSubreleaseLongInterval>;

// Sets a custom resource limit when in scope.
using ScopedResourceLimit =
    ScopedParameter<GetTestResourceLimit, SetTestResourceLimit>;

using ScopedGuardedSamplingInterval =
    ScopedParameter<MallocExtension::GetGuardedSamplingInterval,
                    MallocExtension::SetGuardedSamplingInterval>;

using ScopedMaxPerCpuCacheSize =
    ScopedParameter<MallocExtension::GetMaxPerCpuCacheSize,
                    MallocExtension::SetMaxPerCpuCacheSize>;

using ScopedMaxTotalThreadCacheBytes =
    ScopedParameter<MallocExtension::GetMaxTotalThreadCacheBytes,
                    MallocExtension::SetMaxTotalThreadCacheBytes>;

// Disables both guarded sampling and profile sampling while in scope.
class ScopedNeverSample {
 public:
  ScopedNeverSample()
      : guarded_sampling_interval_(-1), profile_sampling_interval_(0) {}

 private:
  ScopedGuardedSamplingInterval guarded_sampling_interval_;
  ScopedProfileSamplingInterval profile_sampling_interval_;
};

// Enables both guarded sampling and profile sampling for all allocations while
// in scope.
class ScopedAlwaysSample {
 public:
  // See b/201336703: guarded_sampling_interval==0 means every sampled
  // allocation is guarded.
  ScopedAlwaysSample()
      : guarded_sampling_interval_(0), profile_sampling_interval_(1) {}

 private:
  ScopedGuardedSamplingInterval guarded_sampling_interval_;
  ScopedProfileSamplingInterval profile_sampling_interval_;
};

using ScopedMadviseSampledAllocations =
    ScopedParameter<TCMalloc_Internal_GetMadviseSampledAllocations,
                    TCMalloc_Internal_SetMadviseSampledAllocations>;
using ScopedReobserveHugepageBacked =
    ScopedParameter<TCMalloc_Internal_GetReobserveHugepageBacked,
                    TCMalloc_Internal_SetReobserveHugepageBacked>;
using ScopedFillerPreferReleasedOverDonated =
    ScopedParameter<TCMalloc_Internal_GetFillerPreferReleasedOverDonated,
                    TCMalloc_Internal_SetFillerPreferReleasedOverDonated>;
using ScopedRoundEnormousAllocsToHugepage =
    ScopedParameter<TCMalloc_Internal_GetRoundEnormousAllocsToHugepage,
                    TCMalloc_Internal_SetRoundEnormousAllocsToHugepage>;
using ScopedHugeRegionPartialSubrelease =
    ScopedParameter<TCMalloc_Internal_GetHugeRegionPartialSubrelease,
                    TCMalloc_Internal_SetHugeRegionPartialSubrelease>;
using ScopedEnableUnfilteredCollapse =
    ScopedParameter<TCMalloc_Internal_GetEnableUnfilteredCollapse,
                    TCMalloc_Internal_SetEnableUnfilteredCollapse>;

inline void UnregisterRseq() {
#if TCMALLOC_INTERNAL_PERCPU_USE_RSEQ
  syscall(__NR_rseq, &tcmalloc_internal::subtle::percpu::__rseq_abi,
          sizeof(tcmalloc_internal::subtle::percpu::__rseq_abi),
          tcmalloc_internal::subtle::percpu::kRseqUnregister,
          TCMALLOC_PERCPU_RSEQ_SIGNATURE);
  // Unregistering zeroes cpu_id_start, which overlaps the top bytes of the
  // cached slab address and so clears its cached bit.  Do not rely on the
  // overlap: forget the address outright.
  tcmalloc_internal::subtle::percpu::tcmalloc_slabs = 0;
#else
  TC_BUG("rseq is is unavailable in this build");
#endif
}

// ScopedUnregisterRseq unregisters the current thread from rseq.  On
// destruction, it reregisters it with IsFast().
class ScopedUnregisterRseq {
 public:
  ScopedUnregisterRseq() {
    // Since we expect that we will be able to register the thread for rseq in
    // the destructor, verify that we can do so now.
    TC_CHECK(tcmalloc_internal::subtle::percpu::IsFast());

    UnregisterRseq();

    // Unregistering stores kCpuIdUninitialized to the cpu_id field.
    TC_CHECK_EQ(tcmalloc_internal::subtle::percpu::GetRealCpuUnsafe(),
                tcmalloc_internal::subtle::percpu::kCpuIdUninitialized);
  }

  // REQUIRES: __rseq_abi.cpu_id == kCpuIdUninitialized
  ~ScopedUnregisterRseq() {
    TC_CHECK(tcmalloc_internal::subtle::percpu::IsFast());
  }
};

// An RAII object that injects a fake CPU ID into the percpu library for as long
// as it exists.
class ScopedFakeCpuId {
 public:
  explicit ScopedFakeCpuId(const int cpu_id) {
#if TCMALLOC_INTERNAL_PERCPU_USE_RSEQ
    // Now that our unregister_rseq_ member has prevented the kernel from
    // modifying __rseq_abi, we can inject our own CPU ID.
    SetCpuId(cpu_id);
#endif
  }

  ~ScopedFakeCpuId() {
#if TCMALLOC_INTERNAL_PERCPU_USE_RSEQ
    // Undo the modification we made in the constructor, as required by
    // ~ScopedFakeCpuId.
    SetCpuId(tcmalloc_internal::subtle::percpu::kCpuIdUninitialized);
#endif
  }

  // Simulate migrating across cores.
  void SwitchTo(const int cpu_id) {
#if TCMALLOC_INTERNAL_PERCPU_USE_RSEQ
    // Now that our unregister_rseq_ member has prevented the kernel from
    // modifying __rseq_abi, we can inject our own CPU ID.
    SetCpuId(cpu_id);
#endif
  }

 private:
#if TCMALLOC_INTERNAL_PERCPU_USE_RSEQ
  // Writes `cpu_id` to every __rseq_abi field VirtualCpu::Synchronize() may
  // read, so the fake ID is observed regardless of the vCPU mode.
  static void SetCpuId(const int cpu_id) {
    auto& rseq_abi = tcmalloc_internal::subtle::percpu::__rseq_abi;
    rseq_abi.cpu_id = cpu_id;
    rseq_abi.mm_cid = cpu_id;
  }
#endif

  const ScopedUnregisterRseq unregister_rseq_;
};

// This pragma ensures that a loop does not get unrolled, in which case the
// different loop iterations would map to different call sites instead of the
// same ones as expected by some tests. Supported pragmas differ between GCC and
// Clang, which is why we need this conditional.
#if (defined(__clang__) || defined(__INTEL_COMPILER))
#define PRAGMA_NO_UNROLL _Pragma("nounroll")
#elif defined(__GNUC__)
// GCC does not always respect "#pragma unroll <N>". The most reliable approach
// is therefore to completely disable optimizations for this source file.
#pragma GCC optimize("O0")
#define PRAGMA_NO_UNROLL
#else
// If #pragma nounroll is unsupported, the test may still work by compiling with
// equivalent compiler options.
#define PRAGMA_NO_UNROLL
#endif

// Tests if the array of doubles is uniformly distributed.
// Returns the p-value of the Anderson Darling Statistic
// for the given set of sorted random doubles
// See "Evaluating the Anderson-Darling Distribution" by
// Marsaglia and Marsaglia for details.
[[nodiscard]] double AndersonDarlingTest(
    absl::Span<const double> random_sample);

template <typename Function>
[[nodiscard]] std::string PrintToString(size_t buffer_size, Function&& f) {
  std::string buf;
  absl::StringResizeAndOverwrite(buf, buffer_size, [&](char* ptr, size_t size) {
    tcmalloc_internal::Printer p(ptr, size);
    if constexpr (std::is_invocable_v<Function,
                                      tcmalloc_internal::PbtxtRegion&>) {
      tcmalloc_internal::PbtxtRegion r(p, tcmalloc_internal::kTop);
      f(r);
    } else {
      f(p);
    }
    TC_CHECK_LE(p.SpaceRequired(), size);
    return p.SpaceRequired();
  });
  return buf;
}

// Allows program state to be recorded with `setjmp` into `buf`.  It installs a
// hook into TCMalloc's logging library that `longjmp`'s back when a CHECK
// failure is triggered.
//
// This enables fuzzing to verify errors are correctly detected and handled
// gracefully without resorting to death tests.
//
// TODO(b/276896007): Remove this facility when fuzztest supports EXPECT_DEATH.
class LongJmpScope {
 public:
  LongJmpScope() {
    previous_ =
        std::exchange(tcmalloc_internal::log_message_writer, &FuzzLogWriter);
  }
  ~LongJmpScope() { tcmalloc_internal::log_message_writer = previous_; }

  inline static jmp_buf buf_;

 private:
  static void FuzzLogWriter(const char* msg, int len) {
    if (!absl::StrContains(absl::string_view(msg, len), "CHECK") ||
        absl::StrContains(absl::string_view(msg, len), "ReentrancyGuard")) {
      return;
    }

#if !defined(NDEBUG)
    tcmalloc_internal::tcmalloc_reentrancy_count = 0;
#endif
    tcmalloc_internal::log_message_writer = previous_;
    longjmp(buf_, 1);
  }

  inline static void (*previous_)(const char*, int) = nullptr;
};

[[nodiscard]] bool NamedVMAsSupported();

}  // namespace tcmalloc

#endif  // TCMALLOC_TESTING_TESTUTIL_H_

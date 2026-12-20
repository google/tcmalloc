// Copyright 2025 The TCMalloc Authors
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

#include <malloc.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <new>

#include "gtest/gtest.h"
#include "fuzztest/fuzztest.h"
#include "fuzztest/init_fuzztest.h"
#include "absl/numeric/bits.h"
#include "tcmalloc/common.h"
#include "tcmalloc/huge_region.h"
#include "tcmalloc/internal/config.h"
#include "tcmalloc/internal/logging.h"
#include "tcmalloc/parameters.h"
#include "tcmalloc/tcmalloc.h"
#include "tcmalloc/testing/testutil.h"

namespace tcmalloc::tcmalloc_internal {
namespace {

inline constexpr size_t kFuzzingMaxSize = kMaxSize * 2 + 1;

size_t GetPageSizeLog2() { return kHugePageShift; }

bool IsAligned(const void* ptr, size_t alignment) {
  return reinterpret_cast<uintptr_t>(ptr) % alignment == 0;
}

size_t PickDeleteSize(size_t min, size_t max, double scale) {
  TC_ASSERT_LE(min, max);
  TC_ASSERT_GE(max, min);
  TC_ASSERT(scale >= 0.0 && scale <= 1.0);
  const size_t result =
      min + static_cast<size_t>(static_cast<double>(max - min) * scale);
  TC_ASSERT(result >= min && result <= max);
  return result;
}

void MallocFreeSized(size_t size) {
  void* ptr = TCMallocInternalMalloc(size);
  ASSERT_TRUE(ptr != nullptr);
  TCMallocInternalFreeSized(ptr, size);
}

FUZZ_TEST(TCMalloc, MallocFreeSized)
    .WithDomains(fuzztest::InRange(size_t{0}, kFuzzingMaxSize));

void MallocReallocFreeSized(size_t a, size_t b) {
  void* ptr = TCMallocInternalMalloc(a);
  ASSERT_TRUE(ptr != nullptr);
  ptr = TCMallocInternalRealloc(ptr, b);
  ASSERT_TRUE(b == 0 || ptr != nullptr);
  TCMallocInternalFreeSized(ptr, b);
}

FUZZ_TEST(TCMalloc, MallocReallocFreeSized)
    .WithDomains(fuzztest::InRange(size_t{0}, kFuzzingMaxSize),
                 fuzztest::InRange(size_t{0}, kFuzzingMaxSize));

void AlignedAllocFreeAlignedSized(size_t alignment_log2, size_t size) {
  const size_t alignment = size_t{1} << static_cast<int>(alignment_log2);
  void* ptr = TCMallocInternalAlignedAlloc(alignment, size);
  ASSERT_TRUE(ptr != nullptr);
  ASSERT_TRUE(IsAligned(ptr, alignment));
  ASSERT_GE(TCMallocInternalMallocSize(ptr), size);
  TCMallocInternalFreeAlignedSized(ptr, alignment, size);
}

FUZZ_TEST(TCMalloc, AlignedAllocFreeAlignedSized)
    .WithDomains(fuzztest::InRange(size_t{0}, GetPageSizeLog2()),
                 fuzztest::InRange(size_t{0}, kFuzzingMaxSize));

void AlignedAllocReallocFreeSized(size_t alignment_log2, size_t a, size_t b) {
  const size_t alignment = size_t{1} << static_cast<int>(alignment_log2);
  void* ptr = TCMallocInternalAlignedAlloc(alignment, a);
  ASSERT_TRUE(ptr != nullptr);
  ptr = TCMallocInternalRealloc(ptr, b);
  ASSERT_TRUE(b == 0 || ptr != nullptr);
  TCMallocInternalFreeSized(ptr, b);
}

FUZZ_TEST(TCMalloc, AlignedAllocReallocFreeSized)
    .WithDomains(fuzztest::InRange(size_t{0}, GetPageSizeLog2()),
                 fuzztest::InRange(size_t{0}, kFuzzingMaxSize),
                 fuzztest::InRange(size_t{0}, kFuzzingMaxSize));

void AllocAtLeastFreeAllocatedSize(size_t size) {
  const auto result = TCMallocInternalAllocAtLeast(size);
  ASSERT_TRUE(result.ptr != nullptr);
  ASSERT_GE(result.size, size);
  ASSERT_EQ(TCMallocInternalMallocSize(result.ptr), result.size);
  TCMallocInternalFreeSized(result.ptr, result.size);
}

FUZZ_TEST(TCMalloc, AllocAtLeastFreeAllocatedSize)
    .WithDomains(fuzztest::InRange(size_t{0}, kFuzzingMaxSize));

void AllocAtLeastFreeRequestedSize(size_t size) {
  const auto result = TCMallocInternalAllocAtLeast(size);
  ASSERT_TRUE(result.ptr != nullptr);
  ASSERT_GE(result.size, size);
  TCMallocInternalFreeSized(result.ptr, size);
}

FUZZ_TEST(TCMalloc, AllocAtLeastFreeRequestedSize)
    .WithDomains(fuzztest::InRange(size_t{0}, kFuzzingMaxSize));

void AllocAtLeastFreeSized(size_t size, double delete_size_scale) {
  const auto result = TCMallocInternalAllocAtLeast(size);
  ASSERT_TRUE(result.ptr != nullptr);
  ASSERT_GE(result.size, size);
  TCMallocInternalFreeSized(
      result.ptr, PickDeleteSize(size, result.size, delete_size_scale));
}

FUZZ_TEST(TCMalloc, AllocAtLeastFreeSized)
    .WithDomains(fuzztest::InRange(size_t{0}, kFuzzingMaxSize),
                 fuzztest::InRange(0.0, 1.0));

void AlignedAllocAtLeastFreeAllocatedSizeAligned(size_t alignment_log2,
                                                 size_t size) {
  const size_t alignment = size_t{1} << static_cast<int>(alignment_log2);
  const auto result = TCMallocInternalAlignedAllocAtLeast(alignment, size);
  ASSERT_TRUE(result.ptr != nullptr);
  ASSERT_TRUE(IsAligned(result.ptr, alignment));
  ASSERT_GE(result.size, size);
  ASSERT_EQ(TCMallocInternalMallocSize(result.ptr), result.size);
  TCMallocInternalFreeAlignedSized(result.ptr, alignment, result.size);
}

FUZZ_TEST(TCMalloc, AlignedAllocAtLeastFreeAllocatedSizeAligned)
    .WithDomains(fuzztest::InRange(size_t{0}, GetPageSizeLog2()),
                 fuzztest::InRange(size_t{0}, kFuzzingMaxSize));

void AlignedAllocAtLeastFreeRequestedSizeAligned(size_t alignment_log2,
                                                 size_t size) {
  const size_t alignment = size_t{1} << static_cast<int>(alignment_log2);
  const auto result = TCMallocInternalAlignedAllocAtLeast(alignment, size);
  ASSERT_TRUE(result.ptr != nullptr);
  TCMallocInternalFreeAlignedSized(result.ptr, alignment, size);
}

FUZZ_TEST(TCMalloc, AlignedAllocAtLeastFreeRequestedSizeAligned)
    .WithDomains(fuzztest::InRange(size_t{0}, GetPageSizeLog2()),
                 fuzztest::InRange(size_t{0}, kFuzzingMaxSize));

void AlignedAllocAtLeastFreeSizedAligned(size_t alignment_log2, size_t size,
                                         double delete_size_scale) {
  const size_t alignment = size_t{1} << static_cast<int>(alignment_log2);
  const auto result = TCMallocInternalAlignedAllocAtLeast(alignment, size);
  ASSERT_TRUE(result.ptr != nullptr);
  TCMallocInternalFreeAlignedSized(
      result.ptr, alignment,
      PickDeleteSize(size, result.size, delete_size_scale));
}

FUZZ_TEST(TCMalloc, AlignedAllocAtLeastFreeSizedAligned)
    .WithDomains(fuzztest::InRange(size_t{0}, GetPageSizeLog2()),
                 fuzztest::InRange(size_t{0}, kFuzzingMaxSize),
                 fuzztest::InRange(0.0, 1.0));

void NewSizedDelete(size_t size) {
  void* ptr = TCMallocInternalNew(size);
  ASSERT_TRUE(ptr != nullptr);
  ASSERT_GE(TCMallocInternalMallocSize(ptr), size);
  TCMallocInternalDeleteSized(ptr, size);
}

FUZZ_TEST(TCMalloc, NewSizedDelete)
    .WithDomains(fuzztest::InRange(size_t{0}, kFuzzingMaxSize));

void AlignedNewDelete(size_t size, std::align_val_t align) {
  void* ptr = TCMallocInternalNewAligned(size, align);
  ASSERT_TRUE(ptr != nullptr);
  ASSERT_TRUE(IsAligned(ptr, static_cast<size_t>(align)));
  TCMallocInternalDeleteAligned(ptr, align);
}

FUZZ_TEST(TCMalloc, AlignedNewDelete)
    .WithDomains(fuzztest::InRange(size_t{0}, kFuzzingMaxSize),
                 fuzztest::Map(
                     [](size_t v) {
                       return static_cast<std::align_val_t>(1ULL << v);
                     },
                     fuzztest::InRange<size_t>(0, GetPageSizeLog2())));

void AlignedNewSizedDelete(size_t size, std::align_val_t align) {
  void* ptr = TCMallocInternalNewAligned(size, align);
  ASSERT_TRUE(ptr != nullptr);
  ASSERT_TRUE(IsAligned(ptr, static_cast<size_t>(align)));
  ASSERT_GE(TCMallocInternalMallocSize(ptr), size);
  TCMallocInternalDeleteSizedAligned(ptr, size, align);
}

TEST(TCMallocFuzzTest, AlignedNewSizedDeleteRegression) {
  AlignedNewSizedDelete(0, std::align_val_t{1});
  AlignedNewSizedDelete(0, std::align_val_t{2097152});
}

FUZZ_TEST(TCMalloc, AlignedNewSizedDelete)
    .WithDomains(fuzztest::InRange(size_t{0}, kFuzzingMaxSize),
                 fuzztest::Map(
                     [](size_t v) {
                       return static_cast<std::align_val_t>(1ULL << v);
                     },
                     fuzztest::InRange<size_t>(0, GetPageSizeLog2())));

void SizeReturningNewDeleteAllocatedSize(size_t size) {
  const auto ptr = TCMallocInternalSizeReturningNew(size);
  ASSERT_TRUE(ptr.p != nullptr);
  ASSERT_GE(ptr.n, size);
  ASSERT_GE(nallocx(size, 0), ptr.n);
  ASSERT_EQ(TCMallocInternalMallocSize(ptr.p), ptr.n);
  TCMallocInternalDeleteSized(ptr.p, ptr.n);
}

FUZZ_TEST(TCMalloc, SizeReturningNewDeleteAllocatedSize)
    .WithDomains(fuzztest::InRange(size_t{0}, kFuzzingMaxSize));

void SizeReturningNewDeleteRequestedSize(size_t size) {
  const auto ptr = TCMallocInternalSizeReturningNew(size);
  ASSERT_TRUE(ptr.p != nullptr);
  ASSERT_GE(ptr.n, size);
  TCMallocInternalDeleteSized(ptr.p, size);
}

FUZZ_TEST(TCMalloc, SizeReturningNewDeleteRequestedSize)
    .WithDomains(fuzztest::InRange(size_t{0}, kFuzzingMaxSize));

void SizeReturningNewDeleteSized(size_t size, double delete_size_scale) {
  const auto ptr = TCMallocInternalSizeReturningNew(size);
  ASSERT_TRUE(ptr.p != nullptr);
  ASSERT_GE(ptr.n, size);
  TCMallocInternalDeleteSized(ptr.p,
                              PickDeleteSize(size, ptr.n, delete_size_scale));
}

FUZZ_TEST(TCMalloc, SizeReturningNewDeleteSized)
    .WithDomains(fuzztest::InRange(size_t{0}, kFuzzingMaxSize),
                 fuzztest::InRange(0.0, 1.0));

void SizeReturningNewAlignedDeleteAllocatedSizeAligned(size_t alignment_log2,
                                                       size_t size) {
  const size_t alignment = size_t{1} << static_cast<int>(alignment_log2);
  const auto ptr = TCMallocInternalSizeReturningNewAligned(
      size, static_cast<std::align_val_t>(alignment));
  ASSERT_TRUE(ptr.p != nullptr);
  ASSERT_TRUE(IsAligned(ptr.p, alignment));
  ASSERT_GE(ptr.n, size);
  ASSERT_GE(nallocx(size, MALLOCX_LG_ALIGN(static_cast<int>(alignment_log2))),
            ptr.n);
  ASSERT_EQ(TCMallocInternalMallocSize(ptr.p), ptr.n);
  TCMallocInternalDeleteSizedAligned(ptr.p, ptr.n,
                                     static_cast<std::align_val_t>(alignment));
}

FUZZ_TEST(TCMalloc, SizeReturningNewAlignedDeleteAllocatedSizeAligned)
    .WithDomains(fuzztest::InRange(size_t{0}, GetPageSizeLog2()),
                 fuzztest::InRange(size_t{0}, kFuzzingMaxSize));

void SizeReturningNewAlignedDeleteRequestedSizeAligned(size_t alignment_log2,
                                                       size_t size) {
  const size_t alignment = size_t{1} << static_cast<int>(alignment_log2);
  const auto ptr = TCMallocInternalSizeReturningNewAligned(
      size, static_cast<std::align_val_t>(alignment));
  ASSERT_TRUE(ptr.p != nullptr);
  ASSERT_TRUE(IsAligned(ptr.p, alignment));
  ASSERT_GE(ptr.n, size);
  TCMallocInternalDeleteSizedAligned(ptr.p, size,
                                     static_cast<std::align_val_t>(alignment));
}

FUZZ_TEST(TCMalloc, SizeReturningNewAlignedDeleteRequestedSizeAligned)
    .WithDomains(fuzztest::InRange(size_t{0}, GetPageSizeLog2()),
                 fuzztest::InRange(size_t{0}, kFuzzingMaxSize));

void SizeReturningNewAlignedDeleteSizedAligned(size_t alignment_log2,
                                               size_t size,
                                               double delete_size_scale) {
  const size_t alignment = size_t{1} << static_cast<int>(alignment_log2);
  const auto ptr = TCMallocInternalSizeReturningNewAligned(
      size, static_cast<std::align_val_t>(alignment));
  ASSERT_TRUE(ptr.p != nullptr);
  ASSERT_TRUE(IsAligned(ptr.p, alignment));
  ASSERT_GE(ptr.n, size);
  TCMallocInternalDeleteSizedAligned(
      ptr.p, PickDeleteSize(size, ptr.n, delete_size_scale),
      static_cast<std::align_val_t>(alignment));
}

FUZZ_TEST(TCMalloc, SizeReturningNewAlignedDeleteSizedAligned)
    .WithDomains(fuzztest::InRange(size_t{0}, GetPageSizeLog2()),
                 fuzztest::InRange(size_t{0}, kFuzzingMaxSize),
                 fuzztest::InRange(0.0, 1.0));

size_t GetSystemPageSize() { return static_cast<size_t>(getpagesize()); }

// Returns an element size such that n * elem_size overflows size_t.
size_t OverflowingElementSize(size_t n) {
  TC_ASSERT_GE(n, 2);
  return std::numeric_limits<size_t>::max() / n + 1;
}

void PosixMemalignFreeAlignedSized(size_t alignment_log2, size_t size) {
  const size_t alignment = size_t{1} << static_cast<int>(alignment_log2);
  char sentinel;
  void* ptr = &sentinel;
  const int result = TCMallocInternalPosixMemalign(&ptr, alignment, size);
  if (alignment < sizeof(void*)) {
    ASSERT_EQ(result, EINVAL);
    ASSERT_EQ(ptr, &sentinel);
    return;
  }
  ASSERT_EQ(result, 0);
  ASSERT_TRUE(ptr != nullptr);
  ASSERT_TRUE(IsAligned(ptr, alignment));
  ASSERT_GE(TCMallocInternalMallocSize(ptr), size);
  TCMallocInternalFreeAlignedSized(ptr, alignment, size);
}

FUZZ_TEST(TCMalloc, PosixMemalignFreeAlignedSized)
    .WithDomains(fuzztest::InRange(size_t{0}, GetPageSizeLog2()),
                 fuzztest::InRange(size_t{0}, kFuzzingMaxSize));

void PosixMemalignRejectsBadAlignment(size_t alignment, size_t size) {
  char sentinel;
  void* ptr = &sentinel;
  const int result = TCMallocInternalPosixMemalign(&ptr, alignment, size);
  if (alignment % sizeof(void*) != 0 || !absl::has_single_bit(alignment)) {
    ASSERT_EQ(result, EINVAL);
    ASSERT_EQ(ptr, &sentinel);
    return;
  }
  if (alignment > kHugePageSize) {
    ASSERT_EQ(result, ENOMEM);
    ASSERT_EQ(ptr, &sentinel);
    return;
  }
  ASSERT_EQ(result, 0);
  ASSERT_TRUE(IsAligned(ptr, alignment));
  TCMallocInternalFree(ptr);
}

FUZZ_TEST(TCMalloc, PosixMemalignRejectsBadAlignment)
    .WithDomains(fuzztest::Arbitrary<size_t>(),
                 fuzztest::InRange(size_t{0}, kFuzzingMaxSize));

void OverHugePageAlignment(size_t alignment_log2, size_t size,
                           uint8_t hot_cold) {
  const size_t alignment = size_t{1} << alignment_log2;
  const auto align = static_cast<std::align_val_t>(alignment);
  const auto access = static_cast<hot_cold_t>(hot_cold);

  for (auto fn :
       {TCMallocInternalMemalign, TCMallocInternal_alloc_token_0_memalign,
        TCMallocInternal_alloc_token_1_memalign, TCMallocInternalAlignedAlloc,
        TCMallocInternal_alloc_token_0_aligned_alloc,
        TCMallocInternal_alloc_token_1_aligned_alloc}) {
    errno = 0;
    ASSERT_EQ(fn(alignment, size), nullptr);
    ASSERT_EQ(errno, ENOMEM);
  }

  errno = 0;
  const auto at_least = TCMallocInternalAlignedAllocAtLeast(alignment, size);
  ASSERT_EQ(at_least.ptr, nullptr);
  ASSERT_EQ(at_least.size, 0);
  ASSERT_EQ(errno, ENOMEM);

  for (auto fn : {TCMallocInternalPosixMemalign,
                  TCMallocInternal_alloc_token_0_posix_memalign,
                  TCMallocInternal_alloc_token_1_posix_memalign}) {
    char sentinel;
    void* ptr = &sentinel;
    ASSERT_EQ(fn(&ptr, alignment, size), ENOMEM);
    ASSERT_EQ(ptr, &sentinel);
  }

  for (auto fn :
       {TCMallocInternalNewAlignedNothrow,
        TCMallocInternal_alloc_token_0__ZnwmSt11align_val_tRKSt9nothrow_t,
        TCMallocInternal_alloc_token_1__ZnwmSt11align_val_tRKSt9nothrow_t,
        TCMallocInternalNewArrayAlignedNothrow,
        TCMallocInternal_alloc_token_0__ZnamSt11align_val_tRKSt9nothrow_t,
        TCMallocInternal_alloc_token_1__ZnamSt11align_val_tRKSt9nothrow_t}) {
    ASSERT_EQ(fn(size, align, std::nothrow), nullptr);
  }
  for (
      auto fn :
      {TCMallocInternalNewAlignedHotColdNothrow,
       TCMallocInternal_alloc_token_0__ZnwmSt11align_val_tRKSt9nothrow_t12__hot_cold_t,
       TCMallocInternal_alloc_token_1__ZnwmSt11align_val_tRKSt9nothrow_t12__hot_cold_t,
       TCMallocInternalNewArrayAlignedHotColdNothrow,
       TCMallocInternal_alloc_token_0__ZnamSt11align_val_tRKSt9nothrow_t12__hot_cold_t,
       TCMallocInternal_alloc_token_1__ZnamSt11align_val_tRKSt9nothrow_t12__hot_cold_t}) {
    ASSERT_EQ(fn(size, align, std::nothrow, access), nullptr);
  }
}

FUZZ_TEST(TCMalloc, OverHugePageAlignment)
    .WithDomains(fuzztest::InRange<size_t>(kHugePageShift + 1,
                                           std::numeric_limits<size_t>::digits -
                                               1),
                 fuzztest::InRange(size_t{0}, kFuzzingMaxSize),
                 fuzztest::Arbitrary<uint8_t>());

void MemalignFree(size_t alignment_log2, size_t size) {
  const size_t alignment = size_t{1} << static_cast<int>(alignment_log2);
  void* ptr = TCMallocInternalMemalign(alignment, size);
  ASSERT_TRUE(ptr != nullptr);
  ASSERT_TRUE(IsAligned(ptr, alignment));
  ASSERT_GE(TCMallocInternalMallocSize(ptr), size);
  TCMallocInternalFree(ptr);
}

FUZZ_TEST(TCMalloc, MemalignFree)
    .WithDomains(fuzztest::InRange(size_t{0}, GetPageSizeLog2()),
                 fuzztest::InRange(size_t{0}, kFuzzingMaxSize));

void VallocFree(size_t size) {
  void* ptr = TCMallocInternalValloc(size);
  ASSERT_TRUE(ptr != nullptr);
  ASSERT_TRUE(IsAligned(ptr, GetSystemPageSize()));
  ASSERT_GE(TCMallocInternalMallocSize(ptr), size);
  TCMallocInternalFree(ptr);
}

FUZZ_TEST(TCMalloc, VallocFree)
    .WithDomains(fuzztest::InRange(size_t{0}, kFuzzingMaxSize));

void PvallocFree(size_t size) {
  const size_t page_size = GetSystemPageSize();
  // pvalloc rounds the request up to a whole page, and pvalloc(0) is one page.
  const size_t rounded =
      std::max(size + page_size - 1, page_size) & ~(page_size - 1);
  for (auto fn :
       {TCMallocInternalPvalloc, TCMallocInternal_alloc_token_0_pvalloc,
        TCMallocInternal_alloc_token_1_pvalloc}) {
    void* ptr = fn(size);
    ASSERT_TRUE(ptr != nullptr);
    ASSERT_TRUE(IsAligned(ptr, page_size));
    ASSERT_GE(TCMallocInternalMallocSize(ptr), rounded);
    TCMallocInternalFree(ptr);
  }
}

FUZZ_TEST(TCMalloc, PvallocFree)
    .WithDomains(fuzztest::InRange(size_t{0}, kFuzzingMaxSize));

void FillPattern(void* ptr, size_t size) {
  auto* bytes = static_cast<unsigned char*>(ptr);
  for (size_t i = 0; i < size; ++i) {
    bytes[i] = static_cast<unsigned char>(i);
  }
}

bool MatchesPattern(const void* ptr, size_t size) {
  const auto* bytes = static_cast<const unsigned char*>(ptr);
  for (size_t i = 0; i < size; ++i) {
    if (bytes[i] != static_cast<unsigned char>(i)) return false;
  }
  return true;
}

void EnormousAllocationsFail(size_t size, size_t old_size,
                             size_t alignment_log2, uint8_t hot_cold) {
  for (auto fn :
       {TCMallocInternalMalloc, TCMallocInternal_alloc_token_0_malloc,
        TCMallocInternal_alloc_token_1_malloc, TCMallocInternalValloc,
        TCMallocInternal_alloc_token_0_valloc,
        TCMallocInternal_alloc_token_1_valloc, TCMallocInternalPvalloc,
        TCMallocInternal_alloc_token_0_pvalloc,
        TCMallocInternal_alloc_token_1_pvalloc}) {
    errno = 0;
    void* ptr = fn(size);
    EXPECT_EQ(ptr, nullptr);
    EXPECT_EQ(errno, ENOMEM);
    TCMallocInternalFree(ptr);
  }

  for (auto fn : {TCMallocInternalCalloc, TCMallocInternal_alloc_token_0_calloc,
                  TCMallocInternal_alloc_token_1_calloc}) {
    errno = 0;
    EXPECT_EQ(fn(1, size), nullptr);
    EXPECT_EQ(errno, ENOMEM);

    errno = 0;
    EXPECT_EQ(fn(size, 1), nullptr);
    EXPECT_EQ(errno, ENOMEM);
  }

  const size_t alignment = size_t{1} << alignment_log2;
  for (auto fn :
       {TCMallocInternalMemalign, TCMallocInternal_alloc_token_0_memalign,
        TCMallocInternal_alloc_token_1_memalign, TCMallocInternalAlignedAlloc,
        TCMallocInternal_alloc_token_0_aligned_alloc,
        TCMallocInternal_alloc_token_1_aligned_alloc}) {
    errno = 0;
    EXPECT_EQ(fn(alignment, size), nullptr);
    EXPECT_EQ(errno, ENOMEM);
  }

  for (auto fn : {TCMallocInternalPosixMemalign,
                  TCMallocInternal_alloc_token_0_posix_memalign,
                  TCMallocInternal_alloc_token_1_posix_memalign}) {
    char sentinel;
    void* ptr = &sentinel;
    const int result = fn(&ptr, alignment, size);
    EXPECT_EQ(result, alignment < sizeof(void*) ? EINVAL : ENOMEM);
    EXPECT_EQ(ptr, &sentinel);
  }

  errno = 0;
  const auto at_least = TCMallocInternalAllocAtLeast(size);
  EXPECT_EQ(at_least.ptr, nullptr);
  EXPECT_EQ(at_least.size, 0);
  EXPECT_EQ(errno, ENOMEM);

  errno = 0;
  const auto aligned_at_least =
      TCMallocInternalAlignedAllocAtLeast(alignment, size);
  EXPECT_EQ(aligned_at_least.ptr, nullptr);
  EXPECT_EQ(aligned_at_least.size, 0);
  EXPECT_EQ(errno, ENOMEM);

  void* old_ptr = TCMallocInternalMalloc(old_size);
  ASSERT_NE(old_ptr, nullptr);
  FillPattern(old_ptr, old_size);
  for (auto fn :
       {TCMallocInternalRealloc, TCMallocInternal_alloc_token_0_realloc,
        TCMallocInternal_alloc_token_1_realloc}) {
    errno = 0;
    EXPECT_EQ(fn(nullptr, size), nullptr);
    EXPECT_EQ(errno, ENOMEM);

    errno = 0;
    EXPECT_EQ(fn(old_ptr, size), nullptr);
    EXPECT_EQ(errno, ENOMEM);
    ASSERT_TRUE(MatchesPattern(old_ptr, old_size));
  }
  for (auto fn : {TCMallocInternalReallocArray,
                  TCMallocInternal_alloc_token_0_reallocarray,
                  TCMallocInternal_alloc_token_1_reallocarray}) {
    errno = 0;
    EXPECT_EQ(fn(nullptr, 1, size), nullptr);
    EXPECT_EQ(errno, ENOMEM);

    errno = 0;
    EXPECT_EQ(fn(nullptr, size, 1), nullptr);
    EXPECT_EQ(errno, ENOMEM);

    errno = 0;
    EXPECT_EQ(fn(old_ptr, 1, size), nullptr);
    EXPECT_EQ(errno, ENOMEM);
    ASSERT_TRUE(MatchesPattern(old_ptr, old_size));

    errno = 0;
    EXPECT_EQ(fn(old_ptr, size, 1), nullptr);
    EXPECT_EQ(errno, ENOMEM);
    ASSERT_TRUE(MatchesPattern(old_ptr, old_size));
  }
  TCMallocInternalFreeSized(old_ptr, old_size);

  const auto align = static_cast<std::align_val_t>(alignment);
  const auto access = static_cast<hot_cold_t>(hot_cold);
  for (auto fn : {TCMallocInternalNewNothrow,
                  TCMallocInternal_alloc_token_0__ZnwmRKSt9nothrow_t,
                  TCMallocInternal_alloc_token_1__ZnwmRKSt9nothrow_t,
                  TCMallocInternalNewArrayNothrow,
                  TCMallocInternal_alloc_token_0__ZnamRKSt9nothrow_t,
                  TCMallocInternal_alloc_token_1__ZnamRKSt9nothrow_t}) {
    EXPECT_EQ(fn(size, std::nothrow), nullptr);
  }
  for (auto fn :
       {TCMallocInternalNewAlignedNothrow,
        TCMallocInternal_alloc_token_0__ZnwmSt11align_val_tRKSt9nothrow_t,
        TCMallocInternal_alloc_token_1__ZnwmSt11align_val_tRKSt9nothrow_t,
        TCMallocInternalNewArrayAlignedNothrow,
        TCMallocInternal_alloc_token_0__ZnamSt11align_val_tRKSt9nothrow_t,
        TCMallocInternal_alloc_token_1__ZnamSt11align_val_tRKSt9nothrow_t}) {
    EXPECT_EQ(fn(size, align, std::nothrow), nullptr);
  }
  for (auto fn :
       {TCMallocInternalNewHotColdNothrow,
        TCMallocInternal_alloc_token_0__ZnwmRKSt9nothrow_t12__hot_cold_t,
        TCMallocInternal_alloc_token_1__ZnwmRKSt9nothrow_t12__hot_cold_t,
        TCMallocInternalNewArrayHotColdNothrow,
        TCMallocInternal_alloc_token_0__ZnamRKSt9nothrow_t12__hot_cold_t,
        TCMallocInternal_alloc_token_1__ZnamRKSt9nothrow_t12__hot_cold_t}) {
    EXPECT_EQ(fn(size, std::nothrow, access), nullptr);
  }
  for (
      auto fn :
      {TCMallocInternalNewAlignedHotColdNothrow,
       TCMallocInternal_alloc_token_0__ZnwmSt11align_val_tRKSt9nothrow_t12__hot_cold_t,
       TCMallocInternal_alloc_token_1__ZnwmSt11align_val_tRKSt9nothrow_t12__hot_cold_t,
       TCMallocInternalNewArrayAlignedHotColdNothrow,
       TCMallocInternal_alloc_token_0__ZnamSt11align_val_tRKSt9nothrow_t12__hot_cold_t,
       TCMallocInternal_alloc_token_1__ZnamSt11align_val_tRKSt9nothrow_t12__hot_cold_t}) {
    EXPECT_EQ(fn(size, align, std::nothrow, access), nullptr);
  }
}

FUZZ_TEST(TCMalloc, EnormousAllocationsFail)
    .WithDomains(fuzztest::InRange<size_t>(std::numeric_limits<ssize_t>::max(),
                                           std::numeric_limits<size_t>::max()),
                 fuzztest::InRange<size_t>(0, kFuzzingMaxSize),
                 fuzztest::InRange<size_t>(0, GetPageSizeLog2()),
                 fuzztest::Arbitrary<uint8_t>());

void CallocCfree(size_t n, size_t elem_size) {
  void* ptr = TCMallocInternalCalloc(n, elem_size);
  ASSERT_TRUE(ptr != nullptr);
  const size_t size = n * elem_size;
  ASSERT_GE(TCMallocInternalMallocSize(ptr), size);
  const auto* bytes = static_cast<const unsigned char*>(ptr);
  ASSERT_TRUE(
      std::all_of(bytes, bytes + size, [](unsigned char b) { return b == 0; }));
  TCMallocInternalCfree(ptr);
}

FUZZ_TEST(TCMalloc, CallocCfree)
    .WithDomains(fuzztest::InRange(size_t{0}, size_t{1024}),
                 fuzztest::InRange(size_t{0}, size_t{512}));

void CallocOverflow(size_t n) {
  for (auto fn : {TCMallocInternalCalloc, TCMallocInternal_alloc_token_0_calloc,
                  TCMallocInternal_alloc_token_1_calloc}) {
    errno = 0;
    void* ptr = fn(n, OverflowingElementSize(n));
    ASSERT_TRUE(ptr == nullptr);
    ASSERT_EQ(errno, ENOMEM);
  }
}

FUZZ_TEST(TCMalloc, CallocOverflow)
    .WithDomains(fuzztest::InRange(size_t{2},
                                   std::numeric_limits<size_t>::max()));

void MallocReallocArrayFree(size_t old_size, size_t n, size_t elem_size) {
  void* ptr = TCMallocInternalMalloc(old_size);
  ASSERT_TRUE(ptr != nullptr);
  FillPattern(ptr, old_size);
  const size_t new_size = n * elem_size;
  ptr = TCMallocInternalReallocArray(ptr, n, elem_size);
  if (new_size == 0) {
    ASSERT_TRUE(ptr == nullptr);
    return;
  }
  ASSERT_TRUE(ptr != nullptr);
  ASSERT_GE(TCMallocInternalMallocSize(ptr), new_size);
  ASSERT_TRUE(MatchesPattern(ptr, std::min(old_size, new_size)));
  TCMallocInternalFree(ptr);
}

FUZZ_TEST(TCMalloc, MallocReallocArrayFree)
    .WithDomains(fuzztest::InRange(size_t{0}, kFuzzingMaxSize),
                 fuzztest::InRange(size_t{0}, size_t{1024}),
                 fuzztest::InRange(size_t{0}, size_t{512}));

void ReallocArrayOverflowKeepsOriginal(size_t old_size, size_t n) {
  void* ptr = TCMallocInternalMalloc(old_size);
  ASSERT_TRUE(ptr != nullptr);
  FillPattern(ptr, old_size);
  for (auto fn : {TCMallocInternalReallocArray,
                  TCMallocInternal_alloc_token_0_reallocarray,
                  TCMallocInternal_alloc_token_1_reallocarray}) {
    errno = 0;
    ASSERT_TRUE(fn(ptr, n, OverflowingElementSize(n)) == nullptr);
    ASSERT_EQ(errno, ENOMEM);
    ASSERT_TRUE(MatchesPattern(ptr, old_size));
  }
  TCMallocInternalFreeSized(ptr, old_size);
}

FUZZ_TEST(TCMalloc, ReallocArrayOverflowKeepsOriginal)
    .WithDomains(fuzztest::InRange(size_t{0}, kFuzzingMaxSize),
                 fuzztest::InRange(size_t{2},
                                   std::numeric_limits<size_t>::max()));

void ReallocArrayFromNull(size_t n, size_t elem_size) {
  void* ptr = TCMallocInternalReallocArray(nullptr, n, elem_size);
  ASSERT_TRUE(ptr != nullptr);
  ASSERT_GE(TCMallocInternalMallocSize(ptr), n * elem_size);
  TCMallocInternalFree(ptr);
}

FUZZ_TEST(TCMalloc, ReallocArrayFromNull)
    .WithDomains(fuzztest::InRange(size_t{0}, size_t{1024}),
                 fuzztest::InRange(size_t{0}, size_t{512}));

void MallocSdallocx(size_t size) {
  void* ptr = TCMallocInternalMalloc(size);
  ASSERT_TRUE(ptr != nullptr);
  TCMallocInternalSdallocx(ptr, size, /*flags=*/0);
}

FUZZ_TEST(TCMalloc, MallocSdallocx)
    .WithDomains(fuzztest::InRange(size_t{0}, kFuzzingMaxSize));

// MALLOCX_LG_ALIGN(0) is indistinguishable from "no alignment", and a sized
// deallocation of an aligned_alloc() object must carry its alignment, so the
// domain starts at 1.
//
// TODO(b/250680104): Start the domain at 0 once sdallocx no longer treats
// MALLOCX_LG_ALIGN(0) as alignof(std::max_align_t).
void AlignedAllocSdallocx(size_t alignment_log2, size_t size) {
  const size_t alignment = size_t{1} << static_cast<int>(alignment_log2);
  void* ptr = TCMallocInternalAlignedAlloc(alignment, size);
  ASSERT_TRUE(ptr != nullptr);
  TCMallocInternalSdallocx(ptr, size,
                           MALLOCX_LG_ALIGN(static_cast<int>(alignment_log2)));
}

FUZZ_TEST(TCMalloc, AlignedAllocSdallocx)
    .WithDomains(fuzztest::InRange(size_t{1}, GetPageSizeLog2()),
                 fuzztest::InRange(size_t{0}, kFuzzingMaxSize));

void NallocxIsMonotonic(size_t alignment_log2, size_t a, size_t b) {
  const size_t alignment =
      std::min(size_t{1} << static_cast<int>(alignment_log2), kPageSize);
  const int flags = MALLOCX_LG_ALIGN(static_cast<int>(alignment_log2));
  const size_t lo = std::min(a, b);
  const size_t hi = std::max(a, b);
  const size_t rounded_lo = nallocx(lo, flags);
  const size_t rounded_hi = nallocx(hi, flags);
  ASSERT_GT(rounded_lo, 0);
  ASSERT_GE(rounded_lo, lo);
  ASSERT_EQ(rounded_lo % alignment, 0);
  ASSERT_LE(rounded_lo, rounded_hi);
  ASSERT_EQ(rounded_hi % alignment, 0);
}

FUZZ_TEST(TCMalloc, NallocxIsMonotonic)
    .WithDomains(fuzztest::InRange(size_t{0}, GetPageSizeLog2()),
                 fuzztest::InRange(size_t{0}, kFuzzingMaxSize),
                 fuzztest::InRange(size_t{0}, kFuzzingMaxSize));

void MallocSizeAndOwnership(size_t size) {
  using Ownership = MallocExtension::Ownership;
  ASSERT_EQ(TCMallocInternalMallocSize(nullptr), size_t{0});
  ASSERT_EQ(MallocExtension::GetOwnership(nullptr), Ownership::kNotOwned);
  ASSERT_EQ(MallocExtension::GetOwnership(&size), Ownership::kNotOwned);
  void* ptr = TCMallocInternalMalloc(size);
  ASSERT_TRUE(ptr != nullptr);
  ASSERT_EQ(MallocExtension::GetOwnership(ptr), Ownership::kOwned);
  ASSERT_GE(TCMallocInternalMallocSize(ptr), size);
  TCMallocInternalFreeSized(ptr, size);
}

FUZZ_TEST(TCMalloc, MallocSizeAndOwnership)
    .WithDomains(fuzztest::InRange(size_t{0}, kFuzzingMaxSize));

void MallInfoTrimOpt(size_t size, size_t pad, int cmd, int value) {
  void* ptr = TCMallocInternalMalloc(size);
  ASSERT_TRUE(ptr != nullptr);
#if defined(TCMALLOC_HAVE_STRUCT_MALLINFO) || \
    defined(TCMALLOC_HAVE_STRUCT_MALLINFO2)
  const size_t allocated = TCMallocInternalMallocSize(ptr);
#endif
#if defined(TCMALLOC_HAVE_STRUCT_MALLINFO)
  // The int-typed fields truncate, but this process stays far below 2 GiB.
  const struct mallinfo info = TCMallocInternalMallInfo();
  ASSERT_GE(info.arena, static_cast<int>(allocated));
  ASSERT_LE(info.uordblks + info.fordblks, info.arena);
#endif
#if defined(TCMALLOC_HAVE_STRUCT_MALLINFO2)
  const struct mallinfo2 info2 = TCMallocInternalMallInfo2();
  ASSERT_GE(info2.arena, allocated);
  ASSERT_LE(info2.uordblks + info2.fordblks, info2.arena);
#endif
  const int trimmed = TCMallocInternalMallocTrim(pad);
  ASSERT_TRUE(trimmed == 0 || trimmed == 1);
  ASSERT_EQ(TCMallocInternalMallOpt(cmd, value), 1);
  TCMallocInternalFree(ptr);
}

FUZZ_TEST(TCMalloc, MallInfoTrimOpt)
    .WithDomains(fuzztest::InRange(size_t{0}, kFuzzingMaxSize),
                 fuzztest::Arbitrary<size_t>(), fuzztest::Arbitrary<int>(),
                 fuzztest::Arbitrary<int>());

TEST(TCMallocFuzzTest, MallocStatsAndMallocInfo) {
  void* ptr = TCMallocInternalMalloc(1);
  ASSERT_TRUE(ptr != nullptr);
  TCMallocInternalMallocStats();
  char* buf;
  size_t len;
  FILE* fp = open_memstream(&buf, &len);
  ASSERT_TRUE(fp != nullptr);
  EXPECT_EQ(TCMallocInternalMallocInfo(0, fp), 0);
  ASSERT_EQ(fclose(fp), 0);
  EXPECT_STREQ(buf, "<malloc></malloc>\n");
  free(buf);
  TCMallocInternalFreeSized(ptr, 1);
}

void NewNothrowDelete(size_t size) {
  void* ptr = TCMallocInternalNewNothrow(size, std::nothrow);
  ASSERT_TRUE(ptr != nullptr);
  TCMallocInternalDeleteNothrow(ptr, std::nothrow);
  ptr = TCMallocInternalNewNothrow(size, std::nothrow);
  ASSERT_TRUE(ptr != nullptr);
  TCMallocInternalDeleteSized(ptr, size);
}

FUZZ_TEST(TCMalloc, NewNothrowDelete)
    .WithDomains(fuzztest::InRange(size_t{0}, kFuzzingMaxSize));

void NewAlignedNothrowDeleteAligned(size_t size, size_t alignment_log2) {
  const auto align = static_cast<std::align_val_t>(size_t{1} << alignment_log2);
  void* ptr = TCMallocInternalNewAlignedNothrow(size, align, std::nothrow);
  ASSERT_TRUE(ptr != nullptr);
  ASSERT_TRUE(IsAligned(ptr, static_cast<size_t>(align)));
  TCMallocInternalDeleteAlignedNothrow(ptr, align, std::nothrow);
  ptr = TCMallocInternalNewAlignedNothrow(size, align, std::nothrow);
  ASSERT_TRUE(ptr != nullptr);
  TCMallocInternalDeleteSizedAligned(ptr, size, align);
}

FUZZ_TEST(TCMalloc, NewAlignedNothrowDeleteAligned)
    .WithDomains(fuzztest::InRange(size_t{0}, kFuzzingMaxSize),
                 fuzztest::InRange(size_t{0}, GetPageSizeLog2()));

void NewHotColdDeleteSized(size_t size, uint8_t hot_cold) {
  const auto access = static_cast<hot_cold_t>(hot_cold);
  void* ptr = TCMallocInternalNewHotCold(size, access);
  ASSERT_TRUE(ptr != nullptr);
  TCMallocInternalDeleteSized(ptr, size);
  ptr = TCMallocInternalNewHotColdNothrow(size, std::nothrow, access);
  ASSERT_TRUE(ptr != nullptr);
  TCMallocInternalDelete(ptr);
}

FUZZ_TEST(TCMalloc, NewHotColdDeleteSized)
    .WithDomains(fuzztest::InRange(size_t{0}, kFuzzingMaxSize),
                 fuzztest::Arbitrary<uint8_t>());

void NewAlignedHotColdDeleteSizedAligned(size_t size, size_t alignment_log2,
                                         uint8_t hot_cold) {
  const auto align = static_cast<std::align_val_t>(size_t{1} << alignment_log2);
  const auto access = static_cast<hot_cold_t>(hot_cold);
  void* ptr = TCMallocInternalNewAlignedHotCold(size, align, access);
  ASSERT_TRUE(ptr != nullptr);
  ASSERT_TRUE(IsAligned(ptr, static_cast<size_t>(align)));
  TCMallocInternalDeleteSizedAligned(ptr, size, align);
  ptr = TCMallocInternalNewAlignedHotColdNothrow(size, align, std::nothrow,
                                                 access);
  ASSERT_TRUE(ptr != nullptr);
  ASSERT_TRUE(IsAligned(ptr, static_cast<size_t>(align)));
  TCMallocInternalDeleteAligned(ptr, align);
}

FUZZ_TEST(TCMalloc, NewAlignedHotColdDeleteSizedAligned)
    .WithDomains(fuzztest::InRange(size_t{0}, kFuzzingMaxSize),
                 fuzztest::InRange(size_t{0}, GetPageSizeLog2()),
                 fuzztest::Arbitrary<uint8_t>());

void NewArrayDeleteArray(size_t size, uint8_t hot_cold) {
  const auto access = static_cast<hot_cold_t>(hot_cold);
  void* ptr = TCMallocInternalNewArray(size);
  ASSERT_TRUE(ptr != nullptr);
  TCMallocInternalDeleteArraySized(ptr, size);
  ptr = TCMallocInternalNewArrayNothrow(size, std::nothrow);
  ASSERT_TRUE(ptr != nullptr);
  TCMallocInternalDeleteArrayNothrow(ptr, std::nothrow);
  ptr = TCMallocInternalNewArrayHotCold(size, access);
  ASSERT_TRUE(ptr != nullptr);
  TCMallocInternalDeleteArray(ptr);
  ptr = TCMallocInternalNewArrayHotColdNothrow(size, std::nothrow, access);
  ASSERT_TRUE(ptr != nullptr);
  TCMallocInternalDeleteArraySized(ptr, size);
}

FUZZ_TEST(TCMalloc, NewArrayDeleteArray)
    .WithDomains(fuzztest::InRange(size_t{0}, kFuzzingMaxSize),
                 fuzztest::Arbitrary<uint8_t>());

void NewArrayAlignedDeleteArrayAligned(size_t size, size_t alignment_log2,
                                       uint8_t hot_cold) {
  const auto align = static_cast<std::align_val_t>(size_t{1} << alignment_log2);
  const auto access = static_cast<hot_cold_t>(hot_cold);
  void* ptr = TCMallocInternalNewArrayAligned(size, align);
  ASSERT_TRUE(ptr != nullptr);
  ASSERT_TRUE(IsAligned(ptr, static_cast<size_t>(align)));
  TCMallocInternalDeleteArraySizedAligned(ptr, size, align);
  ptr = TCMallocInternalNewArrayAlignedNothrow(size, align, std::nothrow);
  ASSERT_TRUE(ptr != nullptr);
  TCMallocInternalDeleteArrayAlignedNothrow(ptr, align, std::nothrow);
  ptr = TCMallocInternalNewArrayAlignedHotCold(size, align, access);
  ASSERT_TRUE(ptr != nullptr);
  TCMallocInternalDeleteArrayAligned(ptr, align);
  ptr = TCMallocInternalNewArrayAlignedHotColdNothrow(size, align, std::nothrow,
                                                      access);
  ASSERT_TRUE(ptr != nullptr);
  TCMallocInternalDeleteArraySizedAligned(ptr, size, align);
}

FUZZ_TEST(TCMalloc, NewArrayAlignedDeleteArrayAligned)
    .WithDomains(fuzztest::InRange(size_t{0}, kFuzzingMaxSize),
                 fuzztest::InRange(size_t{0}, GetPageSizeLog2()),
                 fuzztest::Arbitrary<uint8_t>());

void RoundEnormousAllocsToHugepage(size_t offset, bool alloc_enabled,
                                   bool free_enabled, bool size_returning,
                                   double delete_size_scale) {
  constexpr size_t kRegionBytes = HugeRegion::size().in_bytes();
  const size_t size = kRegionBytes + offset;
  ScopedRoundEnormousAllocsToHugepage guard(alloc_enabled);

  const size_t expected_size = nallocx(size, 0);
  ASSERT_GE(expected_size, size);
  if (alloc_enabled && offset > 0) {
    ASSERT_EQ(expected_size % kHugePageSize, 0);
  }

  if (size_returning) {
    const sized_ptr_t res = TCMallocInternalSizeReturningNew(size);
    ASSERT_TRUE(res.p != nullptr);
    ASSERT_EQ(res.n, expected_size);
    ASSERT_EQ(TCMallocInternalMallocSize(res.p), res.n);
    Parameters::set_round_enormous_allocs_to_hugepage(free_enabled);
    TCMallocInternalDeleteSized(res.p,
                                PickDeleteSize(size, res.n, delete_size_scale));
  } else {
    void* ptr = TCMallocInternalNew(size);
    ASSERT_TRUE(ptr != nullptr);
    ASSERT_EQ(TCMallocInternalMallocSize(ptr), expected_size);
    Parameters::set_round_enormous_allocs_to_hugepage(free_enabled);
    TCMallocInternalDeleteSized(ptr, size);
  }
}

FUZZ_TEST(TCMalloc, RoundEnormousAllocsToHugepage)
    .WithDomains(fuzztest::InRange(size_t{0}, 2 * kHugePageSize + kPageSize),
                 fuzztest::Arbitrary<bool>(), fuzztest::Arbitrary<bool>(),
                 fuzztest::Arbitrary<bool>(), fuzztest::InRange(0.0, 1.0));

void CflSubspanSubreleaseRuntimeFlip(size_t size, bool initial_enabled,
                                     bool mid_enabled, bool final_enabled) {
  ScopedCflSubspanSubrelease guard(initial_enabled);
  void* p = TCMallocInternalNew(size);
  ASSERT_TRUE(p != nullptr);
  if (size > 0) {
    memset(p, 0x5A, size);
  }
  Parameters::set_cfl_subspan_subrelease(mid_enabled);
  if (size > 0) {
    ASSERT_EQ(static_cast<unsigned char*>(p)[0], 0x5A);
    ASSERT_EQ(static_cast<unsigned char*>(p)[size - 1], 0x5A);
  }
  Parameters::set_cfl_subspan_subrelease(final_enabled);
  TCMallocInternalDeleteSized(p, size);
}

FUZZ_TEST(TCMalloc, CflSubspanSubreleaseRuntimeFlip)
    .WithDomains(fuzztest::InRange(size_t{0}, kMaxSize),
                 fuzztest::Arbitrary<bool>(), fuzztest::Arbitrary<bool>(),
                 fuzztest::Arbitrary<bool>());

void RoundEnormousAllocsNearSizeMax(size_t size, size_t alignment_log2,
                                    bool enabled) {
  ScopedRoundEnormousAllocsToHugepage guard(enabled);
  const auto align = static_cast<std::align_val_t>(
      size_t{1} << static_cast<int>(alignment_log2));
  const int flags = alignment_log2 == 0
                        ? 0
                        : MALLOCX_LG_ALIGN(static_cast<int>(alignment_log2));

  // Estimated sizes must never wrap below `size`; when rounding to pages would
  // overflow `size_t`, the request size is returned unchanged so failure
  // happens on the allocation itself.
  const size_t nallocx_size = nallocx(size, flags);
  const size_t estimated_size =
      TCMalloc_Internal_GetEstimatedAllocatedSize(size);
  ASSERT_GE(nallocx_size, size);
  ASSERT_GE(estimated_size, size);
  if (size > std::numeric_limits<size_t>::max() - kPageSize + 1) {
    ASSERT_EQ(nallocx_size, size);
    ASSERT_EQ(estimated_size, size);
  }

  ASSERT_EQ(TCMallocInternalMalloc(size), nullptr);
  ASSERT_EQ(TCMallocInternalNewNothrow(size, std::nothrow), nullptr);
  ASSERT_EQ(TCMallocInternalNewAlignedNothrow(size, align, std::nothrow),
            nullptr);
}

FUZZ_TEST(TCMalloc, RoundEnormousAllocsNearSizeMax)
    .WithDomains(fuzztest::InRange(std::numeric_limits<size_t>::max() -
                                       2 * kHugePageSize,
                                   std::numeric_limits<size_t>::max()),
                 fuzztest::InRange(size_t{0}, GetPageSizeLog2()),
                 fuzztest::Arbitrary<bool>());

}  // namespace
}  // namespace tcmalloc::tcmalloc_internal

int main(int argc, char** argv) {
  testing::InitGoogleTest(&argc, argv);
  fuzztest::InitFuzzTest(&argc, &argv);

  return RUN_ALL_TESTS();
}

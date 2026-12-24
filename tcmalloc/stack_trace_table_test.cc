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

#include "tcmalloc/stack_trace_table.h"

#include <stddef.h>
#include <stdint.h>

#include <algorithm>
#include <atomic>
#include <initializer_list>
#include <iterator>
#include <new>
#include <optional>
#include <string>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/base/macros.h"
#include "absl/strings/str_format.h"
#include "absl/strings/str_join.h"
#include "tcmalloc/arena.h"
#include "tcmalloc/internal/allocation_guard.h"
#include "tcmalloc/internal/logging.h"
#include "tcmalloc/internal/page_size.h"
#include "tcmalloc/malloc_extension.h"
#include "tcmalloc/malloc_hook.h"
#include "tcmalloc/metadata_object_allocator.h"
#include "tcmalloc/static_vars.h"
#include "tcmalloc/testing/thread_manager.h"

namespace tcmalloc {
namespace tcmalloc_internal {

class StackTraceTableTestPeer {
 public:
  static constexpr size_t kInitialChunkSize =
      StackTraceTable::kInitialChunkSize;
  static constexpr size_t kMaxChunkSize = StackTraceTable::kMaxChunkSize;

  static size_t ChunkCount(const StackTraceTable& table) {
    size_t n = 0;
    for (const auto* cur = table.chunks_; cur != nullptr; cur = cur->next) {
      ++n;
    }
    return n;
  }

  // Returns chunk sizes in allocation order (oldest to newest).
  static std::vector<size_t> ChunkSizes(const StackTraceTable& table) {
    std::vector<size_t> sizes;
    for (const auto* cur = table.chunks_; cur != nullptr; cur = cur->next) {
      sizes.push_back(cur->size);
    }
    std::reverse(sizes.begin(), sizes.end());
    return sizes;
  }

  static size_t CurrentChunkCapacity(const StackTraceTable& table) {
    return table.chunks_ == nullptr ? 0 : table.chunks_->capacity;
  }
};

namespace {

// Rather than deal with heap allocating stack/tags, AllocationEntry contains
// them inline.
struct AllocationEntry {
  int64_t sum;
  int count;
  size_t requested_size;
  std::optional<std::align_val_t> requested_alignment;
  size_t allocated_size;
  MallocHook::AllocHandle alloc_handle;
  uint8_t access_hint;
  TokenId token_id;
  bool cold_allocated;
  int depth;
  void* stack[64];

  friend bool operator==(const AllocationEntry& x, const AllocationEntry& y);
  friend bool operator!=(const AllocationEntry& x, const AllocationEntry& y) {
    return !(x == y);
  }
};

inline bool operator==(const AllocationEntry& x, const AllocationEntry& y) {
  if (x.sum != y.sum) {
    return false;
  }

  if (x.count != y.count) {
    return false;
  }

  if (x.depth != y.depth) {
    return false;
  }

  if (x.depth > 0 && !std::equal(x.stack, x.stack + x.depth, y.stack)) {
    return false;
  }

  if (x.requested_size != y.requested_size) {
    return false;
  }

  if (x.requested_alignment != y.requested_alignment) {
    return false;
  }

  if (x.allocated_size != y.allocated_size) {
    return false;
  }

  if (x.alloc_handle != y.alloc_handle) {
    return false;
  }

  if (x.access_hint != y.access_hint) {
    return false;
  }

  if (x.cold_allocated != y.cold_allocated) {
    return false;
  }

  return true;
}

void CheckTraces(const StackTraceTable& table,
                 std::initializer_list<AllocationEntry> expected) {
  std::vector<AllocationEntry> actual;

  table.Iterate([&](const Profile::Sample& e) {
    AllocationEntry tmp;
    tmp.sum = e.sum;
    tmp.count = e.count;
    tmp.depth = e.depth;
    ASSERT_LE(tmp.depth, std::size(tmp.stack));
    std::copy(e.stack, e.stack + e.depth, tmp.stack);

    tmp.requested_size = e.requested_size;
    tmp.requested_alignment = e.requested_alignment;
    tmp.allocated_size = e.allocated_size;
    tmp.alloc_handle = e.alloc_handle;
    tmp.access_hint = static_cast<uint8_t>(e.access_hint);
    tmp.cold_allocated = e.access_allocated == Profile::Sample::Access::Cold;

    actual.push_back(tmp);
  });

  EXPECT_THAT(actual, testing::UnorderedElementsAreArray(expected));
}

void AddTrace(StackTraceTable* table, double count, const StackTrace& t) {
  table->AddTrace(count, t);
}

TEST(StackTraceTableTest, StackTraceTable) {
  // If this test is not linked against TCMalloc, the global arena used for
  // StackTraceTable's profile samples will not be initialized.
  tc_globals.InitIfNecessary();

  // Empty table
  {
    SCOPED_TRACE("empty");

    StackTraceTable table(ProfileType::kHeap);
    EXPECT_EQ(0, table.depth_total());

    CheckTraces(table, {});
  }

  StackTrace t1 = {};
  t1.requested_size = static_cast<uintptr_t>(512);
  t1.requested_alignment = static_cast<std::align_val_t>(16);
  t1.allocated_size = static_cast<uintptr_t>(1024);
  t1.sampled_alloc_handle = AllocHandle{1};
  t1.access_hint = 3;
  t1.token_id = TokenId::kAllocToken0;
  t1.cold_allocated = true;
  t1.depth = static_cast<uintptr_t>(2);
  t1.stack[0] = reinterpret_cast<void*>(1);
  t1.stack[1] = reinterpret_cast<void*>(2);
  t1.weight = 513;

  const AllocationEntry k1 = {
      .sum = 1024,
      .count = 1,
      .requested_size = 512,
      .requested_alignment = std::align_val_t{16},
      .allocated_size = 1024,
      .alloc_handle = AllocHandle{1},
      .access_hint = 3,
      .token_id = TokenId::kAllocToken0,
      .cold_allocated = true,
      .depth = 2,
      .stack = {reinterpret_cast<void*>(1), reinterpret_cast<void*>(2)},
  };

  StackTrace t2 = {};
  t2.requested_size = static_cast<uintptr_t>(375);
  t2.requested_alignment = std::nullopt;
  t2.allocated_size = static_cast<uintptr_t>(512);
  t2.sampled_alloc_handle = AllocHandle{2};
  t2.access_hint = 254;
  t2.token_id = TokenId::kNoAllocToken;
  t2.cold_allocated = false;
  t2.depth = static_cast<uintptr_t>(2);
  t2.stack[0] = reinterpret_cast<void*>(2);
  t2.stack[1] = reinterpret_cast<void*>(1);
  t2.weight = 376;

  const AllocationEntry k2 = {
      .sum = 512,
      .count = 1,
      .requested_size = 375,
      .requested_alignment = std::nullopt,
      .allocated_size = 512,
      .alloc_handle = AllocHandle{2},
      .access_hint = 254,
      .token_id = TokenId::kNoAllocToken,
      .cold_allocated = false,
      .depth = 2,
      .stack = {reinterpret_cast<void*>(2), reinterpret_cast<void*>(1)},
  };

  // Table w/ just t1
  {
    SCOPED_TRACE("t1");

    StackTraceTable table(ProfileType::kHeap);
    AddTrace(&table, 1.0, t1);
    EXPECT_EQ(2, table.depth_total());

    CheckTraces(table, {k1});
  }

  // We made our last sample at t1.weight (2<<20 bytes).  We sample according to
  // t1.requested_size + 1 (513 bytes).  Therefore we overweight the sample to
  // construct the distribution.
  //
  // We rely on the profiling tests to verify that this correctly reconstructs
  // the distribution (+/- an error tolerance)
  auto t1_nontrivial_weight = t1;
  t1_nontrivial_weight.weight = 2 << 20;
  const int t1_sampled_weight =
      static_cast<double>(t1_nontrivial_weight.weight) /
      (t1_nontrivial_weight.requested_size + 1);
  ASSERT_EQ(t1_sampled_weight, 4088);
  const AllocationEntry k1_unsampled = {
      .sum = t1_sampled_weight * 1024,
      .count = t1_sampled_weight,
      .requested_size = 512,
      .requested_alignment = std::align_val_t{16},
      .allocated_size = 1024,
      .alloc_handle = AllocHandle{1},
      .access_hint = 3,
      .token_id = TokenId::kAllocToken0,
      .cold_allocated = true,
      .depth = 2,
      .stack = {reinterpret_cast<void*>(1), reinterpret_cast<void*>(2)},
  };

  // Table w/ just t1 (unsampled)
  {
    SCOPED_TRACE("t1 unsampled");

    StackTraceTable table(ProfileType::kHeap);
    AddTrace(&table, 1.0, t1_nontrivial_weight);
    EXPECT_EQ(2, table.depth_total());

    CheckTraces(table, {k1_unsampled});
  }

  // Table w/ 2x t1
  {
    SCOPED_TRACE("2x t1");

    StackTraceTable table(ProfileType::kHeap);
    AddTrace(&table, 1.0, t1);
    AddTrace(&table, 1.0, t1);
    EXPECT_EQ(4, table.depth_total());

    CheckTraces(table, {k1, k1});
  }

  // Table w/ t1, t2
  {
    SCOPED_TRACE("t1, t2");

    StackTraceTable table(ProfileType::kHeap);
    AddTrace(&table, 1.0, t1);
    AddTrace(&table, 1.0, t2);
    EXPECT_EQ(4, table.depth_total());
    CheckTraces(table, {k1, k2});
  }

  // Table w/ 1.2 x t1, 1 x t2.
  // Note that t1's 1.2 count will be rounded to 1.0.
  {
    SCOPED_TRACE("1.2 t1, t2");

    StackTraceTable table(ProfileType::kHeap);
    AddTrace(&table, 1.0, t2);
    AddTrace(&table, 1.2, t1);
    EXPECT_EQ(4, table.depth_total());

    CheckTraces(table, {k1, k2});
  }

  // Same stack as t1, but w/ different size
  StackTrace t3 = {};
  t3.requested_size = static_cast<uintptr_t>(13);
  t3.requested_alignment = std::nullopt;
  t3.allocated_size = static_cast<uintptr_t>(17);
  t3.sampled_alloc_handle = AllocHandle{3};
  t3.access_hint = 3;
  t3.token_id = TokenId::kAllocToken1;
  t3.cold_allocated = false;
  t3.depth = static_cast<uintptr_t>(2);
  t3.stack[0] = reinterpret_cast<void*>(1);
  t3.stack[1] = reinterpret_cast<void*>(2);
  t3.weight = 14;

  const AllocationEntry k3 = {
      .sum = 17,
      .count = 1,
      .requested_size = 13,
      .requested_alignment = std::nullopt,
      .allocated_size = 17,
      .alloc_handle = AllocHandle{3},
      .access_hint = 3,
      .token_id = TokenId::kAllocToken1,
      .cold_allocated = false,
      .depth = 2,
      .stack = {reinterpret_cast<void*>(1), reinterpret_cast<void*>(2)},
  };

  // Table w/ t1, t3
  {
    SCOPED_TRACE("t1, t3");

    StackTraceTable table(ProfileType::kHeap);
    AddTrace(&table, 1.0, t1);
    AddTrace(&table, 1.0, t3);
    EXPECT_EQ(4, table.depth_total());

    CheckTraces(table, {k1, k3});
  }

  // Same stack as t1, but w/ different alignment
  StackTrace t4 = {};
  t4.requested_size = static_cast<uintptr_t>(512);
  t4.requested_alignment = static_cast<std::align_val_t>(32);
  t4.allocated_size = static_cast<uintptr_t>(1024);
  t4.sampled_alloc_handle = AllocHandle{4};
  t4.access_hint = 3;
  t4.token_id = TokenId::kAllocToken0;
  t4.cold_allocated = false;
  t4.depth = static_cast<uintptr_t>(2);
  t4.stack[0] = reinterpret_cast<void*>(1);
  t4.stack[1] = reinterpret_cast<void*>(2);
  t4.weight = 513;

  const AllocationEntry k4 = {
      .sum = 1024,
      .count = 1,
      .requested_size = 512,
      .requested_alignment = std::align_val_t{32},
      .allocated_size = 1024,
      .alloc_handle = AllocHandle{4},
      .access_hint = 3,
      .token_id = TokenId::kAllocToken0,
      .cold_allocated = false,
      .depth = 2,
      .stack = {reinterpret_cast<void*>(1), reinterpret_cast<void*>(2)},
  };

  // Table w/ t1, t4
  {
    SCOPED_TRACE("t1, t4");

    StackTraceTable table(ProfileType::kHeap);
    AddTrace(&table, 1.0, t1);
    AddTrace(&table, 1.0, t4);
    EXPECT_EQ(4, table.depth_total());

    CheckTraces(table, {k1, k4});
  }

  // Same stack as t1, but w/ different hint
  StackTrace t5 = {};
  t5.requested_size = static_cast<uintptr_t>(512);
  t5.requested_alignment = static_cast<std::align_val_t>(32);
  t5.allocated_size = static_cast<uintptr_t>(1024);
  t5.sampled_alloc_handle = AllocHandle{5};
  t5.access_hint = 4;
  t5.token_id = TokenId::kAllocToken0;
  t5.cold_allocated = true;
  t5.depth = static_cast<uintptr_t>(2);
  t5.stack[0] = reinterpret_cast<void*>(1);
  t5.stack[1] = reinterpret_cast<void*>(2);
  t5.weight = 513;

  const AllocationEntry k5 = {
      .sum = 1024,
      .count = 1,
      .requested_size = 512,
      .requested_alignment = std::align_val_t{32},
      .allocated_size = 1024,
      .alloc_handle = AllocHandle{5},
      .access_hint = 4,
      .token_id = TokenId::kAllocToken0,
      .cold_allocated = true,
      .depth = 2,
      .stack = {reinterpret_cast<void*>(1), reinterpret_cast<void*>(2)},
  };

  // Table w/ t1, t5
  {
    SCOPED_TRACE("t1, t5");

    StackTraceTable table(ProfileType::kHeap);
    AddTrace(&table, 1.0, t1);
    AddTrace(&table, 1.0, t5);
    EXPECT_EQ(4, table.depth_total());

    CheckTraces(table, {k1, k5});
  }
}

StackTrace MakeTestStackTrace(size_t index) {
  StackTrace t = {};
  t.requested_size = 64 + (index % 17) * 8;
  t.allocated_size = 256;
  t.sampled_alloc_handle = AllocHandle{static_cast<int64_t>(index + 1)};
  t.depth = 3;
  t.stack[0] = reinterpret_cast<void*>(index + 1);
  t.stack[1] = reinterpret_cast<void*>(index + 2);
  t.stack[2] = reinterpret_cast<void*>(index + 3);
  t.weight = t.requested_size + 1;
  return t;
}

size_t RoundUpToPageSize(size_t size, size_t page_size) {
  return ((size + page_size - 1) / page_size) * page_size;
}

TEST(StackTraceTableTest, EmptyTableDoesNotAllocate) {
  tc_globals.InitIfNecessary();
  const AllocatorStats stats_before = StackTraceTable::GetStats();
  const size_t arena_before =
      tc_globals.arena().stats().bytes_allocated_per_type[static_cast<size_t>(
          ArenaAlloc::kStackTraceTable)];

  {
    StackTraceTable table(ProfileType::kHeap);
    EXPECT_EQ(table.depth_total(), 0);
    EXPECT_EQ(StackTraceTableTestPeer::ChunkCount(table), 0);
    EXPECT_THAT(StackTraceTableTestPeer::ChunkSizes(table), testing::IsEmpty());
    CheckTraces(table, {});
    const AllocatorStats stats_during = StackTraceTable::GetStats();
    EXPECT_EQ(stats_during.in_use, stats_before.in_use);
    EXPECT_EQ(stats_during.total, stats_before.total);
  }

  const AllocatorStats stats_after = StackTraceTable::GetStats();
  EXPECT_EQ(stats_after.in_use, stats_before.in_use);
  EXPECT_EQ(stats_after.total, stats_before.total);
  EXPECT_EQ(
      tc_globals.arena().stats().bytes_allocated_per_type[static_cast<size_t>(
          ArenaAlloc::kStackTraceTable)],
      arena_before);
}

TEST(StackTraceTableTest, SmallProfileUsesSingleInitialChunk) {
  tc_globals.InitIfNecessary();
  const size_t expected_initial_size = RoundUpToPageSize(
      StackTraceTableTestPeer::kInitialChunkSize, GetPageSize());
  const AllocatorStats stats_before = StackTraceTable::GetStats();
  size_t num_samples = 0;

  {
    StackTraceTable table(ProfileType::kHeap);
    table.AddTrace(1.0, MakeTestStackTrace(0));
    num_samples = 1;
    EXPECT_THAT(StackTraceTableTestPeer::ChunkSizes(table),
                testing::ElementsAre(expected_initial_size));

    const size_t first_chunk_cap =
        StackTraceTableTestPeer::CurrentChunkCapacity(table);
    ASSERT_GT(first_chunk_cap, 1);
    for (size_t i = 1; i < first_chunk_cap; ++i) {
      table.AddTrace(1.0, MakeTestStackTrace(i));
    }
    num_samples = first_chunk_cap;
    EXPECT_THAT(StackTraceTableTestPeer::ChunkSizes(table),
                testing::ElementsAre(expected_initial_size));
    EXPECT_EQ(StackTraceTable::GetStats().in_use,
              stats_before.in_use + num_samples);
    EXPECT_EQ(
        tc_globals.arena().stats().bytes_allocated_per_type[static_cast<size_t>(
            ArenaAlloc::kStackTraceTable)],
        0);
  }

  const AllocatorStats stats_after = StackTraceTable::GetStats();
  EXPECT_EQ(stats_after.in_use, stats_before.in_use);
  EXPECT_EQ(stats_after.total, stats_before.total + num_samples);
}

TEST(StackTraceTableTest, GeometricChunkGrowthAndStats) {
  tc_globals.InitIfNecessary();
  constexpr size_t kNumChunks = 7;  // 64K, 128K, 256K, 512K, 1M, 2M, 2M
  const size_t page_size = GetPageSize();
  const AllocatorStats stats_before = StackTraceTable::GetStats();

  std::vector<size_t> expected_chunk_sizes;
  expected_chunk_sizes.reserve(kNumChunks);
  size_t prev_size = 0;
  for (size_t c = 0; c < kNumChunks; ++c) {
    const size_t target =
        c == 0 ? StackTraceTableTestPeer::kInitialChunkSize
               : (prev_size >= StackTraceTableTestPeer::kMaxChunkSize / 2
                      ? StackTraceTableTestPeer::kMaxChunkSize
                      : prev_size * 2);
    prev_size = RoundUpToPageSize(target, page_size);
    expected_chunk_sizes.push_back(prev_size);
  }
  if (page_size <= StackTraceTableTestPeer::kInitialChunkSize) {
    EXPECT_THAT(expected_chunk_sizes,
                testing::ElementsAre(64 << 10, 128 << 10, 256 << 10, 512 << 10,
                                     1 << 20, 2 << 20, 2 << 20));
  }

  size_t total_samples = 0;
  {
    StackTraceTable table(ProfileType::kHeap);
    std::vector<int64_t> expected_handles;

    for (size_t c = 0; c < kNumChunks; ++c) {
      const StackTrace first = MakeTestStackTrace(total_samples);
      table.AddTrace(1.0, first);
      expected_handles.push_back(
          static_cast<int64_t>(first.sampled_alloc_handle));
      ++total_samples;

      ASSERT_EQ(StackTraceTableTestPeer::ChunkCount(table), c + 1);
      EXPECT_EQ(StackTraceTableTestPeer::ChunkSizes(table).back(),
                expected_chunk_sizes[c]);

      // Fill chunks 0..(kNumChunks-2) completely; leave the final chunk
      // partially populated to exercise partial-chunk iteration and cleanup.
      const size_t cap = StackTraceTableTestPeer::CurrentChunkCapacity(table);
      const size_t extra =
          (c + 1 < kNumChunks) ? (cap - 1) : std::min<size_t>(cap - 1, 9);
      for (size_t j = 0; j < extra; ++j) {
        const StackTrace t = MakeTestStackTrace(total_samples);
        table.AddTrace(1.0, t);
        expected_handles.push_back(
            static_cast<int64_t>(t.sampled_alloc_handle));
        ++total_samples;
      }
      ASSERT_EQ(StackTraceTableTestPeer::ChunkCount(table), c + 1);
    }

    EXPECT_EQ(StackTraceTableTestPeer::ChunkSizes(table), expected_chunk_sizes);
    EXPECT_EQ(table.depth_total(), static_cast<int>(total_samples * 3));

    const AllocatorStats stats_during = StackTraceTable::GetStats();
    EXPECT_EQ(stats_during.in_use, stats_before.in_use + total_samples);
    EXPECT_EQ(stats_during.total, stats_before.total + total_samples);

    std::vector<int64_t> actual_handles;
    actual_handles.reserve(total_samples);
    table.Iterate([&](const Profile::Sample& s) {
      EXPECT_EQ(s.allocated_size, 256);
      EXPECT_EQ(s.depth, 3);
      const size_t idx = static_cast<size_t>(s.alloc_handle) - 1;
      EXPECT_EQ(s.requested_size, 64 + (idx % 17) * 8);
      EXPECT_EQ(s.stack[0], reinterpret_cast<void*>(idx + 1));
      EXPECT_EQ(s.stack[1], reinterpret_cast<void*>(idx + 2));
      EXPECT_EQ(s.stack[2], reinterpret_cast<void*>(idx + 3));
      actual_handles.push_back(static_cast<int64_t>(s.alloc_handle));
    });
    std::sort(actual_handles.begin(), actual_handles.end());
    EXPECT_EQ(actual_handles, expected_handles);

    EXPECT_EQ(
        tc_globals.arena().stats().bytes_allocated_per_type[static_cast<size_t>(
            ArenaAlloc::kStackTraceTable)],
        0);
  }

  const AllocatorStats stats_after = StackTraceTable::GetStats();
  EXPECT_EQ(stats_after.in_use, stats_before.in_use);
  EXPECT_EQ(stats_after.total, stats_before.total + total_samples);
  EXPECT_EQ(
      tc_globals.arena().stats().bytes_allocated_per_type[static_cast<size_t>(
          ArenaAlloc::kStackTraceTable)],
      0);
}

TEST(StackTraceTableTest, AddTraceUnderAllocationGuard) {
  constexpr size_t kNumSamples = 200;
  StackTraceTable table(ProfileType::kAllocations);

  {
    AllocationGuard guard;
    for (size_t i = 0; i < kNumSamples; ++i) {
      table.AddTrace(1.0, MakeTestStackTrace(i));
    }
  }

  size_t visited = 0;
  table.Iterate([&](const Profile::Sample& s) {
    EXPECT_EQ(s.allocated_size, 256);
    ++visited;
  });
  EXPECT_EQ(visited, kNumSamples);
}

TEST(StackTraceTableTest, ConcurrentTables) {
  static constexpr int kThreads = 8;
  static constexpr size_t kSamplesPerTable = 120;
  const AllocatorStats stats_before = StackTraceTable::GetStats();
  std::atomic<size_t> tables_created{0};

  ThreadManager threads;
  threads.Start(kThreads, [&](int tid) {
    const size_t round = tables_created.fetch_add(1, std::memory_order_relaxed);
    StackTraceTable table(ProfileType::kHeap);
    for (size_t i = 0; i < kSamplesPerTable; ++i) {
      table.AddTrace(1.0, MakeTestStackTrace(static_cast<size_t>(tid) * 1000 +
                                             round * 200 + i));
    }
    size_t count = 0;
    table.Iterate([&](const Profile::Sample& s) {
      EXPECT_EQ(s.allocated_size, 256);
      ++count;
    });
    EXPECT_EQ(count, kSamplesPerTable);
    const AllocatorStats stats = StackTraceTable::GetStats();
    EXPECT_GE(stats.total, stats.in_use);
  });
  threads.Stop();

  const AllocatorStats stats_after = StackTraceTable::GetStats();
  EXPECT_EQ(stats_after.in_use, stats_before.in_use);
  EXPECT_EQ(
      stats_after.total,
      stats_before.total +
          tables_created.load(std::memory_order_relaxed) * kSamplesPerTable);
}

}  // namespace
}  // namespace tcmalloc_internal
}  // namespace tcmalloc

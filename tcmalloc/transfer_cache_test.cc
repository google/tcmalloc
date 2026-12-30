// Copyright 2020 The TCMalloc Authors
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

#include "tcmalloc/transfer_cache.h"

#include <stddef.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstring>
#include <new>
#include <thread>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/base/optimization.h"
#include "absl/strings/str_format.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "absl/types/span.h"
#include "tcmalloc/arena.h"
#include "tcmalloc/central_freelist.h"
#include "tcmalloc/central_freelist_options.h"
#include "tcmalloc/common.h"
#include "tcmalloc/internal/allocation_guard.h"
#include "tcmalloc/internal/atomic_stats_counter.h"
#include "tcmalloc/internal/logging.h"
#include "tcmalloc/internal/percpu.h"
#include "tcmalloc/mock_central_freelist.h"
#include "tcmalloc/mock_transfer_cache.h"
#include "tcmalloc/static_forwarder.h"
#include "tcmalloc/static_vars.h"
#include "tcmalloc/testing/testutil.h"
#include "tcmalloc/testing/thread_manager.h"
#include "tcmalloc/transfer_cache_internals.h"
#include "tcmalloc/transfer_cache_stats.h"

namespace tcmalloc {
namespace tcmalloc_internal {
namespace internal_transfer_cache {

class TransferCacheTestPeer {
 public:
  template <typename TC>
  static void VerifyLayout() {
    // lock_ and the state touched on the hit path share the first cacheline.
    static_assert(offsetof(TC, lock_) == 0);
    static_assert(offsetof(TC, slots_) + sizeof(void*) <= ABSL_CACHELINE_SIZE);
    // The miss counters are written by every core that falls through to the
    // freelist; they get a cacheline of their own, apart from lock_.
    static_assert(offsetof(TC, insert_misses_) % ABSL_CACHELINE_SIZE == 0);
    static_assert(offsetof(TC, remove_object_misses_) + sizeof(MissCounts) <=
                  offsetof(TC, insert_misses_) + ABSL_CACHELINE_SIZE);
    // The freelist starts on its own cacheline, apart from lock_ and the miss
    // counters.
    constexpr size_t kFreeListOffset =
        offsetof(TC, freelist_do_not_access_directly_);
    static_assert(kFreeListOffset % ABSL_CACHELINE_SIZE == 0);
    static_assert(kFreeListOffset >=
                  offsetof(TC, insert_misses_) + ABSL_CACHELINE_SIZE);
  }
};

}  // namespace internal_transfer_cache

namespace {

using ::testing::Return;

TEST(TransferCacheLayoutTest, HotFieldsDoNotShareCachelines) {
  internal_transfer_cache::TransferCacheTestPeer::VerifyLayout<
      internal_transfer_cache::TransferCache<
          CentralFreeList, StaticForwarder<Static, tc_globals>>>();
  internal_transfer_cache::TransferCacheTestPeer::VerifyLayout<
      internal_transfer_cache::TransferCache<
          BackingTransferCache, StaticForwarder<Static, tc_globals>>>();
}

template <typename Env>
using TransferCacheTest = ::testing::Test;
TYPED_TEST_SUITE_P(TransferCacheTest);

TYPED_TEST_P(TransferCacheTest, IsolatedSmoke) {
  const int batch_size = TypeParam::kBatchSize;
  TypeParam e;
  EXPECT_CALL(e.central_freelist(), InsertRange).Times(0);
  EXPECT_CALL(e.central_freelist(), RemoveRange).Times(0);

  TransferCacheStats stats = e.transfer_cache().GetStats();
  EXPECT_EQ(stats.insert_hits, 0);
  EXPECT_EQ(stats.insert_misses, 0);
  EXPECT_EQ(stats.insert_object_misses, 0);
  EXPECT_EQ(stats.remove_hits, 0);
  EXPECT_EQ(stats.remove_misses, 0);
  EXPECT_EQ(stats.remove_object_misses, 0);
  EXPECT_EQ(stats.used, 0);

  int capacity = e.transfer_cache().CapacityNeeded(kSizeClass).capacity;
  EXPECT_EQ(stats.capacity, capacity);
  EXPECT_EQ(stats.max_capacity, e.transfer_cache().max_capacity());

  e.Insert(batch_size);
  stats = e.transfer_cache().GetStats();
  EXPECT_EQ(stats.insert_hits, 1);
  int used_expected = batch_size;
  EXPECT_EQ(stats.used, used_expected);
  EXPECT_EQ(stats.capacity, capacity);

  e.Insert(batch_size);
  stats = e.transfer_cache().GetStats();
  EXPECT_EQ(stats.insert_hits, 2);
  used_expected += batch_size;
  EXPECT_EQ(stats.used, used_expected);
  EXPECT_EQ(stats.capacity, capacity);

  e.Insert(batch_size - 1);
  stats = e.transfer_cache().GetStats();
  EXPECT_EQ(stats.insert_hits, 3);
  EXPECT_EQ(stats.insert_misses, 0);
  EXPECT_EQ(stats.insert_object_misses, 0);
  used_expected += batch_size - 1;
  EXPECT_EQ(stats.used, used_expected);
  EXPECT_EQ(stats.capacity, capacity);
  EXPECT_LE(capacity, e.transfer_cache().max_capacity());

  e.Remove(batch_size);
  stats = e.transfer_cache().GetStats();
  EXPECT_EQ(stats.remove_hits, 1);
  used_expected -= batch_size;
  EXPECT_EQ(stats.used, used_expected);
  EXPECT_EQ(stats.capacity, capacity);

  e.Remove(batch_size);
  stats = e.transfer_cache().GetStats();
  EXPECT_EQ(stats.remove_hits, 2);
  used_expected -= batch_size;
  EXPECT_EQ(stats.used, used_expected);
  EXPECT_EQ(stats.capacity, capacity);

  e.Remove(batch_size - 1);
  stats = e.transfer_cache().GetStats();
  EXPECT_EQ(stats.remove_hits, 3);
  EXPECT_EQ(stats.remove_misses, 0);
  EXPECT_EQ(stats.remove_object_misses, 0);
  used_expected -= (batch_size - 1);
  EXPECT_EQ(stats.used, used_expected);
  EXPECT_EQ(stats.capacity, capacity);
  EXPECT_EQ(stats.max_capacity, e.transfer_cache().max_capacity());

  e.Insert(kMaxObjectsToMove, kMaxObjectsToMove);
  stats = e.transfer_cache().GetStats();
  EXPECT_EQ(stats.insert_hits, 4);
  used_expected += kMaxObjectsToMove;
  EXPECT_EQ(stats.used, used_expected);

  e.Remove(kMaxObjectsToMove, kMaxObjectsToMove);
  stats = e.transfer_cache().GetStats();
  EXPECT_EQ(stats.remove_hits, 4);
  used_expected -= kMaxObjectsToMove;
  EXPECT_EQ(stats.used, used_expected);
}

TYPED_TEST_P(TransferCacheTest, ReadStats) {
  const int batch_size = TypeParam::kBatchSize;
  TypeParam e;
  EXPECT_CALL(e.central_freelist(), InsertRange).Times(0);
  EXPECT_CALL(e.central_freelist(), RemoveRange).Times(0);

  // Ensure there is at least one insert hit/remove hit, so we can assert a
  // non-tautology in t2.
  e.Insert(batch_size);
  e.Remove(batch_size);

  TransferCacheStats stats = e.transfer_cache().GetStats();
  ASSERT_EQ(stats.insert_hits, 1);
  ASSERT_EQ(stats.insert_misses, 0);
  ASSERT_EQ(stats.insert_object_misses, 0);
  ASSERT_EQ(stats.remove_hits, 1);
  ASSERT_EQ(stats.remove_misses, 0);
  ASSERT_EQ(stats.remove_object_misses, 0);

  std::atomic<bool> stop{false};

  std::thread t1([&]() {
    while (!stop.load(std::memory_order_acquire)) {
      e.Insert(batch_size);
      e.Remove(batch_size);
    }
  });

  std::thread t2([&]() {
    while (!stop.load(std::memory_order_acquire)) {
      TC_CHECK_GE(stats.insert_hits, 1);
      TC_CHECK_EQ(stats.insert_misses, 0);
      TC_CHECK_EQ(stats.insert_object_misses, 0);
      TC_CHECK_GE(stats.remove_hits, 1);
      TC_CHECK_EQ(stats.remove_misses, 0);
      TC_CHECK_EQ(stats.remove_object_misses, 0);
    }
  });

  absl::SleepFor(absl::Milliseconds(100));
  stop.store(true, std::memory_order_release);

  t1.join();
  t2.join();
}

TYPED_TEST_P(TransferCacheTest, SingleItemSmoke) {
  const int batch_size = TypeParam::kBatchSize;
  if (batch_size == 1) {
    GTEST_SKIP() << "skipping trivial batch size";
  }
  TypeParam e;
  EXPECT_CALL(e.central_freelist(), InsertRange).Times(0);
  EXPECT_CALL(e.central_freelist(), RemoveRange).Times(0);

  e.Insert(1);
  e.Insert(1);
  EXPECT_EQ(e.transfer_cache().GetStats().insert_hits, 2);
  e.Remove(1);
  e.Remove(1);
  EXPECT_EQ(e.transfer_cache().GetStats().remove_hits, 2);
}

TYPED_TEST_P(TransferCacheTest, FetchesFromFreelist) {
  const int batch_size = TypeParam::kBatchSize;
  TypeParam e;
  EXPECT_CALL(e.central_freelist(), InsertRange).Times(0);
  EXPECT_CALL(e.central_freelist(), RemoveRange).Times(1);
  e.Remove(batch_size);
  EXPECT_EQ(e.transfer_cache().GetStats().remove_misses, 1);
  EXPECT_EQ(e.transfer_cache().GetStats().remove_object_misses, batch_size);
}

TYPED_TEST_P(TransferCacheTest, PartialFetchFromFreelist) {
  const int batch_size = TypeParam::kBatchSize;
  TypeParam e;
  EXPECT_CALL(e.central_freelist(), InsertRange).Times(0);
  EXPECT_CALL(e.central_freelist(), RemoveRange)
      .Times(2)
      .WillOnce([&](absl::Span<void*> batch) {
        int returned =
            static_cast<FakeCentralFreeList&>(e.central_freelist())
                .RemoveRange(batch.subspan(
                    0, std::min<size_t>(batch_size / 2, batch.size())));
        // Overwrite the elements of batch that were not populated by
        // RemoveRange.
        memset(batch.data() + returned, 0x3f,
               sizeof(void*) * (batch.size() - returned));
        return returned;
      });
  e.Remove(batch_size);
  EXPECT_EQ(e.transfer_cache().GetStats().remove_misses, 2);
  EXPECT_EQ(e.transfer_cache().GetStats().remove_object_misses,
            batch_size + batch_size / 2);
}

TYPED_TEST_P(TransferCacheTest, PushesToFreelist) {
  const int batch_size = TypeParam::kBatchSize;
  TypeParam e;

  EXPECT_CALL(e.central_freelist(), InsertRange).Times(1);

  while (e.transfer_cache().HasSpareCapacity(kSizeClass)) {
    e.Insert(batch_size);
  }
  size_t old_hits = e.transfer_cache().GetStats().insert_hits;
  e.Insert(batch_size);
  EXPECT_EQ(e.transfer_cache().GetStats().insert_hits, old_hits);
  EXPECT_EQ(e.transfer_cache().GetStats().insert_misses, 1);
  EXPECT_EQ(e.transfer_cache().GetStats().insert_object_misses, batch_size);
}

TYPED_TEST_P(TransferCacheTest, WrappingWorks) {
  const int batch_size = TypeParam::kBatchSize;
  TypeParam env;

  EXPECT_CALL(env.central_freelist(), InsertRange).Times(0);
  EXPECT_CALL(env.central_freelist(), RemoveRange).Times(0);

  while (env.transfer_cache().HasSpareCapacity(kSizeClass)) {
    env.Insert(batch_size);
  }
  for (int i = 0; i < 100; ++i) {
    env.Remove(batch_size);
    env.Insert(batch_size);
  }
  for (size_t size = 1; size < batch_size + 2; size++) {
    env.Remove(size);
    env.Insert(size);
  }
}

TYPED_TEST_P(TransferCacheTest, Plunder) {
  TypeParam env;

  // Fill in some elements.
  env.Insert(TypeParam::kBatchSize);
  env.Insert(TypeParam::kBatchSize);
  EXPECT_EQ(env.transfer_cache().tc_length(), 2 * TypeParam::kBatchSize);
  // Previously the transfer cache was empty, so we're not plundering yet.
  env.transfer_cache().TryPlunder(kSizeClass);
  EXPECT_EQ(env.transfer_cache().tc_length(), 2 * TypeParam::kBatchSize);
  // All these elements will be plundered.
  env.transfer_cache().TryPlunder(kSizeClass);
  EXPECT_EQ(env.transfer_cache().tc_length(), 0);
  // Stock up again.
  env.Insert(TypeParam::kBatchSize);
  env.Insert(TypeParam::kBatchSize);
  EXPECT_EQ(env.transfer_cache().tc_length(), 2 * TypeParam::kBatchSize);
  // Plundering doesn't do anything as the cache was empty after the last
  // plunder call.
  env.transfer_cache().TryPlunder(kSizeClass);
  EXPECT_EQ(env.transfer_cache().tc_length(), 2 * TypeParam::kBatchSize);

  void* buf[TypeParam::kBatchSize];
  // -1 +1, this sets the low_water_mark (the lowest end-state after a
  // call to RemoveRange to 1 batch.
  (void)env.transfer_cache().RemoveRange(kSizeClass,
                                         {buf, TypeParam::kBatchSize});
  EXPECT_EQ(env.transfer_cache().tc_length(), TypeParam::kBatchSize);
  env.transfer_cache().InsertRange(kSizeClass, {buf, TypeParam::kBatchSize});
  EXPECT_EQ(env.transfer_cache().tc_length(), 2 * TypeParam::kBatchSize);
  // We should plunder one batch, leaving another batch of objects in the cache.
  env.transfer_cache().TryPlunder(kSizeClass);
  EXPECT_EQ(env.transfer_cache().tc_length(), TypeParam::kBatchSize);
  // If we plunder immediately, the low_water_mark is at the current size
  // gets plundered.
  env.transfer_cache().TryPlunder(kSizeClass);
  EXPECT_EQ(env.transfer_cache().tc_length(), 0);

  // Fill it up completely.
  while (env.transfer_cache().HasSpareCapacity(kSizeClass)) {
    env.Insert(TypeParam::kBatchSize);
  }
  // low water mark should still be zero, so no plundering.
  env.transfer_cache().TryPlunder(kSizeClass);
  EXPECT_EQ(env.transfer_cache().tc_length(),
            env.transfer_cache().GetStats().capacity);

  const int capacity = env.transfer_cache().GetStats().capacity;
  EXPECT_TRUE(env.transfer_cache().ShrinkCache(kSizeClass));
  // We should shrink the cache capacity, and at the same time, it should also
  // set low water mark to the new capacity of the cache.
  EXPECT_EQ(env.transfer_cache().GetStats().capacity,
            capacity - TypeParam::kBatchSize);
  EXPECT_EQ(env.transfer_cache().tc_length(),
            env.transfer_cache().GetStats().capacity);
  // low water mark should be equal to the entire capacity. Next pluder should
  // empty the entire cache.
  env.transfer_cache().TryPlunder(kSizeClass);
  EXPECT_EQ(env.transfer_cache().tc_length(), 0);
}

TYPED_TEST_P(TransferCacheTest,
             TryPlunderLockDropDoesNotPlunderPostDrainObjects) {
  TypeParam env;
  const int batch_size = TypeParam::kBatchSize;

  env.Insert(2 * batch_size);
  ASSERT_EQ(env.transfer_cache().tc_length(), 2 * batch_size);
  env.TryPlunder();
  ASSERT_EQ(env.transfer_cache().tc_length(), 2 * batch_size);

  int freelist_inserts = 0;
  ON_CALL(env.central_freelist(), InsertRange)
      .WillByDefault([&](absl::Span<void*> batch) {
        env.central_freelist().FreeBatch(batch);
        ++freelist_inserts;
        if (freelist_inserts == 1) {
          env.Remove(batch_size);
          EXPECT_EQ(env.transfer_cache().tc_length(), 0);
          env.Insert(2 * batch_size);
          EXPECT_EQ(env.transfer_cache().tc_length(), 2 * batch_size);
        }
      });

  env.TryPlunder();
  EXPECT_EQ(env.transfer_cache().tc_length(), 2 * batch_size);

  env.TryPlunder();
  EXPECT_EQ(env.transfer_cache().tc_length(), 2 * batch_size);
}

// PickCoprimeBatchSize picks a batch size in [2, max_batch_size) that is
// coprime with 2^32.  We choose the largest possible batch size within that
// constraint to minimize the number of iterations of insert/remove required.
static size_t PickCoprimeBatchSize(size_t max_batch_size) {
  while (max_batch_size > 1) {
    if ((size_t{1} << 32) % max_batch_size != 0) {
      return max_batch_size;
    }
    max_batch_size--;
  }

  return max_batch_size;
}

TYPED_TEST_P(TransferCacheTest, b172283201) {
  // This test is designed to exercise the wraparound behavior for the transfer
  // cache, which manages its indices in uint32_t's.  Because it uses a
  // non-standard batch size (kBatchSize) as part of PickCoprimeBatchSize, it
  // triggers a TransferCache miss to the CentralFreeList, which is
  // uninteresting for exercising b/172283201.

  // For performance reasons, limit to optimized builds.
#if !defined(NDEBUG)
  GTEST_SKIP() << "skipping long running test on debug build";
#elif defined(ABSL_HAVE_THREAD_SANITIZER)
  // This test is single threaded, so thread sanitizer will not be useful.
  GTEST_SKIP() << "skipping under thread sanitizer, which slows test execution";
#endif

  TypeParam env;

  // We pick the largest value <= TypeParam::kBatchSize to use as a batch size,
  // such that it is prime relative to 2^32.  This ensures that when we
  // encounter a wraparound, the last operation actually spans both ends of the
  // buffer.
  const size_t batch_size = PickCoprimeBatchSize(TypeParam::kBatchSize);
  ASSERT_GT(batch_size, 0);
  ASSERT_NE((size_t{1} << 32) % batch_size, 0) << batch_size;
  // For ease of comparison, allocate a buffer of char's.  We will use these to
  // generate unique addresses.  Since we assert that we will never miss in the
  // TransferCache and go to the CentralFreeList, these do not need to be valid
  // objects for deallocation.
  std::vector<char> buffer(batch_size);
  std::vector<void*> pointers;
  pointers.reserve(batch_size);
  for (size_t i = 0; i < batch_size; i++) {
    pointers.push_back(&buffer[i]);
  }

  // Fill up the cache completely and then keep inserting new elements.
  // This makes the cache return old elements to the freelist.
  EXPECT_CALL(env.central_freelist(), RemoveRange).Times(0);
  // We do return items to the freelist, don't try to actually free them.
  ON_CALL(env.central_freelist(), InsertRange).WillByDefault(testing::Return());

  // First fill up the cache to its capacity.
  while (env.transfer_cache().HasSpareCapacity(kSizeClass)) {
    env.transfer_cache().InsertRange(kSizeClass, absl::MakeSpan(pointers));
  }

  // The current size of the transfer cache is close to its capacity. Insert
  // enough batches to make sure we wrap around twice (1 batch size should wrap
  // around as we are full currently, then insert the same amount of items
  // again, then one more wrap around).
  const size_t kObjects = env.transfer_cache().tc_length() + 2 * batch_size;

  // From now on, calls to InsertRange() should result in a corresponding call
  // to the freelist whenever the cache is full. Once the transfer cache is
  // full, we should return batch_size number of items to the free list.
  EXPECT_CALL(env.central_freelist(),
              InsertRange(testing::SizeIs(
                  testing::AllOf(testing::Gt(0), testing::Le(batch_size)))))
      .Times(testing::AnyNumber());
  for (size_t i = 0; i < kObjects; i += batch_size) {
    env.transfer_cache().InsertRange(kSizeClass, absl::MakeSpan(pointers));
  }
  // Manually drain the items in the transfercache, otherwise the destructor
  // will try to free them.
  std::vector<void*> to_free(batch_size);
  size_t N = env.transfer_cache().tc_length();
  while (N > 0) {
    const size_t to_remove = std::min(N, batch_size);
    const size_t removed = env.transfer_cache().RemoveRange(
        kSizeClass, {to_free.data(), to_remove});
    ASSERT_THAT(removed, testing::Le(to_remove));
    ASSERT_THAT(removed, testing::Gt(0));
    N -= removed;
  }
  ASSERT_EQ(env.transfer_cache().tc_length(), 0);
}

REGISTER_TYPED_TEST_SUITE_P(TransferCacheTest, IsolatedSmoke, ReadStats,
                            FetchesFromFreelist, PartialFetchFromFreelist,
                            PushesToFreelist, WrappingWorks, SingleItemSmoke,
                            Plunder,
                            TryPlunderLockDropDoesNotPlunderPostDrainObjects,
                            b172283201);

template <typename Env>
using FuzzTest = ::testing::Test;
TYPED_TEST_SUITE_P(FuzzTest);

TYPED_TEST_P(FuzzTest, MultiThreadedUnbiased) {
  TypeParam env;
  ThreadManager threads;
  threads.Start(10, [&](int) { env.RandomlyPoke(); });

  auto start = absl::Now();
  while (start + absl::Seconds(0.3) > absl::Now()) env.RandomlyPoke();
  threads.Stop();
}

TYPED_TEST_P(FuzzTest, MultiThreadedBiasedInsert) {
  const int batch_size = TypeParam::kBatchSize;

  TypeParam env;
  ThreadManager threads;
  threads.Start(10, [&](int) { env.RandomlyPoke(); });

  auto start = absl::Now();
  while (start + absl::Seconds(1) > absl::Now()) env.Insert(batch_size);
  threads.Stop();
}

TYPED_TEST_P(FuzzTest, MultiThreadedBiasedRemove) {
  const int batch_size = TypeParam::kBatchSize;

  TypeParam env;
  ThreadManager threads;
  threads.Start(10, [&](int) { env.RandomlyPoke(); });

  auto start = absl::Now();
  while (start + absl::Seconds(1) > absl::Now()) env.Remove(batch_size);
  threads.Stop();
}

TYPED_TEST_P(FuzzTest, MultiThreadedBiasedShrink) {
  TypeParam env;
  ThreadManager threads;
  threads.Start(10, [&](int) { env.RandomlyPoke(); });

  auto start = absl::Now();
  while (start + absl::Seconds(1) > absl::Now()) env.Shrink();
  threads.Stop();
}

TYPED_TEST_P(FuzzTest, MultiThreadedBiasedGrow) {
  TypeParam env;
  ThreadManager threads;
  threads.Start(10, [&](int) { env.RandomlyPoke(); });

  auto start = absl::Now();
  while (start + absl::Seconds(1) > absl::Now()) env.Grow();
  threads.Stop();
}

REGISTER_TYPED_TEST_SUITE_P(FuzzTest, MultiThreadedUnbiased,
                            MultiThreadedBiasedInsert,
                            MultiThreadedBiasedRemove, MultiThreadedBiasedGrow,
                            MultiThreadedBiasedShrink);

TEST(ShardedTransferCacheManagerTest, DefaultConstructorDisables) {
  if (!subtle::percpu::IsFast()) {
    return;
  }

  ShardedTransferCacheManager manager(nullptr);
  for (int size_class = 0; size_class < kNumClasses; ++size_class) {
    EXPECT_FALSE(manager.should_use(size_class));
  }
}

TEST(ShardedTransferCacheManagerTest, GenericCacheExperiment) {
  if (!subtle::percpu::IsFast()) {
    return;
  }

  ShardedTransferCacheManager manager(nullptr);
  manager.Init();
  EXPECT_FALSE(manager.UseGenericCache());
}

TEST(ShardedTransferCacheManagerTest, MinimumNumShards) {
  if (!subtle::percpu::IsFast()) {
    return;
  }

  using ShardedManager = FakeShardedTransferCacheEnvironment::ShardedManager;
  constexpr int kNumShards = ShardedManager::kMinShardsAllowed - 1;
  TC_ASSERT_GT(kNumShards, 0);
  FakeShardedTransferCacheEnvironment env(kNumShards,
                                          /*use_generic_cache=*/true);
  ShardedManager& manager = env.sharded_manager();

  EXPECT_FALSE(manager.shard_initialized(0));
  EXPECT_FALSE(manager.shard_initialized(1));
  for (int size_class = 0; size_class < kNumClasses; ++size_class) {
    EXPECT_FALSE(manager.should_use(size_class));
  }

  size_t metadata = env.MetadataAllocated();
  // We should have allocated some bare minimum metadata to make sure that any
  // requests are properly redirected to the lower caches if any request comes
  // our way.
  EXPECT_GT(metadata, 0);

  // Push something onto cpu 0/shard 0. We should initialize new shard, but any
  // request to it shouldn't change its state. It's capacity should also be zero
  // after initialization.
  {
    void* ptr;
    env.central_freelist().AllocateBatch(absl::MakeSpan(&ptr, 1));
    env.SetCurrentCpu(0);
    manager.Push(kSizeClass, ptr);
    // We should be able to initialize the shard, but its capacity should be
    // zero. That is, the number of objects in the cache should remain zero
    // after the Push.
    EXPECT_TRUE(manager.shard_initialized(0));
    EXPECT_FALSE(manager.shard_initialized(1));
    EXPECT_EQ(manager.tc_length(0, kSizeClass), 0);
    EXPECT_EQ(manager.TotalObjectsOfClass(kSizeClass), 0);
    EXPECT_EQ(manager.GetStats(kSizeClass).capacity, 0);
    EXPECT_EQ(manager.GetStats(kSizeClass).max_capacity, 0);
    EXPECT_GT(env.MetadataAllocated(), metadata);
    metadata = env.MetadataAllocated();
  }

  // Popping should not change sharded transfer cache's state, but it should
  // also not deinitialize the shard.
  {
    void* ptr = manager.Pop(kSizeClass);
    ASSERT_NE(ptr, nullptr);
    env.central_freelist().FreeBatch({&ptr, 1});
    EXPECT_TRUE(manager.shard_initialized(0));
    EXPECT_FALSE(manager.shard_initialized(1));
    EXPECT_EQ(manager.tc_length(0, kSizeClass), 0);
    EXPECT_EQ(manager.TotalObjectsOfClass(kSizeClass), 0);
    EXPECT_EQ(manager.GetStats(kSizeClass).capacity, 0);
    EXPECT_EQ(manager.GetStats(kSizeClass).max_capacity, 0);
    EXPECT_EQ(env.MetadataAllocated(), metadata);
  }

  // Push something onto cpu 1, also shard 0. As before, this shouldn't change
  // sharded transfer cache's state.
  {
    void* ptr;
    env.central_freelist().AllocateBatch({&ptr, 1});
    env.SetCurrentCpu(1);
    manager.Push(kSizeClass, ptr);
    EXPECT_TRUE(manager.shard_initialized(0));
    EXPECT_FALSE(manager.shard_initialized(1));
    EXPECT_EQ(manager.tc_length(1, kSizeClass), 0);
    EXPECT_EQ(manager.TotalObjectsOfClass(kSizeClass), 0);
    EXPECT_EQ(manager.GetStats(kSizeClass).capacity, 0);
    EXPECT_EQ(manager.GetStats(kSizeClass).max_capacity, 0);
    // No new metadata allocated
    EXPECT_EQ(env.MetadataAllocated(), metadata);
  }

  // Push something onto cpu 2/shard 1. We should initialize new shard, but any
  // request to it shouldn't change its state. It's capacity should also be zero
  // after initialization.
  {
    void* ptr;
    env.central_freelist().AllocateBatch({&ptr, 1});
    env.SetCurrentCpu(2);
    manager.Push(kSizeClass, ptr);
    EXPECT_TRUE(manager.shard_initialized(0));
    EXPECT_TRUE(manager.shard_initialized(1));
    EXPECT_EQ(manager.tc_length(2, kSizeClass), 0);
    EXPECT_EQ(manager.TotalObjectsOfClass(kSizeClass), 0);
    EXPECT_EQ(manager.GetStats(kSizeClass).capacity, 0);
    EXPECT_EQ(manager.GetStats(kSizeClass).max_capacity, 0);
    EXPECT_GT(env.MetadataAllocated(), metadata);
  }
}

TEST(ShardedTransferCacheManagerTest, ShardsOnDemand) {
  if (!subtle::percpu::IsFast()) {
    return;
  }

  using ShardedManager = FakeShardedTransferCacheEnvironment::ShardedManager;
  constexpr int kNumShards = ShardedManager::kMinShardsAllowed;
  for (bool generic_cache_enabled : {false, true}) {
    FakeShardedTransferCacheEnvironment env(kNumShards, generic_cache_enabled);
    ShardedManager& manager = env.sharded_manager();

    EXPECT_FALSE(manager.shard_initialized(0));
    EXPECT_FALSE(manager.shard_initialized(1));
    EXPECT_FALSE(manager.shard_initialized(2));

    size_t metadata = env.MetadataAllocated();
    // We already allocated some data for the sharded transfer cache.
    EXPECT_GT(metadata, 0);

    // Push something onto cpu 0/shard0.
    {
      void* ptr;
      env.central_freelist().AllocateBatch({&ptr, 1});
      env.SetCurrentCpu(0);
      manager.Push(kSizeClass, ptr);
      EXPECT_TRUE(manager.shard_initialized(0));
      EXPECT_EQ(manager.tc_length(0, kSizeClass), 1);
      EXPECT_EQ(manager.TotalObjectsOfClass(kSizeClass), 1);
      EXPECT_FALSE(manager.shard_initialized(1));
      EXPECT_GT(env.MetadataAllocated(), metadata);
      metadata = env.MetadataAllocated();
    }

    // Popping again should work, but not deinitialize the shard.
    {
      void* ptr = manager.Pop(kSizeClass);
      ASSERT_NE(ptr, nullptr);
      env.central_freelist().FreeBatch({&ptr, 1});
      EXPECT_TRUE(manager.shard_initialized(0));
      EXPECT_EQ(manager.tc_length(0, kSizeClass), 0);
      EXPECT_EQ(manager.TotalObjectsOfClass(kSizeClass), 0);
      EXPECT_FALSE(manager.shard_initialized(1));
      EXPECT_EQ(env.MetadataAllocated(), metadata);
    }

    // Push something onto cpu 1, also shard 0.
    {
      void* ptr;
      env.central_freelist().AllocateBatch({&ptr, 1});
      env.SetCurrentCpu(1);
      manager.Push(kSizeClass, ptr);
      EXPECT_TRUE(manager.shard_initialized(0));
      EXPECT_EQ(manager.tc_length(1, kSizeClass), 1);
      EXPECT_EQ(manager.TotalObjectsOfClass(kSizeClass), 1);
      EXPECT_FALSE(manager.shard_initialized(1));
      // No new metadata allocated
      EXPECT_EQ(env.MetadataAllocated(), metadata);
    }

    // Push something onto cpu 2/shard 1.
    {
      void* ptr;
      env.central_freelist().AllocateBatch({&ptr, 1});
      env.SetCurrentCpu(2);
      manager.Push(kSizeClass, ptr);
      EXPECT_TRUE(manager.shard_initialized(0));
      EXPECT_TRUE(manager.shard_initialized(1));
      EXPECT_EQ(manager.tc_length(2, kSizeClass), 1);
      EXPECT_EQ(manager.TotalObjectsOfClass(kSizeClass), 2);
      EXPECT_GT(env.MetadataAllocated(), metadata);
    }
  }
}

class SingleInitFreeList : public MinimalFakeCentralFreeList {
 public:
  void Init(size_t size_class,
            central_freelist_internal::CflHugepageOccupancyPrioritization) {
    TC_CHECK(!initialized_);
    initialized_ = true;
    size_class_ = size_class;
  }
  [[nodiscard]] int size_class() const { return size_class_; }

 private:
  bool initialized_ = false;
  size_t size_class_ = 0;
};

TEST(ShardedTransferCacheManagerTest, DoesNotDoubleInitFreeList) {
  if (!subtle::percpu::IsFast()) {
    return;
  }

  using ShardedManager =
      ShardedTransferCacheManagerBase<FakeShardedTransferCacheForwarder,
                                      FakeCpuLayout, SingleInitFreeList>;
  FakeShardedTransferCacheForwarder::SetGenericShardedCache(true);
  FakeShardedTransferCacheForwarder::SetShardedCacheForLargeClassesOnly(false);
  FakeCpuLayout cpu_layout;
  cpu_layout.Init(ShardedManager::kMinShardsAllowed);
  ShardedManager manager(&cpu_layout);
  manager.Init();

  SingleInitFreeList freelist;
  void* ptr;
  freelist.AllocateBatch({&ptr, 1});
  cpu_layout.SetCurrentCpu(0);
  manager.Push(kSizeClass, ptr);
  void* popped = manager.Pop(kSizeClass);
  ASSERT_EQ(popped, ptr);
  freelist.FreeBatch({&popped, 1});

  FakeShardedTransferCacheForwarder::SetGenericShardedCache(false);
}

TEST(ShardedTransferCacheManagerTest, PrintTelemetry) {
  if (!subtle::percpu::IsFast()) {
    return;
  }

  using ShardedManager = FakeShardedTransferCacheEnvironment::ShardedManager;
  constexpr int kNumShards = ShardedManager::kMinShardsAllowed;
  FakeShardedTransferCacheEnvironment env(kNumShards,
                                          /*use_generic_cache=*/true);
  ShardedManager& manager = env.sharded_manager();

  EXPECT_TRUE(manager.should_use(kSizeClass));

  // 1. Push elements to Shard 0 (CPU 0) and Shard 1 (CPU 2).
  void* ptr0;
  env.central_freelist().AllocateBatch(absl::MakeSpan(&ptr0, 1));
  env.SetCurrentCpu(0);
  manager.Push(kSizeClass, ptr0);

  void* ptr1;
  env.central_freelist().AllocateBatch(absl::MakeSpan(&ptr1, 1));
  env.SetCurrentCpu(2);
  manager.Push(kSizeClass, ptr1);

  // 2. Pop elements from Shard 0 (CPU 0).
  env.SetCurrentCpu(0);
  void* pop0 = manager.Pop(kSizeClass);
  ASSERT_NE(pop0, nullptr);
  env.central_freelist().FreeBatch({&pop0, 1});

  StatsCounters<kNumClasses> counts;
  counts[kSizeClass].Add(10);

  // 3. Verify Print.
  std::string output = PrintToString(
      1024 * 1024, [&](Printer& printer) { manager.Print(counts, printer); });

  EXPECT_THAT(output,
              ::testing::HasSubstr(absl::StrFormat("class %3d", kSizeClass)));
  EXPECT_THAT(output,
              ::testing::HasSubstr(absl::StrFormat("%8u insert hits", 2)));
  EXPECT_THAT(output,
              ::testing::HasSubstr(absl::StrFormat("%8u remove hits", 1)));
  EXPECT_THAT(output, ::testing::HasSubstr(absl::StrFormat("%8u objs", 1)));

  // 4. Verify PrintInPbtxt.
  std::string pbtxt_output = PrintToString(
      1024 * 1024,
      [&](PbtxtRegion& region) { manager.PrintInPbtxt(counts, region); });
  size_t class_size =
      FakeShardedTransferCacheForwarder::class_to_size(kSizeClass);
  EXPECT_THAT(pbtxt_output, ::testing::HasSubstr(
                                absl::StrFormat("sizeclass: %d", class_size)));
  EXPECT_THAT(pbtxt_output, ::testing::HasSubstr("insert_hits: 2"));
  EXPECT_THAT(pbtxt_output, ::testing::HasSubstr("remove_hits: 1"));
  EXPECT_THAT(pbtxt_output, ::testing::HasSubstr("used: 1"));
  EXPECT_THAT(pbtxt_output, ::testing::HasSubstr("frontend_allocations: 10"));

  // 5. Verify frontline hit rate does not underflow when backend removals
  // exceed estimated frontend operations (e.g., 2 removals vs 1 frontend op).
  env.SetCurrentCpu(2);
  void* pop1 = manager.Pop(kSizeClass);
  ASSERT_NE(pop1, nullptr);
  env.central_freelist().FreeBatch({&pop1, 1});

  StatsCounters<kNumClasses> low_counts;
  low_counts[kSizeClass].Add(1);
  std::string low_output = PrintToString(1024 * 1024, [&](Printer& printer) {
    manager.Print(low_counts, printer);
  });
  EXPECT_THAT(low_output, ::testing::HasSubstr(absl::StrFormat(
                              "class %3d [ %8zu bytes ] : %8u objs; %5.1f MiB; "
                              "%6.1f cum MiB; %5u capacity; %8u max_capacity; "
                              "%8u insert hits; %8u insert misses (%10lu "
                              "object misses); %8u remove hits; %8u remove "
                              "misses (%10lu object misses); 0.00000 frontline "
                              "hit rate",
                              kSizeClass, class_size, 0, 0.0, 0.0,
                              manager.GetStats(kSizeClass).capacity,
                              manager.GetStats(kSizeClass).max_capacity, 2, 0,
                              0UL, 2, 0, 0UL)));
}

TEST(ShardedTransferCacheManagerTest, GetStatsAggregatesInsertObjectMisses) {
  if (!subtle::percpu::IsFast()) {
    return;
  }

  using ShardedManager = FakeShardedTransferCacheEnvironment::ShardedManager;
  constexpr int kNumShards = ShardedManager::kMinShardsAllowed;
  FakeShardedTransferCacheEnvironment env(kNumShards,
                                          /*use_generic_cache=*/true);
  ShardedManager& manager = env.sharded_manager();
  ASSERT_TRUE(manager.should_use(kSizeClass));

  // Fill shard 0 to capacity one object at a time.
  env.SetCurrentCpu(0);
  void* ptr;
  env.central_freelist().AllocateBatch({&ptr, 1});
  manager.InsertRange(kSizeClass, absl::MakeSpan(&ptr, 1));
  const int capacity = manager.GetStats(kSizeClass).capacity;
  ASSERT_GT(capacity, 0);
  while (manager.GetStats(kSizeClass).used < capacity) {
    env.central_freelist().AllocateBatch({&ptr, 1});
    manager.InsertRange(kSizeClass, absl::MakeSpan(&ptr, 1));
  }
  ASSERT_EQ(manager.GetStats(kSizeClass).insert_misses, 0);
  ASSERT_EQ(manager.GetStats(kSizeClass).insert_object_misses, 0);

  // The next batch misses in full and is forwarded to the freelist.
  constexpr int kBatch = 4;
  void* batch[kBatch];
  env.central_freelist().AllocateBatch(batch);
  manager.InsertRange(kSizeClass, absl::MakeSpan(batch));

  const TransferCacheStats stats = manager.GetStats(kSizeClass);
  EXPECT_EQ(stats.used, capacity);
  EXPECT_EQ(stats.insert_misses, 1);
  EXPECT_EQ(stats.insert_object_misses, kBatch);

  StatsCounters<kNumClasses> counts;
  std::string output = PrintToString(
      1024 * 1024, [&](Printer& printer) { manager.Print(counts, printer); });
  EXPECT_THAT(output, ::testing::HasSubstr(absl::StrFormat(
                          "%8u insert misses (%10lu object misses)", 1,
                          static_cast<unsigned long>(kBatch))));

  std::string pbtxt_output = PrintToString(
      1024 * 1024,
      [&](PbtxtRegion& region) { manager.PrintInPbtxt(counts, region); });
  EXPECT_THAT(pbtxt_output, ::testing::HasSubstr("insert_misses: 1"));
  EXPECT_THAT(pbtxt_output, ::testing::HasSubstr(absl::StrFormat(
                                "insert_object_misses: %d", kBatch)));
}

namespace unit_tests {
using Env = FakeTransferCacheEnvironment<internal_transfer_cache::TransferCache<
    MockCentralFreeList, FakeTransferCacheForwarder>>;
INSTANTIATE_TYPED_TEST_SUITE_P(TransferCache, TransferCacheTest,
                               ::testing::Types<Env>);

}  // namespace unit_tests

namespace fuzz_tests {
// Use the FakeCentralFreeList instead of the MockCentralFreeList for fuzz tests
// as it avoids the overheads of mocks and allows more iterations of the fuzzing
// itself.
using Env = FakeTransferCacheEnvironment<internal_transfer_cache::TransferCache<
    MockCentralFreeList, FakeTransferCacheForwarder>>;
INSTANTIATE_TYPED_TEST_SUITE_P(TransferCache, FuzzTest, ::testing::Types<Env>);

}  // namespace fuzz_tests

namespace resize_tests {
struct MockTransferCacheManager {
  static constexpr size_t kNumBaseClasses = 3;
  static constexpr bool kHasColdClasses = true;
  static constexpr size_t kMaxSizeClassesToResize = 1;
  static constexpr size_t kNormalPartitions = 2;
  static constexpr size_t kSecurityPartitions = 1;
  static constexpr size_t kColdClassesStart =
      kNormalPartitions * kNumBaseClasses;
  static constexpr size_t kNumClasses = 3 * kNumBaseClasses;

  MOCK_METHOD(bool, ShrinkCache, (int size_class));
  MOCK_METHOD(bool, CanIncreaseCapacity, (int size_class));
  MOCK_METHOD(bool, IncreaseCacheCapacity, (int size_class));
  MOCK_METHOD(size_t, FetchCommitIntervalMisses, (int size_class));
};

TEST(RealTransferCacheTest, ResizeOccurs) {
  testing::StrictMock<MockTransferCacheManager> m;
  {
    testing::InSequence seq;
    EXPECT_CALL(m, FetchCommitIntervalMisses)
        .Times(3)
        .WillRepeatedly([](int size_class) { return size_class + 1; });
    EXPECT_CALL(m, CanIncreaseCapacity(2)).WillOnce(Return(true));
    EXPECT_CALL(m, ShrinkCache(0)).WillOnce(Return(true));
    EXPECT_CALL(m, IncreaseCacheCapacity(2)).WillOnce(Return(true));

    EXPECT_CALL(m, FetchCommitIntervalMisses)
        .Times(3)
        .WillRepeatedly([](int size_class) { return size_class + 1; });
    EXPECT_CALL(m, CanIncreaseCapacity(5)).WillOnce(Return(true));
    EXPECT_CALL(m, ShrinkCache(3)).WillOnce(Return(false));
    EXPECT_CALL(m, ShrinkCache(4)).WillOnce(Return(true));
    EXPECT_CALL(m, IncreaseCacheCapacity(5)).WillOnce(Return(true));

    EXPECT_CALL(m, FetchCommitIntervalMisses)
        .Times(3)
        .WillRepeatedly([](int size_class) { return size_class + 1; });
    EXPECT_CALL(m, CanIncreaseCapacity(8)).WillOnce(Return(true));
    EXPECT_CALL(m, ShrinkCache(6)).WillOnce(Return(true));
    EXPECT_CALL(m, IncreaseCacheCapacity(8)).WillOnce(Return(true));
  }
  internal_transfer_cache::TryResizingCaches(m);
  testing::Mock::VerifyAndClear(&m);
}

TEST(RealTransferCacheTest, DoesNotLeakCapacity) {
  testing::StrictMock<MockTransferCacheManager> m;
  {
    testing::InSequence seq;
    EXPECT_CALL(m, FetchCommitIntervalMisses)
        .Times(3)
        .WillRepeatedly([](int size_class) { return size_class + 1; });
    EXPECT_CALL(m, CanIncreaseCapacity(2)).WillOnce(Return(true));
    EXPECT_CALL(m, ShrinkCache(0)).WillOnce(Return(true));
    EXPECT_CALL(m, IncreaseCacheCapacity)
        .Times(10)  // large enough to force scans across all size_classes
        .WillRepeatedly(Return(false));
    EXPECT_CALL(m, IncreaseCacheCapacity).WillOnce(Return(true));

    EXPECT_CALL(m, FetchCommitIntervalMisses)
        .Times(3)
        .WillRepeatedly([](int size_class) { return size_class + 1; });
    EXPECT_CALL(m, CanIncreaseCapacity(5)).WillOnce(Return(true));
    EXPECT_CALL(m, ShrinkCache(3)).WillOnce(Return(true));
    EXPECT_CALL(m, IncreaseCacheCapacity)
        .Times(10)  // large enough to force scans across all size_classes
        .WillRepeatedly(Return(false));
    EXPECT_CALL(m, IncreaseCacheCapacity).WillOnce(Return(true));

    EXPECT_CALL(m, FetchCommitIntervalMisses)
        .Times(3)
        .WillRepeatedly([](int size_class) { return size_class + 1; });
    EXPECT_CALL(m, CanIncreaseCapacity(8)).WillOnce(Return(true));
    EXPECT_CALL(m, ShrinkCache(6)).WillOnce(Return(true));
    EXPECT_CALL(m, IncreaseCacheCapacity)
        .Times(10)  // large enough to force scans across all size_classes
        .WillRepeatedly(Return(false));
    EXPECT_CALL(m, IncreaseCacheCapacity).WillOnce(Return(true));
  }

  internal_transfer_cache::TryResizingCaches(m);
  testing::Mock::VerifyAndClear(&m);
}

template <typename Env>
using RealTransferCacheTest = ::testing::Test;
TYPED_TEST_SUITE_P(RealTransferCacheTest);

TYPED_TEST_P(RealTransferCacheTest, StressResize) {
  TypeParam env;

  // Count capacity (measured in batches) currently allowed in the cache.
  auto count_batches = [&env]() {
    int batch_count = 0;
    for (int size_class = 0; size_class < kNumClasses; ++size_class) {
      const size_t batch_size =
          env.transfer_cache_manager().forwarder().num_objects_to_move(
              size_class);
      const int capacity =
          env.transfer_cache_manager().GetStats(size_class).capacity;
      batch_count += batch_size > 0 ? capacity / batch_size : 0;
    }
    return batch_count;
  };

  const int total_capacity = count_batches();

  ThreadManager threads;
  threads.Start(5, [&](int) { env.RandomlyPoke(); });

  auto start = absl::Now();
  while (start + absl::Seconds(1) > absl::Now()) {
    env.transfer_cache_manager().TryResizingCaches();
    absl::SleepFor(absl::Milliseconds(10));
  }
  threads.Stop();

  EXPECT_EQ(count_batches(), total_capacity);
}

REGISTER_TYPED_TEST_SUITE_P(RealTransferCacheTest, StressResize);

using TransferCacheRealEnv =
    MultiSizeClassTransferCacheEnvironment<TransferCacheManager>;

INSTANTIATE_TYPED_TEST_SUITE_P(TransferCache, RealTransferCacheTest,
                               ::testing::Types<TransferCacheRealEnv>);
TEST(TransferCacheManagerTest, PrintTelemetry) {
  TransferCacheRealEnv env;
  auto& manager = env.transfer_cache_manager();

  int size_class = 1;
  const size_t batch_size = manager.forwarder().num_objects_to_move(size_class);
  ASSERT_GT(batch_size, 0);

  // Perform 2 inserts of batch_size.
  env.Insert(size_class, batch_size);
  env.Insert(size_class, batch_size);

  // Perform 1 remove of batch_size.
  env.Remove(size_class, batch_size);

  StatsCounters<kNumClasses> counts;
  counts[size_class].Add(10);

  // 1. Verify Print telemetry.
  std::string output = PrintToString(
      1024 * 1024, [&](Printer& printer) { manager.Print(counts, printer); });

  EXPECT_THAT(output,
              ::testing::HasSubstr(absl::StrFormat("class %3d", size_class)));
  EXPECT_THAT(output,
              ::testing::HasSubstr(absl::StrFormat("%8u insert hits", 2)));
  EXPECT_THAT(output,
              ::testing::HasSubstr(absl::StrFormat("%8u remove hits", 1)));
  EXPECT_THAT(output,
              ::testing::HasSubstr(absl::StrFormat("%8u objs", batch_size)));
  EXPECT_THAT(
      output,
      ::testing::HasSubstr(absl::StrFormat(
          "class %3d [ %8zu bytes ] : %8u objs; %5.1f MiB; %6.1f cum "
          "MiB; %5u capacity; %5u max_capacity; %8u insert hits; %8u "
          "insert misses (%10lu object misses); %8u remove hits; %8u "
          "remove misses (%10lu object misses); 0.00000 frontline hit "
          "rate",
          size_class, manager.forwarder().class_to_size(size_class), batch_size,
          0.0, 0.0, manager.GetStats(size_class).capacity,
          manager.GetStats(size_class).max_capacity, 2, 0, 0UL, 1, 0, 0UL)));

  // 2. Verify PrintInPbtxt telemetry.
  std::string pbtxt_output = PrintToString(
      1024 * 1024,
      [&](PbtxtRegion& region) { manager.PrintInPbtxt(counts, region); });
  size_t class_size = manager.forwarder().class_to_size(size_class);
  EXPECT_THAT(pbtxt_output, ::testing::HasSubstr(
                                absl::StrFormat("sizeclass: %d", class_size)));
  EXPECT_THAT(pbtxt_output, ::testing::HasSubstr("insert_hits: 2"));
  EXPECT_THAT(pbtxt_output, ::testing::HasSubstr("remove_hits: 1"));
  EXPECT_THAT(pbtxt_output,
              ::testing::HasSubstr(absl::StrFormat("used: %d", batch_size)));
  EXPECT_THAT(pbtxt_output, ::testing::HasSubstr("frontend_allocations: 10"));
}

struct CountingTransferCacheForwarder {
  static constexpr size_t kBatch = 4;
  static constexpr size_t class_to_size(int) { return 64; }
  static constexpr size_t num_objects_to_move(int) { return kBatch; }

  void* Alloc(ArenaAlloc tag, size_t size, std::align_val_t alignment) {
    alloc_count.fetch_add(1, std::memory_order_relaxed);
    alloc_bytes.fetch_add(size, std::memory_order_relaxed);
    return inner.Alloc(tag, size, alignment);
  }

  static inline std::atomic<size_t> alloc_count{0};
  static inline std::atomic<size_t> alloc_bytes{0};
  FakeTransferCacheForwarder inner;
};

TEST(TransferCacheLazySlotsTest, AllocatesSlotsOnFirstInsertOnly) {
  using Cache =
      internal_transfer_cache::TransferCache<FakeCentralFreeList,
                                             CountingTransferCacheForwarder>;
  CountingTransferCacheForwarder::alloc_count.store(0);
  CountingTransferCacheForwarder::alloc_bytes.store(0);

  constexpr int kCap = 8;
  constexpr int kMaxCap = 16;
  Cache cache(/*size_class=*/1, Cache::Capacity{kCap, kMaxCap});

  // Construction does not eagerly allocate slots_.
  EXPECT_EQ(CountingTransferCacheForwarder::alloc_count.load(), 0);
  EXPECT_EQ(CountingTransferCacheForwarder::alloc_bytes.load(), 0);

  // Operations before the first InsertRange keep slots_ unallocated.
  cache.TryPlunder(1);
  EXPECT_TRUE(cache.ShrinkCache(1));
  EXPECT_TRUE(cache.IncreaseCacheCapacity(1));
  void* objs[CountingTransferCacheForwarder::kBatch];
  int removed = cache.RemoveRange(1, absl::MakeSpan(objs));
  ASSERT_EQ(removed, CountingTransferCacheForwarder::kBatch);
  EXPECT_EQ(CountingTransferCacheForwarder::alloc_count.load(), 0);

  // First InsertRange allocates max_capacity * sizeof(void*) once, including
  // when invoked under an outer AllocationGuard (e.g. CpuCache::Drain).
  {
    AllocationGuard outer_guard;
    cache.InsertRange(1, absl::MakeSpan(objs, removed));
  }
  EXPECT_EQ(CountingTransferCacheForwarder::alloc_count.load(), 1);
  EXPECT_EQ(CountingTransferCacheForwarder::alloc_bytes.load(),
            kMaxCap * sizeof(void*));
  EXPECT_EQ(cache.tc_length(), CountingTransferCacheForwarder::kBatch);

  // Subsequent RemoveRange and InsertRange reuse slots_ without reallocating.
  void* out[CountingTransferCacheForwarder::kBatch];
  ASSERT_EQ(cache.RemoveRange(1, absl::MakeSpan(out)),
            CountingTransferCacheForwarder::kBatch);
  cache.InsertRange(1, absl::MakeSpan(out));
  EXPECT_EQ(CountingTransferCacheForwarder::alloc_count.load(), 1);

  // Drain back to freelist to avoid test cleanup assertions.
  ASSERT_EQ(cache.RemoveRange(1, absl::MakeSpan(out)),
            CountingTransferCacheForwarder::kBatch);
  cache.freelist().FreeBatch(absl::MakeSpan(out));

  // Zero-capacity cache never allocates on InsertRange (falls through to CFL).
  Cache zero_cache(/*size_class=*/1, Cache::Capacity{0, 0});
  void* z_objs[CountingTransferCacheForwarder::kBatch];
  zero_cache.freelist().AllocateBatch(absl::MakeSpan(z_objs));
  zero_cache.InsertRange(1, absl::MakeSpan(z_objs));
  EXPECT_EQ(CountingTransferCacheForwarder::alloc_count.load(), 1);
}

}  // namespace resize_tests

}  // namespace
}  // namespace tcmalloc_internal
}  // namespace tcmalloc

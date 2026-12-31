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

#include "tcmalloc/cpu_cache.h"

#include <sys/mman.h>
#include <sys/prctl.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cfenv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <iostream>
#include <limits>
#include <new>
#include <optional>
#include <set>
#include <string>
#include <thread>  // NOLINT(build/c++11)
#include <tuple>
#include <utility>
#include <vector>

#include "benchmark/benchmark.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/base/dynamic_annotations.h"
#include "absl/base/optimization.h"
#include "absl/container/btree_set.h"
#include "absl/container/flat_hash_set.h"
#include "absl/functional/function_ref.h"
#include "absl/random/bit_gen_ref.h"
#include "absl/random/random.h"
#include "absl/strings/match.h"
#include "absl/strings/str_cat.h"
#include "absl/strings/str_format.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/clock.h"
#include "absl/time/time.h"
#include "absl/types/span.h"
#include "tcmalloc/common.h"
#include "tcmalloc/internal/affinity.h"
#include "tcmalloc/internal/bytes.h"
#include "tcmalloc/internal/config.h"
#include "tcmalloc/internal/fake_clock.h"
#include "tcmalloc/internal/logging.h"
#include "tcmalloc/internal/optimization.h"
#include "tcmalloc/internal/percpu.h"
#include "tcmalloc/internal/percpu_tcmalloc.h"
#include "tcmalloc/internal/size_class_info.h"
#include "tcmalloc/internal/sysinfo.h"
#include "tcmalloc/mock_central_freelist.h"
#include "tcmalloc/mock_cpu_cache.h"
#include "tcmalloc/mock_transfer_cache.h"
#include "tcmalloc/parameters.h"
#include "tcmalloc/sizemap.h"
#include "tcmalloc/static_vars.h"
#include "tcmalloc/tcmalloc_policy.h"
#include "tcmalloc/testing/testutil.h"
#include "tcmalloc/testing/thread_manager.h"
#include "tcmalloc/transfer_cache.h"

namespace tcmalloc {
namespace tcmalloc_internal {
namespace subtle::percpu {
class TcmallocTest {
 public:
  static int VirtualCpuSynchronize() { return VirtualCpu::Synchronize(); }
};
}  // namespace subtle::percpu

namespace {

using CpuCache = CpuCache<TestStaticForwarder>;
using MissCount = CpuCache::MissCount;
using PerClassMissType = CpuCache::PerClassMissType;

TEST(CpuCacheTest, MinimumShardsForGenericCache) {
  if (!subtle::percpu::IsFast()) {
    return;
  }
  CpuCache cache;
  cache.Init();
  cache.Activate();

  using ShardedManager = TestStaticForwarder::ShardedManager;
  TestStaticForwarder& forwarder = cache.forwarder();
  forwarder.SetShardedCacheForLargeClassesOnly(false);
  forwarder.SetGenericShardedCache(true);

  ShardedManager& sharded_transfer_cache = forwarder.sharded_transfer_cache();
  constexpr int kNumShards = ShardedManager::kMinShardsAllowed - 1;
  TC_ASSERT_GT(kNumShards, 0);
  forwarder.InitializeShardedManager(kNumShards);

  constexpr int kCpuId = 0;
  ScopedFakeCpuId fake_cpu_id(kCpuId);
  EXPECT_FALSE(sharded_transfer_cache.shard_initialized(0));
  EXPECT_EQ(sharded_transfer_cache.NumActiveShards(), 0);
  EXPECT_EQ(forwarder.transfer_cache().tc_length(kSizeClass), 0);

  constexpr size_t kSizeClass = 1;
  const size_t num_to_move = cache.forwarder().num_objects_to_move(kSizeClass);

  // Allocate an object. As we are using less than kMinShardsAllowed number of
  // shards, we should bypass sharded transfer cache entirely.
  void* ptr = cache.Allocate(kSizeClass);
  for (int size_class = 1; size_class < kNumClasses; ++size_class) {
    EXPECT_FALSE(sharded_transfer_cache.should_use(size_class));
    EXPECT_EQ(sharded_transfer_cache.GetStats(size_class).capacity, 0);
    EXPECT_EQ(sharded_transfer_cache.GetStats(size_class).max_capacity, 0);
  }
  // No requests are sent to sharded transfer cache. So, it should stay
  // uninitialized.
  EXPECT_EQ(sharded_transfer_cache.tc_length(kCpuId, kSizeClass), 0);
  EXPECT_FALSE(sharded_transfer_cache.shard_initialized(0));
  EXPECT_EQ(sharded_transfer_cache.NumActiveShards(), 0);
  EXPECT_EQ(forwarder.transfer_cache().tc_length(kSizeClass), 0);

  cache.Deallocate(ptr, kSizeClass);
  cache.Drain(0);
  EXPECT_EQ(sharded_transfer_cache.tc_length(kCpuId, kSizeClass), 0);
  EXPECT_FALSE(sharded_transfer_cache.shard_initialized(0));
  EXPECT_EQ(sharded_transfer_cache.NumActiveShards(), 0);
  // We should deallocate directly to the LIFO transfer cache.
  EXPECT_EQ(forwarder.transfer_cache().tc_length(kSizeClass),
            num_to_move / 2 + 1);
}

TEST(CpuCacheTest, UsesShardedAsBackingCache) {
  if (!subtle::percpu::IsFast()) {
    return;
  }
  CpuCache cache;
  cache.Init();
  cache.Activate();

  using ShardedManager = TestStaticForwarder::ShardedManager;
  TestStaticForwarder& forwarder = cache.forwarder();
  forwarder.SetShardedCacheForLargeClassesOnly(false);
  forwarder.SetGenericShardedCache(true);

  ShardedManager& sharded_transfer_cache = forwarder.sharded_transfer_cache();
  constexpr int kNumShards = ShardedManager::kMinShardsAllowed;
  TC_ASSERT_GT(kNumShards, 0);
  forwarder.InitializeShardedManager(kNumShards);

  ScopedFakeCpuId fake_cpu_id(0);
  EXPECT_FALSE(sharded_transfer_cache.shard_initialized(0));
  EXPECT_EQ(sharded_transfer_cache.NumActiveShards(), 0);

  constexpr size_t kSizeClass = 1;
  TransferCacheStats sharded_stats =
      sharded_transfer_cache.GetStats(kSizeClass);
  EXPECT_EQ(sharded_stats.remove_hits, 0);
  EXPECT_EQ(sharded_stats.remove_misses, 0);
  EXPECT_EQ(sharded_stats.insert_hits, 0);
  EXPECT_EQ(sharded_stats.insert_misses, 0);

  // Allocate an object and make sure that we allocate from the sharded transfer
  // cache and that the sharded cache has been initialized.
  void* ptr = cache.Allocate(kSizeClass);
  sharded_stats = sharded_transfer_cache.GetStats(kSizeClass);
  EXPECT_EQ(sharded_stats.remove_hits, 0);
  EXPECT_EQ(sharded_stats.remove_misses, 1);
  EXPECT_EQ(sharded_stats.insert_hits, 0);
  EXPECT_EQ(sharded_stats.insert_misses, 0);
  EXPECT_TRUE(sharded_transfer_cache.shard_initialized(0));
  EXPECT_EQ(sharded_transfer_cache.NumActiveShards(), 1);

  // Free objects to confirm that they are indeed released back to the sharded
  // transfer cache.
  cache.Deallocate(ptr, kSizeClass);
  cache.Drain(0);
  sharded_stats = sharded_transfer_cache.GetStats(kSizeClass);
  EXPECT_EQ(sharded_stats.insert_hits, 1);
  EXPECT_EQ(sharded_stats.insert_misses, 0);

  // Ensure that we never use legacy transfer cache by checking that hits and
  // misses are zero.
  TransferCacheStats tc_stats = forwarder.transfer_cache().GetStats(kSizeClass);
  EXPECT_EQ(tc_stats.remove_hits, 0);
  EXPECT_EQ(tc_stats.remove_misses, 0);
  EXPECT_EQ(tc_stats.insert_hits, 0);
  EXPECT_EQ(tc_stats.insert_misses, 0);
  forwarder.SetGenericShardedCache(false);
}

TEST(CpuCacheTest, DrainShardedFromUnregisteredThread) {
  if (!subtle::percpu::IsFast()) {
    return;
  }
  CpuCache cache;
  cache.Init();
  cache.Activate();

  using ShardedManager = TestStaticForwarder::ShardedManager;
  TestStaticForwarder& forwarder = cache.forwarder();
  forwarder.SetShardedCacheForLargeClassesOnly(false);
  forwarder.SetGenericShardedCache(true);

  constexpr int kNumShards = ShardedManager::kMinShardsAllowed;
  TC_ASSERT_GT(kNumShards, 0);
  forwarder.InitializeShardedManager(kNumShards);

  constexpr size_t kSizeClass = 1;
  {
    ScopedFakeCpuId fake_cpu_id(0);
    void* ptr = cache.Allocate(kSizeClass);
    cache.Deallocate(ptr, kSizeClass);
  }

  {
    ScopedUnregisterRseq unregister_rseq;
    ASSERT_FALSE(subtle::percpu::IsFastNoInit());
    cache.Drain(0);
    EXPECT_FALSE(subtle::percpu::IsFastNoInit());
  }

  TransferCacheStats tc_stats = forwarder.transfer_cache().GetStats(kSizeClass);
  EXPECT_EQ(tc_stats.insert_hits, 1);
  forwarder.SetGenericShardedCache(false);
}

TEST(CpuCacheTest, ResizeInfoNoFalseSharing) {
  const size_t resize_info_size = CpuCachePeer::ResizeInfoSize<CpuCache>();
  EXPECT_EQ(resize_info_size % ABSL_CACHELINE_SIZE, 0) << resize_info_size;
  EXPECT_EQ(resize_info_size, 128);
  const size_t resize_data_size =
      CpuCachePeer::PerCpuResizeDataSize<CpuCache>();
  EXPECT_EQ(resize_data_size % ABSL_CACHELINE_SIZE, 0) << resize_data_size;
}

TEST(CpuCacheTest, Metadata) {
  if (!subtle::percpu::IsFast()) {
    return;
  }

  const int num_cpus = NumCPUs();

  CpuCache cache;
  cache.Init();
  cache.Activate();

  SlabShiftBounds shift_bounds = cache.GetPerCpuSlabShiftBounds();

  PerCPUMetadataState r = cache.MetadataMemoryUsage();
  size_t slabs_size = subtle::percpu::GetSlabsAllocSize(
      subtle::percpu::ToShiftType(shift_bounds.max_shift), num_cpus);
  size_t resize_size = num_cpus * CpuCachePeer::CpuStateSize(cache);
  size_t begins_size = kNumClasses * sizeof(std::atomic<uint16_t>);
  EXPECT_EQ(r.virtual_size, slabs_size + resize_size + begins_size);
  EXPECT_EQ(r.resident_size, 0);

  auto count_cores = [&]() {
    int populated_cores = 0;
    for (int i = 0; i < num_cpus; i++) {
      if (cache.HasPopulated(i)) {
        populated_cores++;
      }
    }
    return populated_cores;
  };

  EXPECT_EQ(0, count_cores());

  const size_t kSizeClass = 2;
  const size_t num_to_move = cache.forwarder().num_objects_to_move(kSizeClass);

  TransferCacheStats tc_stats =
      cache.forwarder().transfer_cache().GetStats(kSizeClass);
  EXPECT_EQ(tc_stats.remove_hits, 0);
  EXPECT_EQ(tc_stats.remove_misses, 0);
  EXPECT_EQ(tc_stats.remove_object_misses, 0);
  EXPECT_EQ(tc_stats.insert_hits, 0);
  EXPECT_EQ(tc_stats.insert_misses, 0);
  EXPECT_EQ(tc_stats.insert_object_misses, 0);

  // Allocate() populates the slab of the current CPU and refills it in a
  // single slow path.  The slow path takes hundreds of microseconds (it page
  // faults the fresh per-CPU slab region), and with rseq registered any
  // reschedule in that window, including an involuntary context switch back
  // onto the same CPU, clears the cached slabs pointer: TcmallocSlab::Grow
  // then refuses to grow the capacity and Refill fetches a single object
  // instead of a batch.  Pinning the thread's affinity does not prevent this,
  // so inject a fake CPU ID for just this call, which unregisters rseq for
  // its duration and makes the refill independent of scheduling.
  constexpr int kCpuId = 0;
  void* ptr;
  {
    ScopedFakeCpuId fake_cpu_id(kCpuId);
    ptr = cache.Allocate(kSizeClass);
  }
  EXPECT_NE(ptr, nullptr);
  EXPECT_EQ(1, count_cores());

  // We don't care if the transfer cache hit or missed, but the CPU cache
  // should have done the operation.
  tc_stats = cache.forwarder().transfer_cache().GetStats(kSizeClass);
  EXPECT_EQ(tc_stats.remove_hits + tc_stats.remove_misses, 1);
  EXPECT_EQ(tc_stats.remove_object_misses, num_to_move);
  EXPECT_EQ(tc_stats.insert_hits, 0);
  EXPECT_EQ(tc_stats.insert_misses, 0);
  EXPECT_EQ(tc_stats.insert_object_misses, 0);

  r = cache.MetadataMemoryUsage();
  EXPECT_EQ(
      r.virtual_size,
      resize_size + begins_size +
          subtle::percpu::GetSlabsAllocSize(
              subtle::percpu::ToShiftType(shift_bounds.max_shift), num_cpus));

  // We expect to fault in a single core, but we may end up faulting an
  // entire hugepage worth of memory when we touch that core and another when
  // touching the header.
  const size_t core_slab_size = r.virtual_size / num_cpus;
  const size_t upper_bound =
      ((core_slab_size + kHugePageSize - 1) & ~(kHugePageSize - 1)) +
      kHugePageSize;

  // A single core may be less than the full slab (core_slab_size), since we
  // do not touch every page within the slab.
  EXPECT_GT(r.resident_size, 0);
  EXPECT_LE(r.resident_size, upper_bound)
      << count_cores() << " " << core_slab_size << " " << kHugePageSize;

  // This test is much more sensitive to implementation details of the per-CPU
  // cache.  It may need to be updated from time to time.  These numbers were
  // calculated by MADV_NOHUGEPAGE'ing the memory used for the slab and
  // measuring the resident size.
  switch (shift_bounds.max_shift) {
    case 13:
      EXPECT_GE(r.resident_size, 4096);
      break;
    case 18:
    case 19:
      EXPECT_GE(r.resident_size, 8192);
      break;
    default:
      ASSUME(false);
      break;
  }

  // Read stats from the CPU caches.  This should not impact resident_size.
  const size_t max_cpu_cache_size = Parameters::max_per_cpu_cache_size();
  size_t total_used_bytes = 0;
  for (int cpu = 0; cpu < num_cpus; ++cpu) {
    size_t used_bytes = cache.UsedBytes(cpu);
    total_used_bytes += used_bytes;

    if (cpu == kCpuId) {
      EXPECT_GT(used_bytes, 0);
      EXPECT_TRUE(cache.HasPopulated(cpu));
    } else {
      EXPECT_EQ(used_bytes, 0);
      EXPECT_FALSE(cache.HasPopulated(cpu));
    }

    EXPECT_LE(cache.Unallocated(cpu), max_cpu_cache_size);
    EXPECT_EQ(cache.Capacity(cpu), max_cpu_cache_size);
    EXPECT_EQ(cache.Allocated(cpu) + cache.Unallocated(cpu),
              cache.Capacity(cpu));
  }

  for (int size_class = 1; size_class < kNumClasses; ++size_class) {
    // This is sensitive to the current growth policies of CpuCache.  It may
    // require updating from time-to-time.
    EXPECT_EQ(cache.TotalObjectsOfClass(size_class),
              (size_class == kSizeClass ? num_to_move - 1 : 0))
        << size_class;
  }
  EXPECT_EQ(cache.TotalUsedBytes(), total_used_bytes);

  PerCPUMetadataState post_stats = cache.MetadataMemoryUsage();
  // Confirm stats are within expected bounds.
  EXPECT_GT(post_stats.resident_size, 0);
  EXPECT_LE(post_stats.resident_size, upper_bound) << count_cores();
  // Confirm stats are unchanged.
  EXPECT_EQ(r.resident_size, post_stats.resident_size);

  // Tear down.
  cache.Deallocate(ptr, kSizeClass);
}

TEST(CpuCacheTest, CacheMissStats) {
  if (!subtle::percpu::IsFast()) {
    return;
  }

  const int num_cpus = NumCPUs();

  CpuCache cache;
  cache.Init();
  cache.Activate();

  //  The number of underflows and overflows must be zero for all the caches.
  for (int cpu = 0; cpu < num_cpus; ++cpu) {
    CpuCache::CpuCacheMissStats total_misses =
        cache.GetTotalCacheMissStats(cpu);
    CpuCache::CpuCacheMissStats shuffle_misses =
        cache.GetIntervalCacheMissStats(cpu, MissCount::kShuffle);
    EXPECT_EQ(total_misses.underflows, 0);
    EXPECT_EQ(total_misses.overflows, 0);
    EXPECT_EQ(shuffle_misses.underflows, 0);
    EXPECT_EQ(shuffle_misses.overflows, 0);
  }

  int allowed_cpu_id;
  const size_t kSizeClass = 2;
  void* ptr;
  {
    // Restrict this thread to a single core while allocating and processing the
    // slow path.
    //
    // TODO(b/151313823):  Without this restriction, we may access--for reading
    // only--other slabs if we end up being migrated.  These may cause huge
    // pages to be faulted for those cores, leading to test flakiness.
    tcmalloc_internal::ScopedAffinityMask mask(
        tcmalloc_internal::AllowedCpus()[0]);
    allowed_cpu_id = subtle::percpu::TcmallocTest::VirtualCpuSynchronize();

    ptr = cache.Allocate(kSizeClass);

    if (mask.Tampered() ||
        allowed_cpu_id !=
            subtle::percpu::TcmallocTest::VirtualCpuSynchronize()) {
      return;
    }
  }

  for (int cpu = 0; cpu < num_cpus; ++cpu) {
    CpuCache::CpuCacheMissStats total_misses =
        cache.GetTotalCacheMissStats(cpu);
    CpuCache::CpuCacheMissStats shuffle_misses =
        cache.GetIntervalCacheMissStats(cpu, MissCount::kShuffle);
    if (cpu == allowed_cpu_id) {
      EXPECT_EQ(total_misses.underflows, 1);
      EXPECT_EQ(shuffle_misses.underflows, 1);
    } else {
      EXPECT_EQ(total_misses.underflows, 0);
      EXPECT_EQ(shuffle_misses.underflows, 0);
    }
    EXPECT_EQ(total_misses.overflows, 0);
    EXPECT_EQ(shuffle_misses.overflows, 0);
  }

  // Tear down.
  cache.Deallocate(ptr, kSizeClass);
}

static void ResizeSizeClasses(CpuCache& cache, const std::atomic<bool>& stop) {
  if (!subtle::percpu::IsFast()) {
    return;
  }

  // Wake up every 10ms to resize size classes. Let miss stats acummulate over
  // those 10ms.
  while (!stop.load(std::memory_order_acquire)) {
    if (cache.forwarder().capacity_pi() ==
        tcmalloc_internal::CapacityControlMode::kPI) {
      std::array<float, kNumClasses> max_uncapped_desire{0.0f};
      cache.ResizeSizeClassesPI(max_uncapped_desire);
    } else {
      cache.ResizeSizeClassesClassic();
    }
    absl::SleepFor(absl::Milliseconds(10));
  }
}

static void ShuffleThread(CpuCache& cache, const std::atomic<bool>& stop) {
  if (!subtle::percpu::IsFast()) {
    return;
  }

  // Wake up every 10ms to shuffle the caches so that we can allow misses to
  // accumulate during that interval
  while (!stop.load(std::memory_order_acquire)) {
    cache.ShuffleCpuCaches();
    absl::SleepFor(absl::Milliseconds(10));
  }
}

// Number of stress threads for the tests that spawn one thread per CPU and
// then sleep for a fixed interval on the main thread. NumCPUs() counts
// possible CPUs, which can far exceed the cores actually available to the
// test, so beyond a small number the extra spinning threads only starve the
// main thread. Under mlockall(MCL_FUTURE) (the *FailedBytesMlocked tests) every
// 8 MiB thread stack is additionally faulted in at creation.
static int NumStressThreads() { return std::min(NumCPUs(), 16); }

static void StressThread(CpuCache& cache, size_t thread_id,
                         const std::atomic<bool>& stop) {
  if (!subtle::percpu::IsFast()) {
    return;
  }

  std::vector<std::pair<size_t, void*>> blocks;
  absl::InsecureBitGen rnd;
  while (!stop.load(std::memory_order_acquire)) {
    const int what = absl::Uniform<int32_t>(rnd, 0, 2);
    if (what) {
      // Allocate an object for a class
      size_t size_class = absl::Uniform<int32_t>(rnd, 1, 3);
      void* ptr = cache.Allocate(size_class);
      blocks.emplace_back(std::make_pair(size_class, ptr));
    } else {
      // Deallocate an object for a class
      if (!blocks.empty()) {
        cache.Deallocate(blocks.back().second, blocks.back().first);
        blocks.pop_back();
      }
    }
  }

  // Cleaup. Deallocate rest of the allocated memory.
  for (int i = 0; i < blocks.size(); i++) {
    cache.Deallocate(blocks[i].second, blocks[i].first);
  }
}

void AllocateThenDeallocate(CpuCache& cache, int cpu, size_t size_class,
                            int ops) {
  std::vector<void*> objects;
  ScopedFakeCpuId fake_cpu_id(cpu);
  for (int i = 0; i < ops; ++i) {
    void* ptr = cache.Allocate(size_class);
    objects.push_back(ptr);
  }
  for (auto* ptr : objects) {
    cache.Deallocate(ptr, size_class);
  }
  objects.clear();
}

// In this test, we check if we can resize size classes based on the number of
// misses they encounter. First, we exhaust cache capacity by filling up
// larger size class as much as possible. Then, we try to allocate objects for
// the smaller size class. This should result in misses as we do not resize its
// capacity in the foreground when the feature is enabled. We confirm that it
// indeed encounters a capacity miss. We then resize size classes and allocate
// small size class objects again. We should be able to utilize an increased
// capacity for the size class to allocate and deallocate these objects. We also
// confirm that we do not lose the overall cpu cache capacity when we resize
// size class capacities.
TEST(CpuCacheTest, ResizeMaxCapacityTest) {
  if (!subtle::percpu::IsFast()) {
    return;
  }

  CpuCache cache;
  cache.Init();
  // Increase cache capacity so that we can exhaust max capacity for the size
  // class before hitting the maximum cache limit.
  const size_t max_cpu_cache_size = 128 << 10 << 10;
  cache.SetCacheLimit(max_cpu_cache_size);
  cache.Activate();

  // Temporarily fake being on the given CPU.
  constexpr int kCpuId = 0;
  constexpr int kCpuId1 = 1;

  for (auto large_class : {static_cast<size_t>(2), kColdClassesStart + 1}) {
    const int kLargeClass = large_class;
    constexpr int kGrowthFactor = 5;
    const int base_max_capacity = cache.GetMaxCapacity(kLargeClass);

    const size_t large_class_size =
        cache.forwarder().class_to_size(kLargeClass);
    ASSERT_LT(large_class_size * base_max_capacity, cache.CacheLimit());

    const size_t batch_size_large =
        cache.forwarder().num_objects_to_move(kLargeClass);

    size_t ops = 0;
    while (true) {
      // We allocate and deallocate additional batch_size number of objects each
      // time so that cpu cache suffers successive underflow and overflow, and
      // it can grow.
      ops += batch_size_large;
      AllocateThenDeallocate(cache, kCpuId, kLargeClass, ops);
      if (cache.GetCapacityOfSizeClass(kCpuId, kLargeClass) >=
          base_max_capacity) {
        break;
      }
    }

    size_t interval_misses = cache.GetIntervalSizeClassMisses(
        kCpuId, kLargeClass, PerClassMissType::kMaxCapacityTotal,
        PerClassMissType::kMaxCapacityResize);
    EXPECT_GT(interval_misses, 0);
    EXPECT_EQ(cache.GetCapacityOfSizeClass(kCpuId, kLargeClass),
              base_max_capacity);

    AllocateThenDeallocate(cache, kCpuId, kLargeClass, ops);
    EXPECT_GT(cache.GetIntervalSizeClassMisses(
                  kCpuId, kLargeClass, PerClassMissType::kMaxCapacityTotal,
                  PerClassMissType::kMaxCapacityResize),
              0);

    {
      ScopedFakeCpuId fake_cpu_id_1(kCpuId1);
      if (Parameters::capacity_pi() ==
          tcmalloc_internal::CapacityControlMode::kPI) {
        std::array<float, kNumClasses> max_uncapped_desire{0.0f};
        cache.ResizeSizeClassesPI(max_uncapped_desire);
        cache.ResizeSizeClassMaxCapacitiesPI(max_uncapped_desire,
                                             /*can_resize_slab=*/false);
      } else {
        cache.ResizeSizeClassMaxCapacitiesClassic();
      }
    }

    // The capacity should still be the same as before.
    EXPECT_EQ(cache.GetCapacityOfSizeClass(kCpuId, kLargeClass),
              base_max_capacity);

    const int resized_max_capacity = cache.GetMaxCapacity(kLargeClass);
    EXPECT_EQ(resized_max_capacity,
              base_max_capacity + kGrowthFactor * batch_size_large);

    interval_misses = cache.GetIntervalSizeClassMisses(
        kCpuId, kLargeClass, PerClassMissType::kMaxCapacityTotal,
        PerClassMissType::kMaxCapacityResize);
    EXPECT_EQ(interval_misses, 0);

    ops = 0;
    while (true) {
      // We allocate and deallocate additional batch_size number of objects each
      // time so that cpu cache suffers successive underflow and overflow, and
      // it can grow.
      ops += batch_size_large;
      AllocateThenDeallocate(cache, kCpuId, kLargeClass, ops);
      if (cache.GetCapacityOfSizeClass(kCpuId, kLargeClass) >=
              base_max_capacity &&
          ops >= base_max_capacity) {
        break;
      }
    }
    for (int i = 0; i < kGrowthFactor; ++i) {
      ops += batch_size_large;
      AllocateThenDeallocate(cache, kCpuId, kLargeClass, ops);
    }
    EXPECT_EQ(cache.GetCapacityOfSizeClass(kCpuId, kLargeClass),
              resized_max_capacity);
  }
}

// Temporarily disable FE_INEXACT while we are running operations that are
// actually allowed to use floats (test-only code, or things that would normally
// be run from the background thread, where we control the floating-point
// environment).
class ScopedDisableFPExceptions {
 public:
  ScopedDisableFPExceptions() {
    std::fegetenv(&saved_fenv_);
    fedisableexcept(FE_INEXACT);
  }
  ~ScopedDisableFPExceptions() { std::fesetenv(&saved_fenv_); }

 private:
  std::fenv_t saved_fenv_;
};

static void InduceOverflowsPI(
    int cpu, size_t size_class, bool overflow, CpuCache& cache,
    absl::FunctionRef<double(int)> overflows_for_capacity) {
  int overflows_int;
  {
    ScopedDisableFPExceptions fpe;
    int capacity = cache.GetCapacityOfSizeClass(cpu, size_class);
    double overflows = overflows_for_capacity(capacity);
    if (std::isnan(overflows) || overflows < 0.0) overflows = 0.0;
    overflows_int = std::lrint(overflows * 2.0);
  }
  for (int j = 0; j < overflows_int; ++j) {
    (void)CpuCachePeer::UpdateCapacityPI(cache, cpu, size_class, overflow);
  }
}

// Verify that the PI controller manages to find about the right
// set-point given a couple of different (time-invariant) function responses,
// and then that it manages to adapt to differing conditions.
//
// This is mostly qualitative and not quantitative; we do not attempt
// to rigorously verify properties such as bandwidth, stability etc..
static void RunPICapacityTest(bool overflow, bool run_explicit_resize) {
  CpuCache cache;
  {
    ScopedDisableFPExceptions fpe;
    FakeClock::ResetClock();
    FakeClock::Advance(absl::Milliseconds(10));
    cache.Init();
    cache.forwarder().capacity_pi_ =
        tcmalloc_internal::CapacityControlMode::kPI;
  }

  // We set up two size classes with very different behavior:
  //
  // kSmallClass is 8 bytes (should have ~0.83 misses/sec) and has 300
  // misses/sec at capacity 0 and drops off as sqrt(1-c²) at c=100.
  // This should end up somewhere around 100.
  //
  // kLargeClass is 4096 bytes (should have ~64 misses/sec), and will make
  // 200 misses/sec until we have capacity 50, then nothing. This should
  // end up somewhere around 50.
  //
  // kVeryLargeClass is 65536 bytes and single-span (should have ~256
  // misses/sec), and follows the same curve as kSmallClass. This should end up
  // somewhere around 52 (by solving the equation).
  SizeMap size_map;
  SizeClassInfo classes[] = {
      {0, 0, 0},          {8, kPageSize, 2},       {4096, 65536, 2},
      {65536, 65536, 16}, {kMaxSize, kMaxSize, 2},
  };
  constexpr size_t kSmallClass = 1;
  constexpr size_t kLargeClass = 2;
  constexpr size_t kVeryLargeClass = 3;
  ASSERT_TRUE(size_map.Init(classes));
  cache.forwarder().size_map_ = size_map;
  cache.forwarder().clock_ = FakeClock::GetClock();
  {
    ScopedDisableFPExceptions fpe;
    cache.Activate();
  }

  // Temporarily fake being on the given CPU.
  constexpr int kCpuId = 0;
  ScopedFakeCpuId fake_cpu_id(kCpuId);

  // Allocate a little bit to get the core populated.
  void* ptr = cache.Allocate(kSmallClass);
  cache.Deallocate(ptr, kSmallClass);

  std::array<float, kNumClasses> max_uncapped_desire{0.0f};
  {
    ScopedDisableFPExceptions fpe;
    CpuCachePeer::ResizeCpuSizeClassesPI(cache, kCpuId, max_uncapped_desire);
  }

  for (int i = 0; i < 100; ++i) {
    // We should not have much over- and undershoot in this case; only the step
    // function in kLargeClass is pretty bad. The small and large classes will
    // overshoot a bit and then leak down to right below the limit, before it
    // shoots up again (this is pretty much the expected behavior at high gain
    // and an area with zero misses).
    EXPECT_LT(cache.GetCapacityOfSizeClass(kCpuId, kSmallClass), 121);
    EXPECT_LT(cache.GetCapacityOfSizeClass(kCpuId, kLargeClass), 70);
    EXPECT_LT(cache.GetCapacityOfSizeClass(kCpuId, kVeryLargeClass), 54);

    // Also test undershoot after a certain point; we don't want standing
    // oscillations around the equilibrium point.
    if (i > 5) {
      EXPECT_GT(cache.GetCapacityOfSizeClass(kCpuId, kSmallClass), 95);
      EXPECT_GT(cache.GetCapacityOfSizeClass(kCpuId, kLargeClass), 45);
    }

    InduceOverflowsPI(kCpuId, kSmallClass, overflow, cache, [](int capacity) {
      return 300.0 * std::sqrt(1 - (capacity * 0.01) * (capacity * 0.01));
    });
    InduceOverflowsPI(kCpuId, kLargeClass, overflow, cache, [](int capacity) {
      return (capacity >= 50) ? 0.0 : 200.0;
    });
    InduceOverflowsPI(
        kCpuId, kVeryLargeClass, overflow, cache, [](int capacity) {
          return 300.0 * std::sqrt(1 - (capacity * 0.01) * (capacity * 0.01));
        });

    {
      ScopedDisableFPExceptions fpe;
      FakeClock::Advance(absl::Seconds(2));
      if (run_explicit_resize) {
        CpuCachePeer::ResizeCpuSizeClassesPI(cache, kCpuId,
                                             max_uncapped_desire);
      }
    }
  }

  {
    ScopedDisableFPExceptions fpe;
    if (overflow && !run_explicit_resize) {
      // This overshoots a bit to begin with, and since we never shrink
      // with overflows only, it will get stuck there.
      EXPECT_NEAR(120, cache.GetCapacityOfSizeClass(kCpuId, kSmallClass), 3.0);
    } else {
      EXPECT_NEAR(100, cache.GetCapacityOfSizeClass(kCpuId, kSmallClass), 3.0);
    }
    EXPECT_NEAR(50, cache.GetCapacityOfSizeClass(kCpuId, kLargeClass), 5.0);
    EXPECT_NEAR(52, cache.GetCapacityOfSizeClass(kCpuId, kVeryLargeClass), 3.0);

    // Now stop activity in all size classes; the capacity should go down to
    // the minimum batch size, although very slowly for some.
    for (int i = 0; i < 200; ++i) {
      FakeClock::Advance(absl::Seconds(2));
      CpuCachePeer::ResizeCpuSizeClassesPI(cache, kCpuId, max_uncapped_desire);
    }
  }

  // This should go down, but the zero rate is so close to the target
  // that we don't drop very much with the current code.
  EXPECT_LT(cache.GetCapacityOfSizeClass(kCpuId, kSmallClass), 95);

  EXPECT_NEAR(2, cache.GetCapacityOfSizeClass(kCpuId, kLargeClass), 3.0);
  EXPECT_NEAR(16, cache.GetCapacityOfSizeClass(kCpuId, kVeryLargeClass), 3.0);
}

TEST(CpuCacheTest, ResizeCapacityPITest) {
  if (!subtle::percpu::IsFast()) {
    return;
  }
  RunPICapacityTest(/*overflow=*/false, /*run_explicit_resize=*/true);
}

TEST(CpuCacheTest, MaxCapacityGrowsEvenWithoutResizePITest) {
  if (!subtle::percpu::IsFast()) {
    return;
  }
  RunPICapacityTest(/*overflow=*/true, /*run_explicit_resize=*/false);
}

TEST(CpuCacheTest, ResizeCapacityUnderUnusualFloatingPointModes) {
  if (!subtle::percpu::IsFast()) {
    return;
  }
  std::fenv_t saved_fenv;
  std::fegetenv(&saved_fenv);
  feenableexcept(FE_INEXACT);
  RunPICapacityTest(/*overflow=*/true, /*run_explicit_resize=*/true);
  std::fesetenv(&saved_fenv);
}

TEST(CpuCacheTest, ResizeMaxCapacityAndResizeSlabPI) {
  if (!subtle::percpu::IsFast()) {
    return;
  }

  FakeClock::ResetClock();
  FakeClock::Advance(absl::Milliseconds(10));

  CpuCache cache;
  cache.Init();
  cache.forwarder().capacity_pi_ = tcmalloc_internal::CapacityControlMode::kPI;
  cache.forwarder().dynamic_slab_enabled_ = true;
  cache.forwarder().clock_ = FakeClock::GetClock();

  // We set up two types of size classes with very different behavior:
  //
  // The first five classes are small(ish) and have 300 misses/sec at capacity 0
  // and drop off as sqrt(1-c²) at c=100. They should end up somewhere around
  // 100, depending a bit on the size of the class.
  //
  // kBusySizeClass is 1024 bytes and drops off much slower; only at c=100000.
  // This hits the max size.
  SizeMap size_map;
  constexpr size_t kNumSmallClasses = 2;
  constexpr size_t kBusySizeClass = kNumSmallClasses + 1;
  std::vector<SizeClassInfo> classes;
  for (unsigned i = 0; i < kBusySizeClass + 2; ++i) {
    classes.emplace_back(0, 0, 0);
  }

  classes[0].size = 0;
  classes[0].bytes = Bytes{0};
  classes[0].num_to_move = 0;

  for (unsigned sc = 1; sc <= kNumSmallClasses; ++sc) {
    classes[sc].size = sc * 8;
    classes[sc].bytes = Bytes{kPageSize};
    classes[sc].num_to_move = 2;
  }

  classes[kBusySizeClass].size = 1024;
  classes[kBusySizeClass].bytes = Bytes{kPageSize};
  classes[kBusySizeClass].num_to_move = 2;

  classes[kBusySizeClass + 1].size = kMaxSize;
  classes[kBusySizeClass + 1].bytes = Bytes{kMaxSize};
  classes[kBusySizeClass + 1].num_to_move = 2;

  ASSERT_TRUE(size_map.Init(classes));
  cache.forwarder().size_map_ = size_map;
  cache.Activate();

  // Temporarily fake being on the given CPU.
  constexpr int kCpuId = 0;
  ScopedFakeCpuId fake_cpu_id(kCpuId);

  // Allocate a little bit to get the core populated.
  void* ptr = cache.Allocate(1);
  cache.Deallocate(ptr, 1);

  std::array<float, kNumClasses> max_uncapped_desire{0.0f};
  CpuCachePeer::ResizeCpuSizeClassesPI(cache, kCpuId, max_uncapped_desire);

  // Run through a bit to let the desire converge.
  auto do_converge = [&] {
    for (int i = 0; i < 100; ++i) {
      for (unsigned sc = 1; sc <= kNumSmallClasses; ++sc) {
        InduceOverflowsPI(
            kCpuId, sc, /*overflow=*/true, cache, [](int capacity) {
              return 300.0 *
                     std::sqrt(1 - (capacity * 0.01) * (capacity * 0.01));
            });
      }
      InduceOverflowsPI(
          kCpuId, kBusySizeClass, /*overflow=*/true, cache, [](int capacity) {
            return 30000.0 *
                   std::sqrt(1 - (capacity * 0.00001) * (capacity * 0.00001));
          });
      FakeClock::Advance(absl::Seconds(2));
    }
  };
  do_converge();

  // Now the first class should have converged, and the busy one
  // should be pegged at the max (which is far below where it would want).
  EXPECT_NEAR(120, cache.GetCapacityOfSizeClass(kCpuId, /*size_class=*/1), 3.0);
  EXPECT_GT(cache.GetCapacityOfSizeClass(kCpuId, kBusySizeClass), 100);
  EXPECT_LT(cache.GetCapacityOfSizeClass(kCpuId, kBusySizeClass), 1000);
  EXPECT_EQ(cache.GetCapacityOfSizeClass(kCpuId, kBusySizeClass),
            cache.GetMaxCapacity(kBusySizeClass));

  // Resizing now should give much more to the busy class, without starving
  // the smaller ones too badly. (We first call ResizeCpuSizeClassesPI()
  // explicitly, to fill max_uncapped_desire.)
  std::fill(max_uncapped_desire.begin(), max_uncapped_desire.end(), 0.0f);
  CpuCachePeer::ResizeCpuSizeClassesPI(cache, kCpuId, max_uncapped_desire);
  EXPECT_EQ(14, CpuCachePeer::GetSlabShift(cache));
  cache.ResizeSizeClassMaxCapacitiesPI(max_uncapped_desire,
                                       /*can_resize_slab=*/false);
  EXPECT_EQ(14, CpuCachePeer::GetSlabShift(cache));  // No resize.

  EXPECT_NEAR(90, cache.GetMaxCapacity(/*size_class=*/1), 5.0);
  EXPECT_NEAR(90, cache.GetMaxCapacity(/*size_class=*/2), 5.0);
  EXPECT_GT(cache.GetMaxCapacity(kBusySizeClass), 1000);
  EXPECT_LT(cache.GetMaxCapacity(kBusySizeClass), 2000);

  // Let things converge again, with the new max.
  do_converge();

  std::fill(max_uncapped_desire.begin(), max_uncapped_desire.end(), 0.0f);
  CpuCachePeer::ResizeCpuSizeClassesPI(cache, kCpuId, max_uncapped_desire);
  cache.ResizeSizeClassMaxCapacitiesPI(max_uncapped_desire,
                                       /*can_resize_slab=*/true);
  EXPECT_EQ(15, CpuCachePeer::GetSlabShift(cache));  // Should be resized.

  // Now the smaller classes should get what they want (possibly more).
  // The busy class may still be starved (since we're not really able to
  // accurately distinguish _how_ much higher the desire is in each class;
  // this is an area for future improvement).
  EXPECT_GT(cache.GetMaxCapacity(/*size_class=*/1), 90);
  EXPECT_GT(cache.GetMaxCapacity(/*size_class=*/2), 90);
  EXPECT_GT(cache.GetMaxCapacity(kBusySizeClass), 1500);
}

static void ResizeMaxCapacities(CpuCache& cache,
                                const std::atomic<bool>& stop) {
  if (!subtle::percpu::IsFast()) {
    return;
  }

  // Wake up every 10ms to resize size classes. Let miss stats acummulate over
  // those 10ms.
  while (!stop.load(std::memory_order_acquire)) {
    if (cache.forwarder().capacity_pi() ==
        tcmalloc_internal::CapacityControlMode::kPI) {
      std::array<float, kNumClasses> max_uncapped_desire{0.0f};
      cache.ResizeSizeClassesPI(max_uncapped_desire);
      cache.ResizeSizeClassMaxCapacitiesPI(max_uncapped_desire,
                                           /*can_resize_slab=*/false);
    } else {
      cache.ResizeSizeClassMaxCapacitiesClassic();
    }
    absl::SleepFor(absl::Milliseconds(10));
  }
}

TEST(CpuCacheTest, StressMaxCapacityResize) {
  if (!subtle::percpu::IsFast()) {
    return;
  }

  CpuCache cache;
  cache.Init();
  cache.Activate();

  std::vector<std::thread> threads;
  std::thread resize_thread;
  const int n_threads = NumStressThreads();
  std::atomic<bool> stop(false);

  size_t old_max_capacity = 0;
  size_t new_max_capacity = 0;
  for (int size_class = 0; size_class < kNumClasses; ++size_class) {
    old_max_capacity += cache.GetMaxCapacity(size_class);
  }

  for (size_t t = 0; t < n_threads; ++t) {
    threads.push_back(
        std::thread(StressThread, std::ref(cache), t, std::ref(stop)));
  }
  resize_thread =
      std::thread(ResizeMaxCapacities, std::ref(cache), std::ref(stop));

  absl::SleepFor(absl::Milliseconds(100));
  stop = true;
  for (auto& t : threads) {
    t.join();
  }
  resize_thread.join();

  // Check that the total capacity is preserved after the stress test.
  size_t capacity = 0;
  const int num_cpus = NumCPUs();
  const size_t kTotalCapacity = num_cpus * Parameters::max_per_cpu_cache_size();
  for (int cpu = 0; cpu < num_cpus; ++cpu) {
    EXPECT_EQ(cache.Allocated(cpu) + cache.Unallocated(cpu),
              cache.Capacity(cpu));
    capacity += cache.Capacity(cpu);
  }
  for (int size_class = 0; size_class < kNumClasses; ++size_class) {
    new_max_capacity += cache.GetMaxCapacity(size_class);
  }
  EXPECT_EQ(new_max_capacity, old_max_capacity);

  EXPECT_EQ(capacity, kTotalCapacity);
}

TEST(CpuCacheTest, StressSizeClassResize) {
  if (!subtle::percpu::IsFast()) {
    return;
  }

  CpuCache cache;
  cache.Init();
  cache.Activate();

  std::vector<std::thread> threads;
  std::thread resize_thread;
  const int n_threads = NumStressThreads();
  std::atomic<bool> stop(false);

  for (size_t t = 0; t < n_threads; ++t) {
    threads.push_back(
        std::thread(StressThread, std::ref(cache), t, std::ref(stop)));
  }
  resize_thread =
      std::thread(ResizeSizeClasses, std::ref(cache), std::ref(stop));

  absl::SleepFor(absl::Milliseconds(100));
  stop = true;
  for (auto& t : threads) {
    t.join();
  }
  resize_thread.join();

  // Check that the total capacity is preserved after the stress test.
  size_t capacity = 0;
  const int num_cpus = NumCPUs();
  const size_t kTotalCapacity = num_cpus * Parameters::max_per_cpu_cache_size();
  for (int cpu = 0; cpu < num_cpus; ++cpu) {
    EXPECT_EQ(cache.Allocated(cpu) + cache.Unallocated(cpu),
              cache.Capacity(cpu));
    capacity += cache.Capacity(cpu);
  }
  EXPECT_EQ(capacity, kTotalCapacity);
}

TEST(CpuCacheTest, StealCpuCache) {
  if (!subtle::percpu::IsFast()) {
    return;
  }

  CpuCache cache;
  cache.Init();
  cache.Activate();

  std::vector<std::thread> threads;
  std::thread shuffle_thread;
  const int n_threads = NumStressThreads();
  std::atomic<bool> stop(false);

  for (size_t t = 0; t < n_threads; ++t) {
    threads.push_back(
        std::thread(StressThread, std::ref(cache), t, std::ref(stop)));
  }
  shuffle_thread = std::thread(ShuffleThread, std::ref(cache), std::ref(stop));

  absl::SleepFor(absl::Milliseconds(100));
  stop = true;
  for (auto& t : threads) {
    t.join();
  }
  shuffle_thread.join();

  // Check that the total capacity is preserved after the shuffle.
  size_t capacity = 0;
  const int num_cpus = NumCPUs();
  const size_t kTotalCapacity = num_cpus * Parameters::max_per_cpu_cache_size();
  for (int cpu = 0; cpu < num_cpus; ++cpu) {
    EXPECT_EQ(cache.Allocated(cpu) + cache.Unallocated(cpu),
              cache.Capacity(cpu));
    capacity += cache.Capacity(cpu);
  }
  EXPECT_EQ(capacity, kTotalCapacity);
}

// Test that when dynamic slab is enabled, nothing goes horribly wrong and that
// arena non-resident bytes increases as expected.
TEST(CpuCacheTest, DynamicSlab) {
  if (!subtle::percpu::IsFast()) {
    return;
  }
  CpuCache cache;
  cache.Init();
  TestStaticForwarder& forwarder = cache.forwarder();

  size_t prev_reported_nonresident_bytes =
      forwarder.arena_reported_nonresident_bytes_;
  EXPECT_EQ(forwarder.arena_reported_impending_bytes_, 0);
  size_t prev_shrink_to_usage_limit_calls =
      forwarder.shrink_to_usage_limit_calls_;
  forwarder.dynamic_slab_enabled_ = true;
  forwarder.dynamic_slab_ = DynamicSlab::kNoop;

  cache.Activate();

  std::vector<std::thread> threads;
  const int n_threads = NumStressThreads();
  std::atomic<bool> stop(false);

  for (size_t t = 0; t < n_threads; ++t) {
    threads.push_back(
        std::thread(StressThread, std::ref(cache), t, std::ref(stop)));
  }

  SlabShiftBounds shift_bounds = cache.GetPerCpuSlabShiftBounds();
  int shift = shift_bounds.initial_shift;

  const auto repeat_dynamic_slab_ops = [&](DynamicSlab op, int shift_update,
                                           int end_shift) {
    const DynamicSlab ops[2] = {DynamicSlab::kNoop, op};
    int iters = end_shift > shift ? end_shift - shift : shift - end_shift;
    iters += 2;  // Test that we don't resize past end_shift.
    for (int i = 0; i < iters; ++i) {
      for (DynamicSlab dynamic_slab : ops) {
        EXPECT_EQ(shift, CpuCachePeer::GetSlabShift(cache));
        absl::SleepFor(absl::Milliseconds(100));
        forwarder.clear_vma_name_calls();
        forwarder.dynamic_slab_ = dynamic_slab;
        // If there were no misses in the current resize interval, then we may
        // not resize so we ensure non-zero misses.
        CpuCachePeer::IncrementCacheMisses(cache);
        cache.ResizeSlabIfNeeded();
        if (dynamic_slab != DynamicSlab::kNoop && shift != end_shift) {
          EXPECT_LT(prev_reported_nonresident_bytes,
                    forwarder.arena_reported_nonresident_bytes_);
          EXPECT_EQ(forwarder.shrink_to_usage_limit_calls_,
                    1 + prev_shrink_to_usage_limit_calls);
          bool found_drained = false;
          for (const auto& call : forwarder.vma_name_calls()) {
            if (absl::StartsWith(call.name, "tcmalloc_cpu_slab_drained_")) {
              found_drained = true;
              EXPECT_THAT(absl::string_view(call.name),
                          testing::AnyOf("tcmalloc_cpu_slab_drained_both",
                                         "tcmalloc_cpu_slab_drained_up",
                                         "tcmalloc_cpu_slab_drained_down",
                                         "tcmalloc_cpu_slab_drained_exact"));
            }
          }

          const size_t slab_bytes = static_cast<size_t>(NumCPUs()) << shift;
          if (slab_bytes >= 2 * kHugePageSize) {
            // We are guaranteed to span at least one whole hugepage.
            EXPECT_TRUE(found_drained);
          } else if (slab_bytes < kHugePageSize) {
            // We rounded the slab into oblivion.
            EXPECT_FALSE(found_drained);
          }

          shift += shift_update;
        } else {
          EXPECT_EQ(prev_reported_nonresident_bytes,
                    forwarder.arena_reported_nonresident_bytes_);
        }
        prev_reported_nonresident_bytes =
            forwarder.arena_reported_nonresident_bytes_;

        EXPECT_EQ(forwarder.arena_reported_impending_bytes_, 0);
        prev_shrink_to_usage_limit_calls =
            forwarder.shrink_to_usage_limit_calls_;
      }
    }
  };

  // First grow the slab to max size, then shrink it to min size.
  repeat_dynamic_slab_ops(DynamicSlab::kGrow, /*shift_update=*/1,
                          shift_bounds.max_shift);
  repeat_dynamic_slab_ops(DynamicSlab::kShrink, /*shift_update=*/-1,
                          shift_bounds.initial_shift);

  stop = true;
  for (auto& t : threads) {
    t.join();
  }
}

// In this test, we check if we can resize size classes based on the number of
// misses they encounter. First, we exhaust cache capacity by filling up
// larger size class as much as possible. Then, we try to allocate objects for
// the smaller size class. This should result in misses as we do not resize its
// capacity in the foreground when the feature is enabled. We confirm that it
// indeed encounters a capacity miss. When then resize size classes and allocate
// small size class objects again. We should be able to utilize an increased
// capacity for the size class to allocate and deallocate these objects. We also
// confirm that we do not lose the overall cpu cache capacity when we resize
// size class capacities.
TEST(CpuCacheTest, ResizeSizeClassesTest) {
  if (!subtle::percpu::IsFast()) {
    return;
  }

  CpuCache cache;
  cache.Init();
  // Reduce cache capacity so that it will see need in stealing and rebalancing.
  const size_t max_cpu_cache_size = 128 << 10;
  cache.SetCacheLimit(max_cpu_cache_size);
  cache.Activate();

  // Temporarily fake being on the given CPU.
  constexpr int kCpuId = 0;
  constexpr int kCpuId1 = 1;

  constexpr int kSmallClass = 1;
  constexpr int kLargeClass = 2;
  constexpr int kMaxCapacity = 2048;

  const size_t small_class_size = cache.forwarder().class_to_size(kSmallClass);
  const size_t large_class_size = cache.forwarder().class_to_size(kLargeClass);
  ASSERT_GT(large_class_size * kMaxCapacity, max_cpu_cache_size);

  const size_t batch_size_small =
      cache.forwarder().num_objects_to_move(kSmallClass);
  const size_t batch_size_large =
      cache.forwarder().num_objects_to_move(kLargeClass);

  size_t ops = 0;
  while (true) {
    // We allocate and deallocate additional batch_size number of objects each
    // time so that cpu cache suffers successive underflow and overflow, and it
    // can grow.
    ops += batch_size_large;
    if (ops > kMaxCapacity || cache.Allocated(kCpuId) == max_cpu_cache_size)
      break;

    AllocateThenDeallocate(cache, kCpuId, kLargeClass, ops);
  }

  EXPECT_EQ(cache.Unallocated(kCpuId), 0);
  EXPECT_EQ(cache.Allocated(kCpuId), max_cpu_cache_size);
  EXPECT_EQ(cache.TotalObjectsOfClass(kSmallClass), 0);

  size_t interval_misses = cache.GetIntervalSizeClassMisses(
      kCpuId, kSmallClass, PerClassMissType::kCapacityTotal,
      PerClassMissType::kCapacityResize);
  EXPECT_EQ(interval_misses, 0);

  AllocateThenDeallocate(cache, kCpuId, kSmallClass, batch_size_small);

  interval_misses = cache.GetIntervalSizeClassMisses(
      kCpuId, kSmallClass, PerClassMissType::kCapacityTotal,
      PerClassMissType::kCapacityResize);
  EXPECT_EQ(interval_misses, 2 * batch_size_small);

  EXPECT_EQ(cache.Unallocated(kCpuId), 0);
  EXPECT_EQ(cache.Allocated(kCpuId), max_cpu_cache_size);
  EXPECT_EQ(cache.TotalObjectsOfClass(kSmallClass), 0);

  const int num_resizes = (NumCPUs() + CpuCache::kNumCpuCachesToResize - 1) /
                          CpuCache::kNumCpuCachesToResize;
  {
    ScopedFakeCpuId fake_cpu_id_1(kCpuId1);
    for (int i = 0; i < num_resizes; ++i) {
      cache.ResizeSizeClassesClassic();
    }
  }

  // Since we just resized size classes, we started a new interval. So, miss
  // this interval should be zero.
  interval_misses = cache.GetIntervalSizeClassMisses(
      kCpuId, kSmallClass, PerClassMissType::kCapacityTotal,
      PerClassMissType::kCapacityResize);
  EXPECT_EQ(interval_misses, 0);

  // Shrinking one kLargeClass object frees large_class_size bytes, and
  // kSmallClass grows up to its max capacity.
  const size_t unallocated_bytes =
      large_class_size - cache.GetMaxCapacity(kSmallClass) * small_class_size;
  EXPECT_EQ(cache.Unallocated(kCpuId), unallocated_bytes);
  EXPECT_EQ(cache.Allocated(kCpuId), max_cpu_cache_size - unallocated_bytes);

  AllocateThenDeallocate(cache, kCpuId, kSmallClass, batch_size_small);
  interval_misses = cache.GetIntervalSizeClassMisses(
      kCpuId, kSmallClass, PerClassMissType::kCapacityTotal,
      PerClassMissType::kCapacityResize);
  EXPECT_EQ(interval_misses, 0);

  EXPECT_EQ(cache.Unallocated(kCpuId), unallocated_bytes);
  EXPECT_EQ(cache.Allocated(kCpuId), max_cpu_cache_size - unallocated_bytes);
  EXPECT_EQ(cache.TotalObjectsOfClass(kSmallClass), batch_size_small);
}

// Runs a single allocate and deallocate operation to warm up the cache. Once a
// few objects are allocated in the cold cache, we can shuffle cpu caches to
// steal that capacity from the cold cache to the hot cache.
static void ColdCacheOperations(CpuCache& cache, int cpu_id,
                                size_t size_class) {
  // Temporarily fake being on the given CPU.
  ScopedFakeCpuId fake_cpu_id(cpu_id);
  void* ptr = cache.Allocate(size_class);
  cache.Deallocate(ptr, size_class);
}

// Runs multiple allocate and deallocate operation on the cpu cache to collect
// misses. Once we collect enough misses on this cache, we can shuffle cpu
// caches to steal capacity from colder caches to the hot cache.
static void HotCacheOperations(CpuCache& cache, int cpu_id, bool drain) {
  constexpr size_t kPtrs = 4096;
  std::vector<void*> ptrs;
  ptrs.resize(kPtrs);

  // Temporarily fake being on the given CPU.
  ScopedFakeCpuId fake_cpu_id(cpu_id);

  // Allocate and deallocate objects to make sure we have enough misses on the
  // cache. This will make sure we have sufficient disparity in misses between
  // the hotter and colder cache, and that we may be able to steal bytes from
  // the colder cache.
  for (size_t size_class = 1; size_class <= 2; ++size_class) {
    for (auto& ptr : ptrs) {
      ptr = cache.Allocate(size_class);
    }
    for (void* ptr : ptrs) {
      cache.Deallocate(ptr, size_class);
    }
  }

  if (drain) {
    // We drain the cache to reset it so that we record underflows/overflows
    // the next time we allocate and deallocate objects. Without drain, the
    // cache would stay warmed up and it would take more time to drain the
    // colder cache.
    cache.Drain(cpu_id);
  }
}

class DynamicWideSlabTest : public testing::Test {};

// Test that we are complying with the threshold when we grow the slab.
// When wider slab is enabled, we check if overflow/underflow ratio is above the
// threshold for individual cpu caches.
TEST_F(DynamicWideSlabTest, DynamicSlabThreshold) {
  if (!subtle::percpu::IsFast()) {
    return;
  }

  constexpr double kDynamicSlabGrowThreshold = 0.9;
  CpuCache cache;
  cache.Init();
  TestStaticForwarder& forwarder = cache.forwarder();
  forwarder.dynamic_slab_enabled_ = true;
  forwarder.dynamic_slab_grow_threshold_ = kDynamicSlabGrowThreshold;
  SizeMap size_map;
  ASSERT_TRUE(size_map.Init(size_map.CurrentClasses().classes));
  forwarder.size_map_ = size_map;

  cache.Activate();

  constexpr int kCpuId0 = 0;
  constexpr int kCpuId1 = 1;

  // Accumulate overflows and underflows for kCpuId0.
  HotCacheOperations(cache, kCpuId0, /*drain=*/true);
  CpuCache::CpuCacheMissStats interval_misses =
      cache.GetIntervalCacheMissStats(kCpuId0, MissCount::kSlabResize);
  // Make sure that overflows/underflows ratio is greater than the threshold
  // for kCpuId0 cache.
  ASSERT_GT(interval_misses.overflows,
            interval_misses.underflows * kDynamicSlabGrowThreshold);

  // Perform allocations on kCpuId1 so that we accumulate only underflows.
  // Drain after each allocation such that we have no objects in the cache
  // for the next allocation.
  for (int i = 0; i < 1024; ++i) {
    ColdCacheOperations(cache, kCpuId1, /*size_class=*/1);
    cache.Drain(kCpuId1);
  }

  // Total overflows/underflows ratio must be less than grow threshold now.
  CpuCache::CpuCacheMissStats total_misses =
      cache.GetIntervalCacheMissStats(kCpuId0, MissCount::kSlabResize);
  total_misses +=
      cache.GetIntervalCacheMissStats(kCpuId1, MissCount::kSlabResize);
  ASSERT_LT(total_misses.overflows,
            total_misses.underflows * kDynamicSlabGrowThreshold);

  SlabShiftBounds shift_bounds = cache.GetPerCpuSlabShiftBounds();
  const int shift = shift_bounds.initial_shift;
  EXPECT_EQ(CpuCachePeer::GetSlabShift(cache), shift);
  cache.ResizeSlabIfNeeded();

  // Slab shift should stay the same as total miss ratio is lower than
  // kDynamicSlabGrowThreshold.
  EXPECT_EQ(CpuCachePeer::GetSlabShift(cache), shift);

  // Now accumulate overflows and underflows on kCpuId0 without extra
  // underflows on kCpuId1 so that the total miss ratio exceeds
  // kDynamicSlabGrowThreshold.
  HotCacheOperations(cache, kCpuId0, /*drain=*/true);
  total_misses =
      cache.GetIntervalCacheMissStats(kCpuId0, MissCount::kSlabResize);
  total_misses +=
      cache.GetIntervalCacheMissStats(kCpuId1, MissCount::kSlabResize);
  ASSERT_GT(total_misses.overflows,
            total_misses.underflows * kDynamicSlabGrowThreshold);
  cache.ResizeSlabIfNeeded();
  EXPECT_EQ(CpuCachePeer::GetSlabShift(cache), shift + 1);
}

// Test that when dynamic slab parameters change, things still work.
TEST_F(DynamicWideSlabTest, DynamicSlabParamsChange) {
  if (!subtle::percpu::IsFast()) {
    return;
  }
  int n_threads = NumStressThreads();

  SizeMap size_map;
  ASSERT_TRUE(size_map.Init(size_map.CurrentClasses().classes));
  for (bool initially_enabled : {false, true}) {
    for (DynamicSlab initial_dynamic_slab :
         {DynamicSlab::kGrow, DynamicSlab::kShrink, DynamicSlab::kNoop}) {
      CpuCache cache;
      cache.Init();
      TestStaticForwarder& forwarder = cache.forwarder();
      forwarder.dynamic_slab_enabled_ = initially_enabled;
      forwarder.dynamic_slab_ = initial_dynamic_slab;
      forwarder.size_map_ = size_map;

      cache.Activate();

      std::vector<std::thread> threads;
      std::atomic<bool> stop(false);

      for (size_t t = 0; t < n_threads; ++t) {
        threads.push_back(
            std::thread(StressThread, std::ref(cache), t, std::ref(stop)));
      }

      for (bool enabled : {false, true}) {
        for (DynamicSlab dynamic_slab :
             {DynamicSlab::kGrow, DynamicSlab::kShrink, DynamicSlab::kNoop}) {
          absl::SleepFor(absl::Milliseconds(100));
          forwarder.dynamic_slab_enabled_ = enabled;
          forwarder.dynamic_slab_ = dynamic_slab;
          cache.ResizeSlabIfNeeded();
        }
      }
      stop = true;
      for (auto& t : threads) {
        t.join();
      }
    }
  }
}

// Test that old slabs are madvised-away during max capacity resize even when
// memory is mlocked.
TEST(CpuCacheTest, MaxCapacityResizeFailedBytesMlocked) {
#if defined(ABSL_HAVE_HWADDRESS_SANITIZER)
  GTEST_SKIP() << "OOMs under HWASan";
#endif  // ABSL_HAVE_HWADDRESS_SANITIZER
  if (!subtle::percpu::IsFast()) {
    return;
  }
  int n_threads = NumStressThreads();

  int ret = mlockall(MCL_CURRENT | MCL_FUTURE);
  if (ret != 0) {
    GTEST_SKIP() << "mlockall failed, errno=" << errno;
  }

  CpuCache cache;
  cache.Init();
  TestStaticForwarder& forwarder = cache.forwarder();
  forwarder.dynamic_slab_enabled_ = true;
  cache.Activate();

  SizeMap size_map;
  ASSERT_TRUE(size_map.Init(size_map.CurrentClasses().classes));
  forwarder.size_map_ = size_map;

  std::vector<std::thread> threads;
  std::atomic<bool> stop(false);

  for (size_t t = 0; t < n_threads; ++t) {
    threads.push_back(
        std::thread(StressThread, std::ref(cache), t, std::ref(stop)));
  }

  for (int i = 0; i < 10; ++i) {
    absl::SleepFor(absl::Milliseconds(100));
    cache.ResizeSizeClassMaxCapacitiesClassic();
  }
  stop = true;
  for (auto& t : threads) {
    t.join();
  }
  int failed_bytes = cache.GetDynamicSlabFailedBytes();
  EXPECT_EQ(failed_bytes, 0);

  ret = munlockall();
  ASSERT_EQ(ret, 0);
}

// Test that old slabs are madvised-away during slab resize even when memory is
// mlocked.
TEST(CpuCacheTest, SlabResizeFailedBytesMlocked) {
#if defined(ABSL_HAVE_HWADDRESS_SANITIZER)
  GTEST_SKIP() << "OOMs under HWASan";
#endif  // ABSL_HAVE_HWADDRESS_SANITIZER
  if (!subtle::percpu::IsFast()) {
    return;
  }
  int n_threads = NumStressThreads();

  int ret = mlockall(MCL_CURRENT | MCL_FUTURE);
  if (ret != 0) {
    GTEST_SKIP() << "mlockall failed, errno=" << errno;
  }

  CpuCache cache;
  cache.Init();
  TestStaticForwarder& forwarder = cache.forwarder();
  forwarder.dynamic_slab_enabled_ = true;
  cache.Activate();

  SizeMap size_map;
  ASSERT_TRUE(size_map.Init(size_map.CurrentClasses().classes));
  forwarder.size_map_ = size_map;

  std::vector<std::thread> threads;
  std::atomic<bool> stop(false);

  for (size_t t = 0; t < n_threads; ++t) {
    threads.push_back(
        std::thread(StressThread, std::ref(cache), t, std::ref(stop)));
  }

  for (DynamicSlab dynamic_slab :
       {DynamicSlab::kGrow, DynamicSlab::kShrink, DynamicSlab::kNoop}) {
    absl::SleepFor(absl::Milliseconds(100));
    forwarder.dynamic_slab_ = dynamic_slab;
    cache.ResizeSlabIfNeeded();
  }
  stop = true;
  for (auto& t : threads) {
    t.join();
  }
  int failed_bytes = cache.GetDynamicSlabFailedBytes();
  EXPECT_EQ(failed_bytes, 0);

  ret = munlockall();
  ASSERT_EQ(ret, 0);
}

TEST(CpuCacheTest, SlabUsage) {
  // Note: we can't do ValidateSlabBytes on the test-cpu-cache because in that
  // case, the slab only uses size classes 1 and 2.
  CpuCachePeer::ValidateSlabBytes(tc_globals.cpu_cache());
}

TEST(CpuCacheTest, ColdHotCacheShuffleTest) {
  if (!subtle::percpu::IsFast()) {
    return;
  }

  CpuCache cache;
  cache.Init();
  // Reduce cache capacity so that it will see need in stealing and rebalancing.
  const size_t max_cpu_cache_size = 1 << 10;
  cache.SetCacheLimit(max_cpu_cache_size);
  cache.Activate();

  constexpr int hot_cpu_id = 0;
  constexpr int cold_cpu_id = 1;

  // Empirical tests suggest that we should be able to steal all the steal-able
  // capacity from colder cache in < 100 tries. Keeping enough buffer here to
  // make sure we steal from colder cache, while at the same time avoid timeouts
  // if something goes bad.
  constexpr int kMaxStealTries = 1000;

  // We allocate and deallocate a single highest size_class object.
  // This makes sure that we have a single large object in the cache that faster
  // cache can steal.
  const size_t size_class = 2;

  for (int num_tries = 0;
       num_tries < kMaxStealTries &&
       cache.Capacity(cold_cpu_id) >
           CpuCache::kCacheCapacityThreshold * max_cpu_cache_size;
       ++num_tries) {
    ColdCacheOperations(cache, cold_cpu_id, size_class);
    HotCacheOperations(cache, hot_cpu_id, /*drain=*/true);
    cache.ShuffleCpuCaches();

    // Check that the capacity is preserved.
    EXPECT_EQ(cache.Allocated(cold_cpu_id) + cache.Unallocated(cold_cpu_id),
              cache.Capacity(cold_cpu_id));
    EXPECT_EQ(cache.Allocated(hot_cpu_id) + cache.Unallocated(hot_cpu_id),
              cache.Capacity(hot_cpu_id));
  }

  size_t cold_cache_capacity = cache.Capacity(cold_cpu_id);
  size_t hot_cache_capacity = cache.Capacity(hot_cpu_id);

  // Check that we drained cold cache to the lower capacity limit.
  // We also keep some tolerance, up to the largest class size, below the lower
  // capacity threshold that we can drain cold cache to.
  EXPECT_LT(cold_cache_capacity, max_cpu_cache_size);
  EXPECT_GT(cold_cache_capacity,
            CpuCache::kCacheCapacityThreshold * max_cpu_cache_size -
                cache.forwarder().class_to_size(size_class));

  // Check that we have at least stolen some capacity.
  EXPECT_GT(hot_cache_capacity, max_cpu_cache_size);

  // Perform a few more shuffles to make sure that lower cache capacity limit
  // has been reached for the cold cache. A few more shuffles should not
  // change the capacity of either of the caches.
  for (int i = 0; i < 100; ++i) {
    ColdCacheOperations(cache, cold_cpu_id, size_class);
    HotCacheOperations(cache, hot_cpu_id, /*drain=*/true);
    cache.ShuffleCpuCaches();

    // Check that the capacity is preserved.
    EXPECT_EQ(cache.Allocated(cold_cpu_id) + cache.Unallocated(cold_cpu_id),
              cache.Capacity(cold_cpu_id));
    EXPECT_EQ(cache.Allocated(hot_cpu_id) + cache.Unallocated(hot_cpu_id),
              cache.Capacity(hot_cpu_id));
  }

  // Check that the capacity of cold and hot caches is same as before.
  EXPECT_EQ(cache.Capacity(cold_cpu_id), cold_cache_capacity)
      << CpuCache::kCacheCapacityThreshold * max_cpu_cache_size;
  EXPECT_EQ(cache.Capacity(hot_cpu_id), hot_cache_capacity);

  // Make sure that the total capacity is preserved.
  EXPECT_EQ(cache.Capacity(cold_cpu_id) + cache.Capacity(hot_cpu_id),
            2 * max_cpu_cache_size);
}

TEST(CpuCacheTest, ResizeCpuSizeClassesHoldsLockForAvailable) {
  if (!subtle::percpu::IsFast()) {
    return;
  }

  CpuCache cache;
  cache.Init();
  constexpr size_t kLimit = 64 << 10;
  cache.SetCacheLimit(kLimit);
  cache.Activate();

  constexpr int kCpuId = 0;
  ColdCacheOperations(cache, kCpuId, /*size_class=*/1);
  ASSERT_TRUE(cache.HasPopulated(kCpuId));
  ASSERT_GT(cache.Unallocated(kCpuId), 0);

  std::atomic<bool> stop{false};
  std::thread resizer([&]() {
    while (!stop.load(std::memory_order_relaxed)) {
      if (cache.forwarder().capacity_pi() ==
          tcmalloc_internal::CapacityControlMode::kPI) {
        std::array<float, kNumClasses> max_uncapped_desire;
        cache.ResizeSizeClassesPI(max_uncapped_desire);
      } else {
        cache.ResizeSizeClassesClassic();
      }
    }
  });

  for (int i = 0; i < 1000; ++i) {
    CpuCachePeer::CheckResizeLockInvariants(cache, kCpuId);
  }

  stop.store(true, std::memory_order_relaxed);
  resizer.join();
}

TEST(CpuCacheTest, ResizeCpuSizeClassesSkipsUnpopulatedCpu) {
  if (!subtle::percpu::IsFast()) {
    return;
  }

  CpuCache cache;
  cache.Init();
  constexpr size_t kLimit = 64;
  cache.SetCacheLimit(kLimit);
  cache.Activate();

  const int num_cpus = NumCPUs();
  const auto shift =
      subtle::percpu::ToShiftType(cache.GetPerCpuSlabShiftBounds().max_shift);
  if (subtle::percpu::GetSlabsAllocSize(shift, num_cpus) < 3 * kHugePageSize) {
    GTEST_SKIP() << "Not enough CPUs to run test";
  }

  const int target_cpu = num_cpus / 2;
  const int blocker_cpu = num_cpus - 1;

  // Position ResizeSizeClasses's round-robin cursor at target_cpu, then leave
  // blocker_cpu populated with zero used bytes so ResizeSizeClasses visits
  // blocker_cpu first and target_cpu second while TryDrainingCaches locks
  // target_cpu before blocker_cpu.
  for (int cpu : {1, target_cpu}) {
    ScopedFakeCpuId fake_cpu_id(cpu);
    void* ptr = cache.Allocate(/*size_class=*/1);
    cache.Deallocate(ptr, /*size_class=*/1);
  }
  if (cache.forwarder().capacity_pi() ==
      tcmalloc_internal::CapacityControlMode::kPI) {
    std::array<float, kNumClasses> max_uncapped_desire{0.0f};
    cache.ResizeSizeClassesPI(max_uncapped_desire);
    cache.ResizeSizeClassMaxCapacitiesPI(max_uncapped_desire,
                                         /*can_resize_slab=*/false);
  } else {
    cache.ResizeSizeClassesClassic();
  }
  cache.TryDrainingCaches();
  cache.TryDrainingCaches();

  void* blocker_ptrs[5];
  {
    ScopedFakeCpuId fake_cpu_id(blocker_cpu);
    for (void*& ptr : blocker_ptrs) {
      ptr = cache.Allocate(/*size_class=*/1);
    }
  }

  std::atomic<bool> ready{false};
  std::atomic<bool> stop{false};
  std::atomic<int> resizes_completed{0};
  std::thread resizer([&]() {
    uint64_t last_drain = cache.GetNumDrains(target_cpu);
    ready.store(true, std::memory_order_release);
    while (!stop.load(std::memory_order_relaxed)) {
      if (cache.GetNumDrains(target_cpu) > last_drain) {
        cache.ResizeSizeClassesClassic();
        last_drain = cache.GetNumDrains(target_cpu);
        resizes_completed.fetch_add(1, std::memory_order_release);
      }
    }
  });
  while (!ready.load(std::memory_order_acquire)) {
  }

  {
    ScopedFakeCpuId fake_cpu_id(target_cpu);
    for (int i = 0; i < 100; ++i) {
      void* ptr = cache.Allocate(/*size_class=*/1);
      cache.Deallocate(ptr, /*size_class=*/1);
      cache.TryDrainingCaches();
      cache.TryDrainingCaches();
      while (resizes_completed.load(std::memory_order_acquire) <= i) {
      }
      if (cache.Allocated(target_cpu) + cache.Unallocated(target_cpu) !=
          kLimit) {
        break;
      }
    }
  }

  stop.store(true, std::memory_order_relaxed);
  resizer.join();

  {
    ScopedFakeCpuId fake_blocker(blocker_cpu);
    for (void* ptr : blocker_ptrs) {
      cache.Deallocate(ptr, /*size_class=*/1);
    }
  }

  EXPECT_GT(cache.GetNumUnpopulates(target_cpu), 0);
  EXPECT_EQ(cache.Capacity(target_cpu), kLimit);
  EXPECT_EQ(cache.Allocated(target_cpu) + cache.Unallocated(target_cpu),
            kLimit);
}

TEST(CpuCacheTest, DrainCpuCache) {
  if (!subtle::percpu::IsFast()) {
    return;
  }

  CpuCache cache;
  cache.Init();
  cache.Activate();

  //  The number of underflows and overflows must be zero for all the caches.
  const int num_cpus = NumCPUs();
  for (int cpu = 0; cpu < num_cpus; ++cpu) {
    SCOPED_TRACE(absl::StrFormat("Failed CPU: %d", cpu));
    // Check that drain miss metrics are reset.
    CpuCache::CpuCacheMissStats drain_misses =
        cache.GetAndUpdateIntervalCacheMissStats(cpu, MissCount::kDrain);
    EXPECT_EQ(drain_misses.underflows, 0);
    EXPECT_EQ(drain_misses.overflows, 0);

    // None of the caches should have been drained yet.
    EXPECT_EQ(cache.GetNumDrains(cpu), 0);
    EXPECT_EQ(cache.GetNumUnpopulates(cpu), 0);

    // Check that caches are empty.
    uint64_t used_bytes = cache.UsedBytes(cpu);
    EXPECT_EQ(used_bytes, 0);
  }

  const size_t kSizeClass = 2;

  // We chose a different size class here so that we can populate different size
  // class slots and change the number of bytes used by the busy cache later in
  // our test.
  const size_t kBusySizeClass = 1;
  ASSERT_NE(kSizeClass, kBusySizeClass);

  // Perform some operations to warm up caches and make sure they are populated.
  for (int cpu = 0; cpu < num_cpus; ++cpu) {
    SCOPED_TRACE(absl::StrFormat("Failed CPU: %d", cpu));
    ColdCacheOperations(cache, cpu, kSizeClass);
    EXPECT_TRUE(cache.HasPopulated(cpu));
  }

  for (int cpu = 0; cpu < num_cpus; ++cpu) {
    SCOPED_TRACE(absl::StrFormat("Failed CPU: %d", cpu));
    CpuCache::CpuCacheMissStats misses_last_interval =
        cache.GetAndUpdateIntervalCacheMissStats(cpu, MissCount::kDrain);
    CpuCache::CpuCacheMissStats total_misses =
        cache.GetTotalCacheMissStats(cpu);

    // Misses since the last drain (i.e. since we initialized the caches)
    // should match the total miss metrics.
    EXPECT_EQ(misses_last_interval.underflows, total_misses.underflows);
    EXPECT_EQ(misses_last_interval.overflows, total_misses.overflows);

    // Caches should have non-zero used bytes.
    EXPECT_GT(cache.UsedBytes(cpu), 0);
  }

  cache.TryDrainingCaches();

  // Miss metrics since the last interval were non-zero and the change in used
  // bytes was non-zero, so none of the caches should get drained.
  for (int cpu = 0; cpu < num_cpus; ++cpu) {
    SCOPED_TRACE(absl::StrFormat("Failed CPU: %d", cpu));
    // As no cache operations were performed since the last drain
    // operation, the drain misses captured during the last interval (i.e.
    // since the last drain) should be zero.
    CpuCache::CpuCacheMissStats drain_misses =
        cache.GetAndUpdateIntervalCacheMissStats(cpu, MissCount::kDrain);
    EXPECT_EQ(drain_misses.underflows, 0);
    EXPECT_EQ(drain_misses.overflows, 0);

    // None of the caches should have been drained as the caches were
    // accessed in the previous interval.
    EXPECT_EQ(cache.GetNumDrains(cpu), 0);

    // Caches should not have been drained; used bytes should be non-zero.
    EXPECT_GT(cache.UsedBytes(cpu), 0);
  }

  absl::BitGen rnd;
  const int busy_cpu = absl::Uniform<int32_t>(rnd, 0, NumCPUs());
  const size_t prev_used = cache.UsedBytes(busy_cpu);
  ColdCacheOperations(cache, busy_cpu, kBusySizeClass);
  EXPECT_GT(cache.UsedBytes(busy_cpu), prev_used);

  // Try draining caches again.
  cache.TryDrainingCaches();

  // All caches, except the busy cpu cache against which we performed some
  // operations in the previous interval, should have been drained exactly
  // once.
  for (int cpu = 0; cpu < num_cpus; ++cpu) {
    SCOPED_TRACE(absl::StrFormat("Failed CPU: %d", cpu));
    if (cpu == busy_cpu) {
      EXPECT_GT(cache.UsedBytes(cpu), 0);
      EXPECT_EQ(cache.GetNumDrains(cpu), 0);
    } else {
      EXPECT_EQ(cache.UsedBytes(cpu), 0);
      EXPECT_EQ(cache.GetNumDrains(cpu), 1);
    }
  }

  // Try draining caches again.
  cache.TryDrainingCaches();

  // All caches, including the busy cache, should have been drained this
  // time. Note that the caches that were drained in the previous interval
  // should not be drained again and the number of drains reported for them
  // should still be one.
  for (int cpu = 0; cpu < num_cpus; ++cpu) {
    SCOPED_TRACE(absl::StrFormat("Failed CPU: %d", cpu));
    EXPECT_EQ(cache.UsedBytes(cpu), 0);
    EXPECT_EQ(cache.GetNumDrains(cpu), 1);
  }
}

TEST(CpuCacheTest, DrainCpuCacheAndUnpopulate) {
  if (!subtle::percpu::IsFast()) {
    return;
  }

  absl::BitGen rng;

    CpuCache cache;
    cache.Init();
    cache.Activate();

    const size_t size_class = absl::Uniform(rng, 1, 3);
    SCOPED_TRACE(absl::StrFormat("Chosen size class: %zu", size_class));

    const int num_cpus = NumCPUs();

    // Verify that we fill at least three hugepages; one (or more)
    // to be unpopulated, one not to be, and one account for misalignment
    // before or after.
    uint8_t per_cpu_shift = CpuCachePeer::GetSlabShift(cache);
    const auto shift = subtle::percpu::ToShiftType(per_cpu_shift);
    const size_t slabs_size =
        subtle::percpu::GetSlabsAllocSize(shift, num_cpus);
    if (slabs_size < 3 * kHugePageSize) {
      GTEST_SKIP() << "Not enough CPUs to run test";
    }

    for (int cpu = 0; cpu < num_cpus; ++cpu) {
      SCOPED_TRACE(absl::StrFormat("Failed CPU: %d", cpu));
      ColdCacheOperations(cache, cpu, size_class);
      EXPECT_TRUE(cache.HasPopulated(cpu));
      EXPECT_EQ(cache.GetNumUnpopulates(cpu), 0);
    }

    // None of the caches are stable, so nothing should be drained
    // and nothing should be unpopulated.
    cache.TryDrainingCaches();
    EXPECT_EQ(cache.GetNumDrains(), 0);
    EXPECT_EQ(cache.GetNumUnpopulates(), 0);

    // Do some work on every other CPUs. This should block all unpopulates,
    // as no hugepage will contain all-drained caches. The other ones
    // should be drained, though.
    int num_idle_cpus = 0;
    for (int cpu = 0; cpu < num_cpus; ++cpu) {
      if (cpu % 2 == 0) {
        HotCacheOperations(cache, cpu, /*drain=*/false);
      } else {
        ++num_idle_cpus;
      }
    }
    cache.TryDrainingCaches();
    EXPECT_EQ(cache.GetNumDrains(), num_idle_cpus);
    EXPECT_EQ(cache.GetNumUnpopulates(), 0);

    // Now do work on only one CPU, to record some misses on that,
    // but let the others stay idle. (We do an extra drain first,
    // or HotCacheOperations() wouldn't actually cause misses.
    // This drain gets included in GetNumDrains() below.)
    // We should have unpopulates after another round of drain,
    // but not everything.
    //
    // The “arbitrary” CPU must already be touched (so even),
    // and we'd like it to be so far in that we know that it
    // would actually get unpopulated if untouched.
    int arbitrary_cpu = (num_cpus / 2) & ~1;  // Must already be touched.
    if (arbitrary_cpu == 0 || arbitrary_cpu + 1 >= num_cpus) {
      GTEST_SKIP() << "Not enough CPUs to run test";
    }
    HotCacheOperations(cache, arbitrary_cpu, /*drain=*/false);
    cache.TryDrainingCaches();

    EXPECT_EQ(cache.GetNumDrains(arbitrary_cpu), 0);
    EXPECT_EQ(cache.GetNumDrains(), num_cpus - 1);

      // The touched CPU cannot be unpopulated, and since it shares hugepage
      // with at least one of its neighbors, at least one of those (probably
      // both) must remain, too.
      EXPECT_EQ(cache.GetNumUnpopulates(arbitrary_cpu), 0);
      EXPECT_LT(cache.GetNumUnpopulates(arbitrary_cpu - 1) +
                    cache.GetNumUnpopulates(arbitrary_cpu + 1),
                2);

      EXPECT_GT(cache.GetNumUnpopulates(), 0);
      EXPECT_LT(cache.GetNumUnpopulates(), num_cpus);
}

// Every unpopulate names the released slab region while CpuCache holds all
// resize_ locks and an AllocationGuard.  Repeated unpopulates must be recorded
// by the forwarder without allocating.
TEST(CpuCacheTest, DrainCpuCacheAndUnpopulateRepeated) {
  if (!subtle::percpu::IsFast()) {
    return;
  }

  CpuCache cache;
  cache.Init();
  cache.Activate();

  const int num_cpus = NumCPUs();
  const auto shift =
      subtle::percpu::ToShiftType(CpuCachePeer::GetSlabShift(cache));
  if (subtle::percpu::GetSlabsAllocSize(shift, num_cpus) < 3 * kHugePageSize) {
    GTEST_SKIP() << "Not enough CPUs to run test";
  }

  TestStaticForwarder& forwarder = cache.forwarder();
  forwarder.clear_vma_name_calls();

  constexpr int kIterations = 32;
  for (int i = 0; i < kIterations; ++i) {
    SCOPED_TRACE(absl::StrFormat("Iteration: %d", i));
    for (int cpu = 0; cpu < num_cpus; ++cpu) {
      ColdCacheOperations(cache, cpu, /*size_class=*/1);
    }
    // The first pass snapshots usage; the second observes it unchanged with
    // no misses, drains every CPU, and unpopulates whole hugepages.
    cache.TryDrainingCaches();
    cache.TryDrainingCaches();
    EXPECT_EQ(cache.GetNumDrains(), (i + 1) * num_cpus);
    EXPECT_GT(cache.GetNumUnpopulates(), i);
  }

  int drained_names = 0;
  for (const auto& call : forwarder.vma_name_calls()) {
    if (absl::StartsWith(call.name, "tcmalloc_cpu_slab_drained_")) {
      ++drained_names;
    }
  }
  EXPECT_GE(drained_names, kIterations);
}

// Checks the available <= capacity invariant of the unpopulate pass while
// SetCacheLimit shrinks CPUs concurrently.
TEST(CpuCacheTest, StressUnpopulateWithSetCacheLimit) {
  if (!subtle::percpu::IsFast()) {
    return;
  }

  CpuCache cache;
  cache.Init();
  // Step the limit down 4 KiB at a time, which a drained CPU covers from
  // available without draining, then jump back up.
  constexpr size_t kSteps = 16;
  constexpr size_t kStep = 4096;
  cache.SetCacheLimit(kMaxCpuCacheSize);
  cache.Activate();

  const int num_cpus = NumCPUs();
  const auto shift =
      subtle::percpu::ToShiftType(CpuCachePeer::GetSlabShift(cache));
  if (subtle::percpu::GetSlabsAllocSize(shift, num_cpus) < 3 * kHugePageSize) {
    GTEST_SKIP() << "Not enough CPUs to run test";
  }

  std::atomic<bool> stop(false);
  std::thread limiter([&]() {
    for (size_t i = 0; !stop.load(std::memory_order_acquire); ++i) {
      cache.SetCacheLimit(kMaxCpuCacheSize - (i % kSteps) * kStep);
    }
  });

  // Each round repopulates every CPU, snapshots usage, then drains and
  // unpopulates all of them while the limiter runs.
  const absl::Time deadline = absl::Now() + absl::Seconds(8);
  do {
    for (int cpu = 0; cpu < num_cpus; ++cpu) {
      ColdCacheOperations(cache, cpu, /*size_class=*/1);
    }
    cache.TryDrainingCaches();
    cache.TryDrainingCaches();
  } while (absl::Now() < deadline);

  stop.store(true, std::memory_order_release);
  limiter.join();

  EXPECT_GT(cache.GetNumUnpopulates(), 0);
  const size_t limit = cache.CacheLimit();
  for (int cpu = 0; cpu < num_cpus; ++cpu) {
    EXPECT_EQ(cache.Capacity(cpu), limit);
    EXPECT_EQ(cache.Allocated(cpu) + cache.Unallocated(cpu), limit);
  }
}

TEST(CpuCacheTest, DrainCpuCacheAndUnpopulateConcurrent) {
  if (!subtle::percpu::IsFast()) {
    return;
  }

  const std::vector<int> allowed = AllowedCpus();
  if (allowed.empty()) {
    GTEST_SKIP() << "No allowed CPUs";
  }

  constexpr size_t kSizeClass = 1;
  const int num_cpus = NumCPUs();

  CpuCache cache;
  cache.Init();
  cache.Activate();

  const size_t cpus_per_hugepage =
      kHugePageSize >> CpuCachePeer::GetSlabShift(cache);
  if (num_cpus < 3 * cpus_per_hugepage) {
    GTEST_SKIP() << "Not enough CPUs to run test";
  }

  const int cpu1 = allowed[0];
  // Prefer a real CPU on a different hugepage if allowed; otherwise fake one.
  std::optional<int> cpu2;
  for (int cpu : allowed) {
    if (cpu / cpus_per_hugepage != cpu1 / cpus_per_hugepage) {
      cpu2 = cpu;
      break;
    }
  }
  const int fake_cpu = (cpu1 / cpus_per_hugepage == 0) ? cpus_per_hugepage : 0;

  std::atomic<bool> stop(false);

  // One drains itself to trigger Grow.
  std::thread thread1([&cache, cpu1, &stop]() {
    ScopedAffinityMask mask(cpu1);
    const int my_cpu = subtle::percpu::TcmallocTest::VirtualCpuSynchronize();
    while (!stop.load(std::memory_order_relaxed)) {
      cache.Drain(my_cpu);
      void* ptr = cache.Allocate(kSizeClass);
      cache.Deallocate(ptr, kSizeClass);
    }
  });

  // The other tries draining all caches.
  std::thread thread2([&cache, cpu2, fake_cpu, &stop]() {
    std::optional<ScopedAffinityMask> mask;
    std::optional<ScopedFakeCpuId> fake_mask;
    if (cpu2.has_value()) {
      mask.emplace(*cpu2);
    } else {
      fake_mask.emplace(fake_cpu);
    }
    while (!stop.load(std::memory_order_relaxed)) {
      void* ptr = cache.Allocate(kSizeClass);
      cache.Deallocate(ptr, kSizeClass);
      cache.TryDrainingCaches();
      cache.TryDrainingCaches();
    }
  });

  absl::SleepFor(absl::Milliseconds(100));
  stop.store(true, std::memory_order_relaxed);
  thread1.join();
  thread2.join();
}

TEST(CpuCacheTest, SizeClassCapacityTest) {
  if (!subtle::percpu::IsFast()) {
    return;
  }

  CpuCache cache;
  cache.Init();
  cache.Activate();

  const int num_cpus = NumCPUs();
  constexpr size_t kSizeClass = 2;
  const size_t batch_size = cache.forwarder().num_objects_to_move(kSizeClass);

  // Perform some operations to warm up caches and make sure they are populated.
  for (int cpu = 0; cpu < num_cpus; ++cpu) {
    SCOPED_TRACE(absl::StrFormat("Failed CPU: %d", cpu));
    ColdCacheOperations(cache, cpu, kSizeClass);
    EXPECT_TRUE(cache.HasPopulated(cpu));
  }

  for (int size_class = 1; size_class < kNumClasses; ++size_class) {
    SCOPED_TRACE(absl::StrFormat("Failed size_class: %d", size_class));
    CpuCache::SizeClassCapacityStats capacity_stats =
        cache.GetSizeClassCapacityStats(size_class);
    if (size_class == kSizeClass) {
      // As all the caches are populated and each cache stores batch_size number
      // of kSizeClass objects, all the stats below should be equal to
      // batch_size.
      EXPECT_EQ(capacity_stats.min_capacity, batch_size);
      EXPECT_DOUBLE_EQ(capacity_stats.avg_capacity, batch_size);
      EXPECT_EQ(capacity_stats.max_capacity, batch_size);
    } else {
      // Capacity stats for other size classes should be zero.
      EXPECT_EQ(capacity_stats.min_capacity, 0);
      EXPECT_DOUBLE_EQ(capacity_stats.avg_capacity, 0);
      EXPECT_EQ(capacity_stats.max_capacity, 0);
    }
  }

  // Next, we drain per-cpu caches, one at a time, to drain all the kSizeClass
  // objects cached by them. As we progressively drain per-cpu caches, the
  // capacity for kSizeClass averaged over all CPUs should also drop linearly.
  // We drain all but one per-cpu caches (we drain last per-cpu cache
  // outside the loop so that we can check for max_capacity=0 separately).
  for (int cpu = 0; cpu < num_cpus - 1; ++cpu) {
    SCOPED_TRACE(absl::StrFormat("Failed CPU: %d", cpu));
    cache.Drain(cpu);

    CpuCache::SizeClassCapacityStats capacity_stats =
        cache.GetSizeClassCapacityStats(kSizeClass);
    // Draining even one per-cpu cache should set min_capacity to zero.
    EXPECT_EQ(capacity_stats.min_capacity, 0);

    // (cpu+1) number of caches have been drained. So, (num_cpus-cpu-1) number
    // of caches are currently populated, with each cache storing batch_size
    // number of kSizeClass objects.
    double expected_avg =
        static_cast<double>(batch_size * (num_cpus - cpu - 1)) / num_cpus;
    EXPECT_DOUBLE_EQ(capacity_stats.avg_capacity, expected_avg);

    // At least one per-cpu cache exists that caches batch_size number of
    // kSizeClass objects.
    EXPECT_EQ(capacity_stats.max_capacity, batch_size);
  }

  // We finally drain last per-cpu cache. All the reported capacity stats
  // should drop to zero as none of the caches hold any objects.
  cache.Drain(num_cpus - 1);
  CpuCache::SizeClassCapacityStats capacity_stats =
      cache.GetSizeClassCapacityStats(kSizeClass);
  EXPECT_EQ(capacity_stats.min_capacity, 0);
  EXPECT_DOUBLE_EQ(capacity_stats.avg_capacity, 0);
  EXPECT_EQ(capacity_stats.max_capacity, 0);
}

class CpuCacheEnvironment {
 public:
  CpuCacheEnvironment() : num_cpus_(NumCPUs()) { cache_.Init(); }

  void Activate() {
    cache_.Activate();
    ready_.store(true, std::memory_order_release);
  }

  void RandomlyPoke(absl::BitGenRef rng) {
    // We run a random operation based on our random number generated.
    const int coin = absl::Uniform(rng, 0, 21);
    const bool ready = ready_.load(std::memory_order_acquire);

    // Pick a random CPU and size class.  We will likely need one or both.
    const int cpu = absl::Uniform(rng, 0, num_cpus_);
    const int size_class = absl::Uniform(rng, 1, 3);

    if (!ready || coin < 1) {
      benchmark::DoNotOptimize(cache_.CacheLimit());
      return;
    }

    // Methods beyond this point require the CpuCache to be activated.

    switch (coin) {
      case 1: {
        // Allocate, Deallocate
        void* ptr = cache_.Allocate(size_class);
        EXPECT_NE(ptr, nullptr);
        // Touch *ptr to allow sanitizers to see an access (and a potential
        // race, if synchronization is insufficient).
        *static_cast<char*>(ptr) = 1;
        benchmark::DoNotOptimize(*static_cast<char*>(ptr));

        cache_.Deallocate(ptr, size_class);
        break;
      }
      case 2:
        benchmark::DoNotOptimize(cache_.TotalUsedBytes());
        break;
      case 3:
        benchmark::DoNotOptimize(cache_.UsedBytes(cpu));
        break;
      case 4:
        benchmark::DoNotOptimize(cache_.Allocated(cpu));
        break;
      case 5:
        benchmark::DoNotOptimize(cache_.HasPopulated(cpu));
        break;
      case 6: {
        auto metadata = cache_.MetadataMemoryUsage();
        EXPECT_GE(metadata.virtual_size, metadata.resident_size);
        EXPECT_GT(metadata.virtual_size, 0);
        break;
      }
      case 7:
        benchmark::DoNotOptimize(cache_.TotalObjectsOfClass(size_class));
        break;
      case 8:
        benchmark::DoNotOptimize(cache_.Unallocated(cpu));
        break;
      case 9:
        benchmark::DoNotOptimize(cache_.Capacity(cpu));
        break;
      case 10: {
        absl::MutexLock lock(background_mutex_);
        cache_.ShuffleCpuCaches();
        break;
      }
      case 11: {
        absl::MutexLock lock(background_mutex_);
        cache_.TryDrainingCaches();
        break;
      }
      case 12: {
        absl::MutexLock lock(background_mutex_);
        cache_.Drain(cpu);
        break;
      }
      case 13: {
        absl::MutexLock lock(background_mutex_);
        if (cache_.forwarder().capacity_pi() ==
            tcmalloc_internal::CapacityControlMode::kPI) {
          std::array<float, kNumClasses> max_uncapped_desire{0.0f};
          cache_.ResizeSizeClassesPI(max_uncapped_desire);
        } else {
          cache_.ResizeSizeClassesClassic();
        }
        break;
      }
      case 14: {
        absl::MutexLock lock(background_mutex_);
        if (cache_.forwarder().capacity_pi() ==
            tcmalloc_internal::CapacityControlMode::kPI) {
          std::array<float, kNumClasses> max_uncapped_desire{0.0f};
          cache_.ResizeSizeClassesPI(max_uncapped_desire);
          cache_.ResizeSizeClassMaxCapacitiesPI(max_uncapped_desire,
                                                /*can_resize_slab=*/false);
        } else {
          cache_.ResizeSizeClassMaxCapacitiesClassic();
        }
        break;
      }
      case 15: {
        absl::MutexLock lock(background_mutex_);
        cache_.ResizeSlabIfNeeded();
        break;
      }
      case 16:
        benchmark::DoNotOptimize(cache_.GetNumDrains(cpu));
        break;
      case 17: {
        const auto total_misses = cache_.GetTotalCacheMissStats(cpu);
        const auto drain_misses =
            cache_.GetAndUpdateIntervalCacheMissStats(cpu, MissCount::kDrain);
        const auto shuffle_misses =
            cache_.GetIntervalCacheMissStats(cpu, MissCount::kShuffle);

        benchmark::DoNotOptimize(total_misses);
        benchmark::DoNotOptimize(drain_misses);
        benchmark::DoNotOptimize(shuffle_misses);
        break;
      }
      case 18: {
        const auto stats = cache_.GetSizeClassCapacityStats(size_class);
        EXPECT_GE(stats.max_capacity, stats.avg_capacity);
        EXPECT_GE(stats.avg_capacity, stats.min_capacity);
        break;
      }
      case 19: {
        std::string out;
        out.resize(128 << 10);
        ANNOTATE_MEMORY_IS_UNINITIALIZED(out.data(), out.size());
        Printer p(out.data(), out.size());
        PbtxtRegion r(p, kTop);

        cache_.PrintInPbtxt(r);

        benchmark::DoNotOptimize(out.data());
        break;
      }
      case 20: {
        std::string out;
        out.resize(128 << 10);
        ANNOTATE_MEMORY_IS_UNINITIALIZED(out.data(), out.size());
        Printer p(out.data(), out.size());

        cache_.Print(p);

        benchmark::DoNotOptimize(out.data());
        break;
      }
      default:
        GTEST_FAIL() << "Unexpected value " << coin;
        break;
    }
  }

  CpuCache& cache() { return cache_; }

  int num_cpus() const { return num_cpus_; }

 private:
  const int num_cpus_;
  CpuCache cache_;
  // Protects operations executed on the background thread in real life.
  absl::Mutex background_mutex_;
  std::atomic<bool> ready_{false};
};

TEST(CpuCacheTest, Fuzz) {
  if (!subtle::percpu::IsFast()) {
    return;
  }

  const int kThreads = 10;
  struct ABSL_CACHELINE_ALIGNED ThreadState {
    absl::BitGen rng;
  };
  std::vector<ThreadState> thread_state(kThreads);

  CpuCacheEnvironment env;
  ThreadManager threads;
  threads.Start(10, [&](int thread_id) {
    // Ensure this thread has registered itself with the kernel to use
    // restartable sequences.
    ASSERT_TRUE(subtle::percpu::IsFast());
    env.RandomlyPoke(thread_state[thread_id].rng);
  });

  absl::SleepFor(absl::Milliseconds(100));
  env.Activate();
  absl::SleepFor(absl::Milliseconds(100));

  threads.Stop();

  // Inspect the CpuCache and validate invariants.

  // The number of caches * per-core limit should be equivalent to the bytes
  // managed by the cache.
  size_t capacity = 0;
  size_t allocated = 0;
  size_t unallocated = 0;
  for (int i = 0, n = env.num_cpus(); i < n; i++) {
    capacity += env.cache().Capacity(i);
    allocated += env.cache().Allocated(i);
    unallocated += env.cache().Unallocated(i);
  }

  EXPECT_EQ(allocated + unallocated, capacity);
  EXPECT_EQ(env.num_cpus() * env.cache().CacheLimit(), capacity);

  // Log mallocz content for manual inspection.
  std::string mallocz;
  mallocz.resize(128 << 10);
  Printer p(mallocz.data(), mallocz.size());
  env.cache().Print(p);
  std::cout << p.view();
}

TEST(CpuCacheTest, ChangingSizes) {
  if (!subtle::percpu::IsFast()) {
    return;
  }

  constexpr int kThreads = 10;
  struct ABSL_CACHELINE_ALIGNED ThreadState {
    absl::BitGen rng;
  };
  std::vector<ThreadState> thread_state(kThreads);

  CpuCacheEnvironment env;
  ThreadManager threads;
  const size_t initial_size = env.cache().CacheLimit();
  ASSERT_GT(initial_size, 0);
  bool rseq_active_for_size_changing_thread = false;
  int index = 0;
  size_t last_cache_size = initial_size;

  env.Activate();

  threads.Start(kThreads, [&](int thread_id) {
    // Ensure this thread has registered itself with the kernel to use
    // restartable sequences.
    if (thread_id > 0) {
      ASSERT_TRUE(subtle::percpu::IsFast());
      env.RandomlyPoke(thread_state[thread_id].rng);
      return;
    }

    // Alternative between having the thread register for rseq and not, to
    // ensure that we can call SetCacheLimit with either precondition.
    std::optional<ScopedUnregisterRseq> rseq;
    if (rseq_active_for_size_changing_thread) {
      ASSERT_TRUE(subtle::percpu::IsFast());
    } else {
      rseq.emplace();
    }
    rseq_active_for_size_changing_thread =
        !rseq_active_for_size_changing_thread;

    // Vary the cache size up and down.  Exclude 1. from the list so that we
    // will always expect to see a nontrivial change after the threads stop
    // work.
    constexpr double kConversions[] = {0.0, 0.25, 0.5, 0.75, 1.25, 1.5};
    size_t new_cache_size = initial_size * kConversions[index];
    index = (index + 1) % std::size(kConversions);

    env.cache().SetCacheLimit(new_cache_size);
    last_cache_size = new_cache_size;
  });

  absl::SleepFor(absl::Milliseconds(100));

  threads.Stop();

  // Inspect the CpuCache and validate invariants.

  // The number of caches * per-core limit should be equivalent to the bytes
  // managed by the cache.
  size_t capacity = 0;
  size_t allocated = 0;
  size_t unallocated = 0;
  for (int i = 0, n = env.num_cpus(); i < n; i++) {
    EXPECT_GE(CpuCachePeer::Available(env.cache(), i), 0);
    EXPECT_EQ(env.cache().Capacity(i), last_cache_size);
    EXPECT_EQ(env.cache().Allocated(i) + env.cache().Unallocated(i),
              last_cache_size);
    capacity += env.cache().Capacity(i);
    allocated += env.cache().Allocated(i);
    unallocated += env.cache().Unallocated(i);
  }

  EXPECT_EQ(allocated + unallocated, capacity);
  EXPECT_EQ(env.num_cpus() * last_cache_size, capacity);
}

TEST(CpuCacheTest, SetCacheLimitBeforeActivate) {
  if (!subtle::percpu::IsFast()) {
    return;
  }

  CpuCache cache;
  cache.Init();
  constexpr size_t kCustomLimit = 64 << 10;
  cache.SetCacheLimit(kCustomLimit);
  EXPECT_EQ(cache.CacheLimit(), kCustomLimit);

  cache.Activate();
  for (int cpu = 0, n = NumCPUs(); cpu < n; ++cpu) {
    EXPECT_EQ(cache.Capacity(cpu), kCustomLimit);
    EXPECT_EQ(cache.Unallocated(cpu), kCustomLimit);
  }
}

TEST(CpuCacheTest, SetCacheLimitDuringActivate) {
  if (!subtle::percpu::IsFast()) {
    return;
  }

  CpuCache cache;
  cache.Init();

  // SetCacheLimit may run between Activate reading the limit and publishing
  // the per-CPU capacities.
  constexpr size_t kLimits[] = {64 << 10, 128 << 10};
  std::atomic<bool> started(false), stop(false);
  std::thread setter([&]() {
    for (int i = 0; !stop.load(std::memory_order_acquire); ++i) {
      cache.SetCacheLimit(kLimits[i % 2]);
      started.store(true, std::memory_order_release);
    }
  });
  while (!started.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }
  cache.Activate();
  stop.store(true, std::memory_order_release);
  setter.join();

  const size_t limit = cache.CacheLimit();
  for (int cpu = 0, n = NumCPUs(); cpu < n; ++cpu) {
    EXPECT_EQ(cache.Capacity(cpu), limit);
    EXPECT_EQ(cache.Unallocated(cpu), limit);
  }
}

TEST(CpuCacheTest, SetCacheLimitToZeroAndBack) {
  if (!subtle::percpu::IsFast()) {
    return;
  }

  CpuCache cache;
  cache.Init();
  cache.Activate();

  // Limits that would overflow signed available bytes are ignored.
  cache.SetCacheLimit(
      static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) + 1);
  EXPECT_EQ(cache.CacheLimit(), kMaxCpuCacheSize);

  {
    ScopedFakeCpuId fake_cpu_id(0);
    void* ptr = cache.Allocate(1);
    cache.Deallocate(ptr, 1);
    EXPECT_GT(cache.Allocated(0), 0);
    EXPECT_GT(cache.UsedBytes(0), 0);
  }

  cache.SetCacheLimit(0);
  EXPECT_EQ(cache.CacheLimit(), 0);
  for (int cpu = 0, n = NumCPUs(); cpu < n; ++cpu) {
    EXPECT_EQ(cache.Capacity(cpu), 0);
    EXPECT_EQ(cache.Allocated(cpu), 0);
    EXPECT_EQ(CpuCachePeer::Available(cache, cpu), 0);
    EXPECT_EQ(cache.Unallocated(cpu), 0);
    EXPECT_EQ(cache.UsedBytes(cpu), 0);
  }

  {
    ScopedFakeCpuId fake_cpu_id(0);
    void* ptr = cache.Allocate(1);
    EXPECT_NE(ptr, nullptr);
    cache.Deallocate(ptr, 1);
    EXPECT_EQ(cache.Allocated(0), 0);
    EXPECT_EQ(cache.UsedBytes(0), 0);
  }

  cache.SetCacheLimit(kMaxCpuCacheSize);
  EXPECT_EQ(cache.CacheLimit(), kMaxCpuCacheSize);
  for (int cpu = 0, n = NumCPUs(); cpu < n; ++cpu) {
    EXPECT_EQ(cache.Capacity(cpu), kMaxCpuCacheSize);
    EXPECT_EQ(cache.Unallocated(cpu), kMaxCpuCacheSize);
  }

  {
    ScopedFakeCpuId fake_cpu_id(0);
    void* ptr = cache.Allocate(1);
    cache.Deallocate(ptr, 1);
    EXPECT_GT(cache.Allocated(0), 0);
    EXPECT_GT(cache.UsedBytes(0), 0);
  }
}

TEST(CpuCacheTest, SetCacheLimitAfterShuffle) {
  if (!subtle::percpu::IsFast() || NumCPUs() < 2) {
    return;
  }

  CpuCache cache;
  cache.Init();
  constexpr size_t kInitialLimit = 1 << 10;
  cache.SetCacheLimit(kInitialLimit);
  cache.Activate();

  constexpr int kHotCpu = 0;
  constexpr int kColdCpu = 1;
  constexpr size_t kSizeClass = 2;

  for (int i = 0; i < 100 && cache.Capacity(kColdCpu) == kInitialLimit; ++i) {
    ColdCacheOperations(cache, kColdCpu, kSizeClass);
    HotCacheOperations(cache, kHotCpu, /*drain=*/true);
    cache.ShuffleCpuCaches();
  }
  const size_t cold_capacity = cache.Capacity(kColdCpu);
  ASSERT_LT(cold_capacity, kInitialLimit);
  EXPECT_GT(cache.Capacity(kHotCpu), kInitialLimit);

  // The first limit lies between the cold CPU's capacity and the old limit, so
  // shrinking must take capacity from the hot CPU and give it to the cold CPU.
  for (size_t new_limit :
       {(cold_capacity + kInitialLimit) / 2, kInitialLimit * 2, size_t{0}}) {
    cache.SetCacheLimit(new_limit);
    EXPECT_EQ(cache.CacheLimit(), new_limit);
    for (int cpu = 0, n = NumCPUs(); cpu < n; ++cpu) {
      EXPECT_GE(CpuCachePeer::Available(cache, cpu), 0);
      EXPECT_EQ(cache.Capacity(cpu), new_limit);
      EXPECT_EQ(cache.Allocated(cpu) + CpuCachePeer::Available(cache, cpu),
                new_limit);
      EXPECT_EQ(cache.Allocated(cpu) + cache.Unallocated(cpu), new_limit);
    }
  }
}

TEST(CpuCacheTest, SetCacheLimitWithInFlightGrow) {
  if (!subtle::percpu::IsFast()) {
    return;
  }

  CpuCache cache;
  cache.Init();
  cache.Activate();

  ColdCacheOperations(cache, 0, /*size_class=*/1);
  ASSERT_GT(cache.Allocated(0), 0);

  // Simulate the interleaving between a concurrent Grow() on CPU 0 and
  // SetCacheLimit(kNewLimit) when kInFlight > kNewLimit:
  //
  //   1. Grow() subtracts kInFlight from resize_[0].available (without holding
  //      resize_[0].lock) before attempting freelist_.Grow().
  //   2. SetCacheLimit(kNewLimit) subtracts (capacity - kNewLimit) from
  //      resize_[0].available and drains CPU 0.  Stopping CPU 0 invalidates its
  //      cached slab pointer so the in-flight freelist_.Grow() will fail, and
  //      draining returns Allocated(0) to available, leaving
  //      available == kNewLimit - kInFlight < 0 while Unallocated(0) clamps to
  //      0.
  //   3. Grow() observes that freelist_.Grow() returned 0 and adds the unused
  //      kInFlight bytes back to resize_[0].available, settling available at
  //      kNewLimit.
  constexpr size_t kInFlight = 64 << 10;
  constexpr size_t kNewLimit = 32 << 10;
  ASSERT_EQ(CpuCachePeer::SubtractFromAvailable(cache, 0, kInFlight),
            kInFlight);

  cache.SetCacheLimit(kNewLimit);
  EXPECT_EQ(cache.Capacity(0), kNewLimit);
  EXPECT_EQ(cache.Allocated(0), 0);
  EXPECT_LT(CpuCachePeer::Available(cache, 0), 0);
  EXPECT_EQ(cache.Unallocated(0), 0);

  CpuCachePeer::AddToAvailable(cache, 0, kInFlight);
  EXPECT_EQ(cache.Capacity(0), kNewLimit);
  EXPECT_EQ(CpuCachePeer::Available(cache, 0), kNewLimit);
  EXPECT_EQ(cache.Unallocated(0), kNewLimit);
}

TEST(CpuCacheTest, TakeAvailableLeavesDebtInPlace) {
  if (!subtle::percpu::IsFast()) {
    return;
  }

  CpuCache cache;
  cache.Init();
  cache.Activate();

  ColdCacheOperations(cache, 0, /*size_class=*/1);
  ASSERT_GT(cache.Allocated(0), 0);

  // As in SetCacheLimitWithInFlightGrow: a Grow() holds kInFlight bytes while
  // SetCacheLimit(kNewLimit) drains CPU 0, leaving available negative.
  constexpr size_t kInFlight = 64 << 10;
  constexpr size_t kNewLimit = 32 << 10;
  ASSERT_EQ(CpuCachePeer::SubtractFromAvailable(cache, 0, kInFlight),
            kInFlight);
  cache.SetCacheLimit(kNewLimit);
  const int64_t debt = CpuCachePeer::Available(cache, 0);
  ASSERT_LT(debt, 0);

  // ResizeCpuSizeClasses takes nothing and leaves the debt for the in-flight
  // Grow() to repay.  Zeroing available instead would let that repayment land
  // on top of 0 and exceed capacity.
  EXPECT_EQ(CpuCachePeer::TakeAvailable(cache, 0), 0);
  EXPECT_EQ(CpuCachePeer::Available(cache, 0), debt);

  CpuCachePeer::AddToAvailable(cache, 0, kInFlight);
  EXPECT_EQ(CpuCachePeer::Available(cache, 0), kNewLimit);
  EXPECT_LE(CpuCachePeer::Available(cache, 0), cache.Capacity(0));

  // With no debt, every unallocated byte is taken.
  EXPECT_EQ(CpuCachePeer::TakeAvailable(cache, 0), kNewLimit);
  EXPECT_EQ(CpuCachePeer::Available(cache, 0), 0);
  CpuCachePeer::AddToAvailable(cache, 0, kNewLimit);
}

TEST(CpuCacheTest, SetCacheLimitRetriesAvailableUnderResizeLock) {
  if (!subtle::percpu::IsFast()) {
    return;
  }

  CpuCache cache;
  cache.Init();
  cache.Activate();

  ColdCacheOperations(cache, 0, /*size_class=*/1);
  const size_t allocated = cache.Allocated(0);
  ASSERT_GT(allocated, 0);
  ASSERT_EQ(cache.GetNumDrains(0), 0);

  // ResizeCpuSizeClasses temporarily exchanges available with 0 while holding
  // resize_[0].lock.  SetCacheLimit should re-check available after acquiring
  // resize_[0].lock instead of draining CPU 0 when slack covers the shrink.
  std::atomic<bool> ready(false), release(false);
  std::thread holder([&]() {
    CpuCachePeer::HoldResizeLockWithZeroAvailable(cache, 0, ready, release);
  });
  while (!ready.load(std::memory_order_acquire)) {
    std::this_thread::yield();
  }

  constexpr size_t kNewLimit = kMaxCpuCacheSize - 64;
  std::thread resizer([&]() { cache.SetCacheLimit(kNewLimit); });
  absl::SleepFor(absl::Milliseconds(10));
  release.store(true, std::memory_order_release);
  holder.join();
  resizer.join();

  EXPECT_EQ(cache.Capacity(0), kNewLimit);
  EXPECT_EQ(cache.Allocated(0), allocated);
  EXPECT_EQ(cache.Unallocated(0), kNewLimit - allocated);
  EXPECT_EQ(cache.GetNumDrains(0), 0);
}

TEST(CpuCacheTest, StressSetCacheLimit) {
  if (!subtle::percpu::IsFast()) {
    return;
  }

  CpuCache cache;
  cache.Init();
  constexpr size_t kLimits[] = {0, 512, 1 << 10, 2 << 10, 4 << 10};
  cache.SetCacheLimit(kLimits[2]);
  cache.Activate();

  if (cache.forwarder().capacity_pi() ==
      tcmalloc_internal::CapacityControlMode::kPI) {
    GTEST_SKIP() << "Cache limits are not used under the PI controller";
  }

  std::atomic<bool> stop(false);
  std::vector<std::thread> workers;
  const int n_threads = NumStressThreads();
  workers.reserve(n_threads);
  for (int t = 0; t < n_threads; ++t) {
    workers.emplace_back(StressThread, std::ref(cache), t, std::ref(stop));
  }

  std::thread background([&]() {
    while (!stop.load(std::memory_order_acquire)) {
      cache.ShuffleCpuCaches();
      cache.ResizeSizeClassesClassic();
      cache.TryDrainingCaches();
    }
  });

  size_t last_limit = kLimits[2];
  std::thread limiter([&]() {
    for (size_t i = 0; !stop.load(std::memory_order_acquire); ++i) {
      last_limit = kLimits[i % std::size(kLimits)];
      cache.SetCacheLimit(last_limit);
    }
  });

  absl::SleepFor(absl::Milliseconds(100));
  stop.store(true, std::memory_order_release);
  limiter.join();
  background.join();
  for (auto& w : workers) {
    w.join();
  }

  EXPECT_EQ(cache.CacheLimit(), last_limit);
  size_t total_capacity = 0;
  for (int cpu = 0, n = NumCPUs(); cpu < n; ++cpu) {
    EXPECT_GE(CpuCachePeer::Available(cache, cpu), 0);
    EXPECT_EQ(cache.Allocated(cpu) + cache.Unallocated(cpu),
              cache.Capacity(cpu));
    total_capacity += cache.Capacity(cpu);
  }
  EXPECT_EQ(total_capacity, NumCPUs() * last_limit);

  cache.SetCacheLimit(0);
  for (int cpu = 0, n = NumCPUs(); cpu < n; ++cpu) {
    EXPECT_EQ(cache.Capacity(cpu), 0);
    EXPECT_EQ(cache.Allocated(cpu), 0);
    EXPECT_EQ(CpuCachePeer::Available(cache, cpu), 0);
  }
}

TEST(TouchedCpus, SingleThreaded) {
  if (!subtle::percpu::IsFast()) {
    return;
  }

  CpuCache cache;
  cache.Init();
  cache.Activate();

  // Pin to a specific CPU to ensure consistent behavior with rseq.
  {
    const std::vector<int> allowed = tcmalloc_internal::AllowedCpus();
    if (allowed.empty()) {
      return;
    }
    const int kCpuId = allowed[0];
    tcmalloc_internal::ScopedAffinityMask mask(kCpuId);

    // Initially 0.
    EXPECT_EQ(cache.CountTouchedCpus(), 0);

    // Allocating should touch the cpu.
#if TCMALLOC_INTERNAL_PERCPU_USE_RSEQ
    subtle::percpu::tcmalloc_slabs = 0;
#endif
    void* ptr = cache.Allocate(1);
    const int after_allocate_vcpu = subtle::percpu::VirtualCpu::get();
    const int after_allocate = cache.CountTouchedCpus();

    cache.Deallocate(ptr, 1);
    const int after_allocate_deallocate_vcpu =
        subtle::percpu::VirtualCpu::get();
    const int after_allocate_deallocate = cache.CountTouchedCpus();

    cache.ClearTouchedCpus();
    const int after_clear1 = cache.CountTouchedCpus();

    // Deallocating should touch the cpu.
#if TCMALLOC_INTERNAL_PERCPU_USE_RSEQ
    subtle::percpu::tcmalloc_slabs = 0;
#endif
    ptr = cache.Allocate(1);
    cache.ClearTouchedCpus();
    const int after_clear2 = cache.CountTouchedCpus();

#if TCMALLOC_INTERNAL_PERCPU_USE_RSEQ
    subtle::percpu::tcmalloc_slabs = 0;
#endif
    cache.Deallocate(ptr, 1);
    const int after_deallocate = cache.CountTouchedCpus();
    cache.ClearTouchedCpus();

    EXPECT_EQ(after_allocate, 1);
    EXPECT_EQ(after_deallocate, 1);
    EXPECT_EQ(after_clear1, 0);
    EXPECT_EQ(after_clear2, 0);

    if (mask.Tampered()) {
      EXPECT_EQ(after_allocate_deallocate, 2);
    } else {
      // We may have encountered multiple vCPUs due to preemption causing the ID
      // to be recomputed, even if we didn't change physical CPU IDs.
      std::set<int> unique_vcpus;
      unique_vcpus.insert(after_allocate_vcpu);
      unique_vcpus.insert(after_allocate_deallocate_vcpu);

      EXPECT_THAT(unique_vcpus, testing::SizeIs(after_allocate_deallocate));
    }
  }
}

// Faked CPU ids: a real id can change between being read and the allocation.
TEST(TouchedCpus, MultipleCpus) {
  if (!subtle::percpu::IsFast()) {
    return;
  }

  CpuCache cache;
  cache.Init();
  cache.Activate();

  const int kCpus = std::min(NumCPUs(), 10);
  ScopedFakeCpuId fake_cpu_id(0);
  for (int cpu = 0; cpu < kCpus; ++cpu) {
    fake_cpu_id.SwitchTo(cpu);
#if TCMALLOC_INTERNAL_PERCPU_USE_RSEQ
    // A faked id switch does not invalidate the cached slab.
    subtle::percpu::tcmalloc_slabs = 0;
#endif
    void* ptr = cache.Allocate(1);
    cache.Deallocate(ptr, 1);
  }

  EXPECT_EQ(cache.CountTouchedCpus(), kCpus);
  EXPECT_EQ(cache.MaxTouchedCpu(), kCpus);
}

TEST(CpuCacheTest, TargetOverflowRefillCount) {
  auto F = TargetOverflowRefillCount;
  // Args are: capacity, batch_length, successive.
  EXPECT_EQ(F(0, 8, 0), 1);
  EXPECT_EQ(F(0, 8, 10), 1);
  EXPECT_EQ(F(1, 8, 0), 1);
  EXPECT_EQ(F(1, 8, 1), 1);
  EXPECT_EQ(F(1, 8, 2), 1);
  EXPECT_EQ(F(1, 8, 3), 2);
  EXPECT_EQ(F(1, 8, 4), 2);
  EXPECT_EQ(F(2, 8, 0), 2);
  EXPECT_EQ(F(3, 8, 0), 3);
  EXPECT_EQ(F(4, 8, 0), 3);
  EXPECT_EQ(F(5, 8, 0), 4);
  EXPECT_EQ(F(6, 8, 0), 4);
  EXPECT_EQ(F(7, 8, 0), 5);
  EXPECT_EQ(F(8, 8, 0), 5);
  EXPECT_EQ(F(9, 8, 0), 6);
  EXPECT_EQ(F(100, 8, 0), 8);
  EXPECT_EQ(F(23, 8, 1), 13);
  EXPECT_EQ(F(24, 8, 1), 13);
  EXPECT_EQ(F(100, 8, 1), 16);
  EXPECT_EQ(F(24, 8, 2), 13);
  EXPECT_EQ(F(32, 8, 2), 17);
  EXPECT_EQ(F(40, 8, 2), 21);
  EXPECT_EQ(F(100, 8, 2), 32);
  EXPECT_EQ(F(48, 8, 3), 25);
  EXPECT_EQ(F(56, 8, 3), 29);
  EXPECT_EQ(F(100, 8, 3), 51);
}

TEST(CpuCacheTest, NamedVma) {
  if (!subtle::percpu::IsFast()) {
    return;
  }
  CpuCache cache;
  cache.Init();
  cache.Activate();

  const auto shift =
      subtle::percpu::ToShiftType(CpuCachePeer::GetSlabShift(cache));
  if (subtle::percpu::GetSlabsAllocSize(shift, NumCPUs()) < 2 * kHugePageSize) {
    GTEST_SKIP() << "Not enough CPUs to run test";
  }

  TestStaticForwarder& forwarder = cache.forwarder();
  auto calls = forwarder.vma_name_calls();
  EXPECT_FALSE(calls.empty());

  bool found_active = false;
  for (const auto& call : calls) {
    if (absl::StartsWith(call.name, "tcmalloc_cpu_slab_")) {
      found_active = true;
      EXPECT_THAT(
          absl::string_view(call.name),
          testing::AnyOf("tcmalloc_cpu_slab_both", "tcmalloc_cpu_slab_up",
                         "tcmalloc_cpu_slab_down", "tcmalloc_cpu_slab_exact"));
    }
  }
  EXPECT_TRUE(found_active);
}

TEST(CpuCacheTest, PartitionShift) {
  CpuCache cache;
  TestStaticForwarder& forwarder = cache.forwarder();

  forwarder.active_partitions_ = 1;
  EXPECT_EQ(CpuCachePeer::PartitionShift(cache), 0);

  forwarder.active_partitions_ = 2;
  EXPECT_EQ(CpuCachePeer::PartitionShift(cache), 1);

  forwarder.active_partitions_ = 3;
  EXPECT_EQ(CpuCachePeer::PartitionShift(cache), 2);

  forwarder.active_partitions_ = 4;
  EXPECT_EQ(CpuCachePeer::PartitionShift(cache), 2);
}

void ExerciseStatsReporting(CpuCache& cache, int num_cpus) {
  std::string out(128 << 10, '\0');
  {
    Printer p(out.data(), out.size());
    cache.Print(p);
    EXPECT_GT(p.SpaceRequired(), 0);
  }
  {
    Printer p(out.data(), out.size());
    PbtxtRegion r(p, kTop);
    cache.PrintInPbtxt(r);
    EXPECT_GT(p.SpaceRequired(), 0);
  }
  for (int cpu = 0; cpu < num_cpus; ++cpu) {
    benchmark::DoNotOptimize(cache.GetTotalCacheMissStats(cpu));
    benchmark::DoNotOptimize(cache.GetIntervalSizeClassMisses(
        cpu, /*size_class=*/1, PerClassMissType::kCapacityTotal,
        PerClassMissType::kCapacityResize));
    benchmark::DoNotOptimize(cache.GetIntervalSizeClassMisses(
        cpu, /*size_class=*/1, PerClassMissType::kMaxCapacityTotal,
        PerClassMissType::kMaxCapacityResize));
  }
  for (size_t sc = 1; sc < kNumClasses; ++sc) {
    const auto stats = cache.GetSizeClassCapacityStats(sc);
    EXPECT_GE(stats.max_capacity, stats.avg_capacity);
    EXPECT_GE(stats.avg_capacity, stats.min_capacity);
  }
}

void ExerciseMaintenanceOps(CpuCache& cache, CapacityControlMode mode) {
  cache.TryDrainingCaches();
  if (mode == CapacityControlMode::kPI) {
    std::array<float, kNumClasses> max_uncapped_desire{};
    cache.ResizeSizeClassesPI(max_uncapped_desire);
    cache.ResizeSizeClassMaxCapacitiesPI(max_uncapped_desire,
                                         /*can_resize_slab=*/false);
  } else {
    cache.ShuffleCpuCaches();
    cache.ResizeSizeClassesClassic();
    cache.ResizeSizeClassMaxCapacitiesClassic();
    cache.ResizeSlabIfNeeded();
  }
}

TEST(CpuCacheTest, LazyPerCpuResizeDataLifecycle) {
  if (!subtle::percpu::IsFast()) {
    return;
  }

  const int num_cpus = NumCPUs();
  for (CapacityControlMode mode :
       {CapacityControlMode::kClassic, CapacityControlMode::kPI}) {
    SCOPED_TRACE(mode == CapacityControlMode::kPI ? "PI" : "Classic");
    CpuCache cache;
    cache.Init();
    cache.forwarder().capacity_pi_ = mode;
    cache.Activate();

    // No PerCpuResizeData is allocated until a CPU is populated.
    for (int cpu = 0; cpu < num_cpus; ++cpu) {
      EXPECT_FALSE(cache.HasPopulated(cpu));
      EXPECT_FALSE(CpuCachePeer::HasResizeData(cache, cpu));
    }

    // All maintenance, limit, and reporting paths must tolerate 0 populated
    // CPUs without allocating PerCpuResizeData.
    if (mode == CapacityControlMode::kClassic) {
      cache.SetCacheLimit(kMaxCpuCacheSize / 2);
      cache.SetCacheLimit(kMaxCpuCacheSize);
    }
    ExerciseMaintenanceOps(cache, mode);
    ExerciseStatsReporting(cache, num_cpus);
    for (int cpu = 0; cpu < num_cpus; ++cpu) {
      EXPECT_FALSE(CpuCachePeer::HasResizeData(cache, cpu));
    }

    // Populate only CPU 0 and induce both underflows and overflows.
    constexpr int kPopulatedCpu = 0;
    constexpr size_t kSizeClass = 1;
    const size_t batch = cache.forwarder().num_objects_to_move(kSizeClass);
    {
      ScopedFakeCpuId fake_cpu_id(kPopulatedCpu);
      std::vector<void*> ptrs;
      ptrs.reserve(batch * 4);
      for (size_t i = 0; i < batch * 4; ++i) {
        void* p = cache.Allocate(kSizeClass);
        ASSERT_NE(p, nullptr);
        ptrs.push_back(p);
      }
      for (void* p : ptrs) {
        cache.Deallocate(p, kSizeClass);
      }
    }

    EXPECT_TRUE(cache.HasPopulated(kPopulatedCpu));
    EXPECT_TRUE(CpuCachePeer::HasResizeData(cache, kPopulatedCpu));
    for (int cpu = 1; cpu < num_cpus; ++cpu) {
      EXPECT_FALSE(cache.HasPopulated(cpu));
      EXPECT_FALSE(CpuCachePeer::HasResizeData(cache, cpu));
    }

    const auto misses_before_reclaim =
        cache.GetTotalCacheMissStats(kPopulatedCpu);
    EXPECT_GT(misses_before_reclaim.underflows, 0);
    EXPECT_GT(misses_before_reclaim.overflows, 0);

    // Exercise maintenance and reporting with a subset of CPUs populated.
    ExerciseMaintenanceOps(cache, mode);
    ExerciseStatsReporting(cache, num_cpus);
    for (int cpu = 1; cpu < num_cpus; ++cpu) {
      EXPECT_FALSE(CpuCachePeer::HasResizeData(cache, cpu));
    }

    // Unpopulate CPU 0 and verify cumulative miss stats survive unpopulate.
    CpuCachePeer::Reclaim(cache, kPopulatedCpu);
    EXPECT_FALSE(cache.HasPopulated(kPopulatedCpu));
    EXPECT_GE(cache.GetNumDrains(kPopulatedCpu), 1);
    EXPECT_GE(cache.GetNumUnpopulates(kPopulatedCpu), 1);
    const auto misses_after_reclaim =
        cache.GetTotalCacheMissStats(kPopulatedCpu);
    EXPECT_EQ(misses_after_reclaim.underflows,
              misses_before_reclaim.underflows);
    EXPECT_EQ(misses_after_reclaim.overflows, misses_before_reclaim.overflows);

    // Repopulate CPU 0 and verify continued operation and reporting.
    {
      ScopedFakeCpuId fake_cpu_id(kPopulatedCpu);
      void* p = cache.Allocate(kSizeClass);
      ASSERT_NE(p, nullptr);
      cache.Deallocate(p, kSizeClass);
    }
    EXPECT_TRUE(cache.HasPopulated(kPopulatedCpu));
    EXPECT_TRUE(CpuCachePeer::HasResizeData(cache, kPopulatedCpu));
    EXPECT_GT(cache.GetTotalCacheMissStats(kPopulatedCpu).underflows,
              misses_after_reclaim.underflows);
    ExerciseStatsReporting(cache, num_cpus);
  }
}

TEST(CpuCacheTest, StressLazyResizeDataPopulateUnpopulate) {
  if (!subtle::percpu::IsFast()) {
    return;
  }

  const int num_cpus = NumCPUs();
  for (CapacityControlMode mode :
       {CapacityControlMode::kClassic, CapacityControlMode::kPI}) {
    SCOPED_TRACE(mode == CapacityControlMode::kPI ? "PI" : "Classic");
    CpuCache cache;
    cache.Init();
    cache.forwarder().capacity_pi_ = mode;
    cache.Activate();

    std::atomic<bool> stop(false);
    const int n_threads = NumStressThreads();
    std::vector<std::thread> workers;
    workers.reserve(n_threads);
    for (int t = 0; t < n_threads; ++t) {
      workers.emplace_back(StressThread, std::ref(cache), t, std::ref(stop));
    }

    std::thread background([&]() {
      while (!stop.load(std::memory_order_acquire)) {
        ExerciseMaintenanceOps(cache, mode);
        cache.TryDrainingCaches();
        CpuCachePeer::ReleaseDrainedSlabMetadata(cache);
        if (mode == CapacityControlMode::kClassic) {
          cache.SetCacheLimit(kMaxCpuCacheSize / 2);
          cache.SetCacheLimit(kMaxCpuCacheSize);
        }
      }
    });

    std::thread stats_reader([&]() {
      while (!stop.load(std::memory_order_acquire)) {
        ExerciseStatsReporting(cache, num_cpus);
      }
    });

    absl::SleepFor(absl::Milliseconds(150));
    stop.store(true, std::memory_order_release);
    stats_reader.join();
    background.join();
    for (auto& w : workers) {
      w.join();
    }
  }
}

}  // namespace
}  // namespace tcmalloc_internal
}  // namespace tcmalloc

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

#ifndef TCMALLOC_MOCK_TRANSFER_CACHE_H_
#define TCMALLOC_MOCK_TRANSFER_CACHE_H_

#include <stddef.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <new>
#include <random>
#include <vector>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/container/flat_hash_map.h"
#include "absl/random/distributions.h"
#include "absl/random/random.h"
#include "absl/types/span.h"
#include "tcmalloc/arena.h"
#include "tcmalloc/common.h"
#include "tcmalloc/internal/logging.h"
#include "tcmalloc/internal/scoped_allow_allocation.h"
#include "tcmalloc/mock_central_freelist.h"
#include "tcmalloc/transfer_cache.h"
#include "tcmalloc/transfer_cache_internals.h"

namespace tcmalloc {
namespace tcmalloc_internal {

inline constexpr size_t kClassSize = 8;
inline constexpr size_t kNumToMove = 32;
inline constexpr int kSizeClass = 1;

// TransferCache forwarder with basic stubs for everything.
//
// Useful for benchmarks where you want to unrelated expensive operations.
class FakeTransferCacheForwarder {
 public:
  [[nodiscard]] constexpr static size_t class_to_size(int size_class) {
    return kClassSize;
  }
  [[nodiscard]] constexpr static size_t num_objects_to_move(int size_class) {
    // TODO(b/170732338): test with multiple different num_objects_to_move
    return kNumToMove;
  }
  [[nodiscard]] void* Alloc(ArenaAlloc tag, size_t size,
                            std::align_val_t alignment) {
    TC_CHECK(tag == ArenaAlloc::kTransferCache);
    // Test double backs metadata via operator new instead of Arena::Alloc.
    ScopedAllocationAllow allow;
    memory_.push_back(std::make_unique<AlignedPtr>(
        ::operator new(size, alignment), alignment));
    return memory_.back()->ptr;
  }

 private:
  struct AlignedPtr {
    AlignedPtr(void* ptr, std::align_val_t alignment)
        : ptr(ptr), alignment(alignment) {}
    ~AlignedPtr() { ::operator delete(ptr, alignment); }
    void* ptr;
    std::align_val_t alignment;
  };
  std::vector<std::unique_ptr<AlignedPtr>> memory_;
};

// A transfer cache forwarder which wraps malloc.
//
// TODO(b/175334169): Remove this once the locks are no longer used.
class ArenaBasedFakeTransferCacheForwarder {
 public:
  ArenaBasedFakeTransferCacheForwarder() = default;
  [[nodiscard]] constexpr static size_t class_to_size(int size_class) {
    // Chosen >= min size for the sharded transfer cache to kick in.
    if (size_class == kSizeClass) return 4096;
    return 0;
  }
  [[nodiscard]] constexpr static size_t num_objects_to_move(int size_class) {
    if (size_class == kSizeClass) return kNumToMove;
    return 0;
  }
  [[nodiscard]] void* Alloc(ArenaAlloc tag, size_t size,
                            std::align_val_t alignment) {
    TC_CHECK(tag == ArenaAlloc::kTransferCache);
    {
      // Bounce pageheap_lock to verify we can take it.
      //
      // TODO(b/175334169): Remove this.
      PageHeapSpinLockHolder l;
    }
    used_.fetch_add(size, std::memory_order_relaxed);
    // Test double backs metadata via operator new instead of Arena::Alloc.
    ScopedAllocationAllow allow;
    return ::operator new(size, alignment);
  }
  [[nodiscard]] static size_t used() {
    return used_.load(std::memory_order_relaxed);
  }

 private:
  static std::atomic<size_t> used_;
};

// A forwarder that may provide different configurations of sharded transfer
// cache.
class FakeShardedTransferCacheForwarder
    : public ArenaBasedFakeTransferCacheForwarder {
 public:
  [[nodiscard]] static bool UseGenericShardedCache() {
    return enable_generic_cache_;
  }
  static void SetGenericShardedCache(bool value) {
    enable_generic_cache_ = value;
  }
  [[nodiscard]] static bool UseShardedCacheForLargeClassesOnly() {
    return enable_cache_for_large_classes_only_;
  }
  static void SetShardedCacheForLargeClassesOnly(bool value) {
    enable_cache_for_large_classes_only_ = value;
  }

 private:
  static bool enable_generic_cache_;
  static bool enable_cache_for_large_classes_only_;
};

// Wires up a largely functional TransferCache + TransferCacheManager +
// MockCentralFreeList.
//
// By default, it fills allocations and responds sensibly.  Because it backs
// onto malloc/free, it will detect leaks and memory misuse when run in asan or
// tsan.
//
// Exposes the underlying mocks to allow for more whitebox tests.
//
// Drains the cache and verifies that no data was lost in the destructor.
template <typename TransferCacheT>
class FakeTransferCacheEnvironment {
 public:
  using TransferCache = TransferCacheT;
  using Forwarder = typename TransferCache::Forwarder;
  using FreeList = typename TransferCache::FreeList;

  static constexpr int kMaxObjectsToMove =
      ::tcmalloc::tcmalloc_internal::kMaxObjectsToMove;
  static constexpr int kBatchSize = Forwarder::num_objects_to_move(1);

  FakeTransferCacheEnvironment() : cache_(1) { Init(); }

  ~FakeTransferCacheEnvironment() { Drain(); }

  bool Shrink() { return cache_.ShrinkCache(kSizeClass); }
  bool Grow() { return cache_.IncreaseCacheCapacity(kSizeClass); }

  void Insert(int n, int batch = kBatchSize) {
    void* bufs[kMaxObjectsToMove];
    while (n > 0) {
      int b = std::min({n, batch, static_cast<int>(kMaxObjectsToMove)});
      central_freelist().AllocateBatch(absl::MakeSpan(bufs, b));
      cache_.InsertRange(kSizeClass, absl::MakeSpan(bufs, b));
      n -= b;
    }
  }

  void Remove(int n, int batch = kBatchSize) {
    void* bufs[kMaxObjectsToMove];
    while (n > 0) {
      int b = std::min({n, batch, static_cast<int>(kMaxObjectsToMove)});
      int removed = cache_.RemoveRange(kSizeClass, absl::MakeSpan(bufs, b));
      // Ensure we make progress.
      TC_ASSERT_GT(removed, 0);
      TC_ASSERT_LE(removed, b);
      central_freelist().FreeBatch({bufs, static_cast<size_t>(removed)});
      n -= removed;
    }
  }

  void TryPlunder() { cache_.TryPlunder(kSizeClass); }

  void Drain() { Remove(cache_.tc_length()); }

  void RandomlyPoke() {
    absl::BitGen gen;
    // We want a probabilistic steady state size:
    // - grow/shrink balance on average
    // - insert/remove balance on average
    double choice = absl::Uniform(gen, 0.0, 1.0);
    if (choice < 0.1) {
      Shrink();
    } else if (choice < 0.2) {
      Grow();
    } else if (choice < 0.3) {
      (void)cache_.HasSpareCapacity(kSizeClass);
    } else if (choice < 0.4) {
      Insert(absl::Uniform(gen, 1, kBatchSize));
    } else if (choice < 0.5) {
      Remove(absl::Uniform(gen, 1, kBatchSize));
    } else if (choice < 0.7) {
      Insert(kBatchSize);
    } else if (choice < 0.9) {
      Remove(kBatchSize);
    } else {
      TryPlunder();
    }
  }

  [[nodiscard]] TransferCache& transfer_cache() { return cache_; }

  [[nodiscard]] FreeList& central_freelist() { return cache_.freelist(); }

 private:
  void Init() {};

  TransferCache cache_;
};

// A fake transfer cache manager class which supports two size classes instead
// of just the one. To make this work, we have to store the transfer caches
// inside the cache manager, like in production code.
class ThreeSizeClassForwarder : public FakeTransferCacheForwarder {
 public:
  // This is 3 instead of 2 because we hard code size_class == 0 to be invalid
  // in many places. We only use size_class 1 and 2 here.
  static constexpr size_t kClassSize1 = 8;
  static constexpr size_t kClassSize2 = 16 << 10;
  static constexpr size_t kClassSize3 = 8;
  static constexpr size_t kNumToMove1 = 32;
  static constexpr size_t kNumToMove2 = 2;
  static constexpr size_t kNumToMove3 = 2;
  static constexpr size_t kColdSizeClass = kColdClassesStart + 1;

  [[nodiscard]] constexpr static size_t class_to_size(int size_class) {
    switch (size_class) {
      case 1:
        return kClassSize1;
      case 2:
        return kClassSize2;
      case kColdSizeClass:
        return kClassSize3;
      default:
        return 0;
    }
  }
  [[nodiscard]] constexpr static size_t num_objects_to_move(int size_class) {
    switch (size_class) {
      case 1:
        return kNumToMove1;
      case 2:
        return kNumToMove2;
      case kColdSizeClass:
        return kNumToMove3;
      default:
        return 0;
    }
  }
};

template <typename FreeListT,
          template <typename FreeList, typename Forwarder> class TransferCacheT>
class ThreeSizeClassManager {
 public:
  using FreeList = FreeListT;
  using Forwarder = ThreeSizeClassForwarder;
  using TransferCache = TransferCacheT<FreeList, Forwarder>;

  static constexpr size_t kColdSizeClass = Forwarder::kColdSizeClass;

  ThreeSizeClassManager() {
    for (int i = 0; i < 3; ++i) {
      caches_[i] = std::make_unique<TransferCache>(i);
    }
    caches_[kColdSizeClass] = std::make_unique<TransferCache>(kColdSizeClass);
  }

  [[nodiscard]] constexpr static size_t class_to_size(int size_class) {
    return Forwarder::class_to_size(size_class);
  }
  [[nodiscard]] constexpr static size_t num_objects_to_move(int size_class) {
    return Forwarder::num_objects_to_move(size_class);
  }

  void InsertRange(int size_class, absl::Span<void*> batch) {
    TC_ASSERT(caches_.contains(size_class));
    caches_[size_class]->InsertRange(size_class, batch);
  }

  [[nodiscard]] int RemoveRange(int size_class, absl::Span<void*> batch) {
    TC_ASSERT(caches_.contains(size_class));
    return caches_[size_class]->RemoveRange(size_class, batch);
  }

  [[nodiscard]] size_t tc_length(int size_class) {
    return caches_[size_class]->tc_length();
  }
  [[nodiscard]] TransferCacheStats GetStats(int size_class) {
    TC_ASSERT(caches_.contains(size_class));
    return caches_[size_class]->GetStats();
  }

  absl::flat_hash_map<size_t, std::unique_ptr<TransferCache>> caches_;
};

class FakeCpuLayout {
 public:
  static constexpr int kNumCpus = 6;
  static constexpr int kCpusPerShard = 2;

  void Init(int shards) {
    TC_ASSERT_GT(shards, 0);
    TC_ASSERT_LE(shards * kCpusPerShard, kNumCpus);
    num_shards_ = shards;
  }

  void SetCurrentCpu(int cpu) {
    TC_ASSERT_GE(cpu, 0);
    TC_ASSERT_LT(cpu, kNumCpus);
    current_cpu_ = cpu;
  }

  [[nodiscard]] unsigned NumShards() { return num_shards_; }
  [[nodiscard]] int CurrentCpu() { return current_cpu_; }
  [[nodiscard]] unsigned CpuShard(int cpu) {
    return std::min(cpu / kCpusPerShard, num_shards_ - 1);
  }

 private:
  int current_cpu_ = 0;
  int num_shards_ = 0;
};

// Wires up a largely functional TransferCache + TransferCacheManager +
// CentralFreeList.
//
// Unlike FakeTransferCacheEnvironment, this may be used to perform allocations
// and deallocations out of transfer cache for multiple size classes. It can
// also be wired with the real transfer cache manager and be used to test
// implementations in a real transfer cache, unlike TwoSizeClassEnv.
template <typename ManagerT>
class MultiSizeClassTransferCacheEnvironment {
 public:
  static constexpr int kSizeClasses = 4;
  using Manager = ManagerT;
  MultiSizeClassTransferCacheEnvironment() { manager_.Init(); }

  ~MultiSizeClassTransferCacheEnvironment() { Drain(); }

  void Insert(int size_class, int n) {
    const size_t batch_size =
        manager_.forwarder().num_objects_to_move(size_class);
    std::vector<void*> bufs;
    while (n > 0) {
      int b = std::min<int>(n, batch_size);
      bufs.resize(b);
      int removed =
          central_freelist(size_class).RemoveRange(absl::MakeSpan(bufs));
      ASSERT_GT(removed, 0);
      ASSERT_LE(removed, b);
      manager_.InsertRange(size_class, absl::MakeSpan(bufs));
      n -= b;
    }
  }

  void Remove(int size_class, int n) {
    const size_t batch_size =
        manager_.forwarder().num_objects_to_move(size_class);
    std::vector<void*> bufs;
    while (n > 0) {
      const int b = std::min<int>(n, batch_size);
      bufs.resize(b);
      const int removed =
          manager_.RemoveRange(size_class, absl::MakeSpan(bufs));
      // Ensure we make progress.
      ASSERT_GT(removed, 0);
      ASSERT_LE(removed, b);
      central_freelist(size_class)
          .InsertRange({&bufs[0], static_cast<size_t>(removed)});
      n -= removed;
    }
  }

  void Drain() {
    for (int i = 0; i < kNumClasses; ++i) {
      Remove(i, manager_.tc_length(i));
    }
  }

  void RandomlyPoke() {
    absl::BitGen gen;
    // Insert or remove from the transfer cache with equal probability.
    const double choice = absl::Uniform(gen, 0.0, 1.0);
    const size_t size_class = absl::Uniform<size_t>(gen, 1, kSizeClasses);
    const size_t batch_size =
        manager_.forwarder().num_objects_to_move(size_class);
    if (choice < 0.5) {
      Insert(size_class, batch_size);
    } else {
      Remove(size_class, batch_size);
    }
  }

  [[nodiscard]] Manager& transfer_cache_manager() { return manager_; }

  [[nodiscard]] auto& central_freelist(int size_class) {
    return manager_.central_freelist(size_class);
  }

 private:
  Manager manager_;
};

class FakeShardedTransferCacheEnvironment {
 public:
  using Forwarder = FakeShardedTransferCacheForwarder;
  using ShardedManager =
      ShardedTransferCacheManagerBase<Forwarder, FakeCpuLayout,
                                      MinimalFakeCentralFreeList>;

  explicit FakeShardedTransferCacheEnvironment(int num_shards,
                                               bool use_generic_cache)
      : sharded_manager_(&cpu_layout_) {
    Forwarder::SetGenericShardedCache(use_generic_cache);
    Forwarder::SetShardedCacheForLargeClassesOnly(!use_generic_cache);

    cpu_layout_.Init(num_shards);
    sharded_manager_.Init();
  }

  ~FakeShardedTransferCacheEnvironment() {
    Drain();
    Forwarder::SetGenericShardedCache(false);
    Forwarder::SetShardedCacheForLargeClassesOnly(false);
  }

  void Remove(int cpu, int n) {
    cpu_layout_.SetCurrentCpu(cpu);
    for (int i = 0; i < n; ++i) {
      void* ptr = sharded_manager_.Pop(kSizeClass);
      // Ensure we make progress.
      ASSERT_NE(ptr, nullptr);
      central_freelist().FreeBatch({&ptr, 1});
    }
  }

  void Drain() {
    for (int cpu = 0; cpu < FakeCpuLayout::kNumCpus; ++cpu) {
      Remove(cpu, sharded_manager_.tc_length(cpu, kSizeClass));
    }
  }

  [[nodiscard]] ShardedManager& sharded_manager() { return sharded_manager_; }
  [[nodiscard]] MinimalFakeCentralFreeList& central_freelist() {
    return freelist_;
  }
  void SetCurrentCpu(int cpu) { cpu_layout_.SetCurrentCpu(cpu); }
  [[nodiscard]] size_t MetadataAllocated() const { return Forwarder::used(); }

 private:
  MinimalFakeCentralFreeList freelist_;
  FakeCpuLayout cpu_layout_;
  ShardedManager sharded_manager_;
};

}  // namespace tcmalloc_internal
}  // namespace tcmalloc

#endif  // TCMALLOC_MOCK_TRANSFER_CACHE_H_

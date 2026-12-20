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

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "absl/base/attributes.h"
#include "absl/base/const_init.h"
#include "absl/flags/flag.h"
#include "absl/random/random.h"
#include "absl/synchronization/mutex.h"
#include "benchmark/benchmark.h"
#include "tcmalloc/common.h"
#include "tcmalloc/huge_page_aware_allocator.h"
#include "tcmalloc/huge_page_options.h"
#include "tcmalloc/huge_pages.h"
#include "tcmalloc/huge_region.h"
#include "tcmalloc/internal/allocation_guard.h"
#include "tcmalloc/internal/config.h"
#include "tcmalloc/internal/logging.h"
#include "tcmalloc/internal/memory_tag.h"
#include "tcmalloc/internal/numa.h"
#include "tcmalloc/internal/page_size.h"
#include "tcmalloc/internal/sysinfo.h"
#include "tcmalloc/internal/system_allocator.h"
#include "tcmalloc/page_allocator_interface.h"
#include "tcmalloc/pages.h"
#include "tcmalloc/span.h"
#include "tcmalloc/static_vars.h"  // IWYU pragma: keep
#include "tcmalloc/stats.h"

ABSL_FLAG(uint64_t, growth_bytes, 1024 * 1024 * 1024,
          "total size of growth for grow/shrink benchmark");

ABSL_FLAG(double, shrink_factor, 25,
          "ratio of peak to valley in growth benchmark");

GOOGLE_MALLOC_SECTION_BEGIN
namespace tcmalloc {
namespace tcmalloc_internal {
namespace {

using AllocationState = PageAllocatorInterface::AllocationState;

int64_t pagesize = GetPageSize();

void Touch(PageId p) {
  // a tcmalloc-page may contain more than an actual kernel page
  volatile char* base = reinterpret_cast<char*>(p.start_addr());
  static size_t kActualPages = std::max<size_t>(kPageSize / pagesize, 1);
  for (int i = 0; i < kActualPages; ++i) {
    base[i * pagesize] = 1;
  }
}

void Touch(AllocationState s) {
  for (PageId p = s.r.p; p < s.r.p + s.r.n; ++p) {
    Touch(p);
  }
}

class BenchmarkAllocator {
 public:
  alignas(HugePageAwareAllocator) char buf_[sizeof(HugePageAwareAllocator)];
  HugePageAwareAllocator* alloc_;
  AllocationState prime_;
  static constexpr size_t kObjectsPerSpan = 1;
  BenchmarkAllocator() = default;
  ~BenchmarkAllocator() = default;

  void Reset() {
    alloc_ = new (buf_) HugePageAwareAllocator(
        huge_page_allocator_internal::HugePageAwareAllocatorOptions{
            MemoryTag::kNormal});
    prime_ = New(Length(1));
  }

  void Done() { Delete(prime_); }

  AllocationState New(Length n) {
    return alloc_->New(n, {kObjectsPerSpan, AccessDensityPrediction::kSparse});
  }

  void Delete(AllocationState s) {
    PageHeapSpinLockHolder l;
    alloc_->Delete(s, {.objects_per_span = kObjectsPerSpan,
                       .density = AccessDensityPrediction::kSparse});
  }

  BackingStats stats() const {
    PageHeapSpinLockHolder l;
    return alloc_->stats();
  }

  // Release until either free/used <= frac or we stop making progress.
  void ReleaseToFrac(double frac) {
    PageHeapSpinLockHolder l;
    while (true) {
      BackingStats stats = alloc_->stats();
      const size_t used =
          stats.system_bytes - stats.free_bytes - stats.unmapped_bytes;
      const double free = stats.free_bytes;
      if (free / used <= frac) break;
      if (Length(0) ==
          alloc_->ReleaseAtLeastNPages(
              kMaxPages, /*reason=*/PageReleaseReason::kReleaseMemoryToSystem))
        break;
    }
  }
};

BenchmarkAllocator ba;

static void BM_AllocFree(benchmark::State& state) {
  const Length len(state.range(0));
  ba.Reset();
  for (auto s : state) {
    AllocationState alloc = ba.New(len);
    benchmark::DoNotOptimize(alloc);
    ba.Delete(alloc);
  }
  state.SetItemsProcessed(state.iterations());
  state.SetBytesProcessed(len.in_bytes() * state.iterations());

  ba.Done();
}

BENCHMARK(BM_AllocFree)
    ->Range(1, 1024)
    ->Arg((kPagesPerHugePage / 2).raw_num())
    ->Arg((kPagesPerHugePage / 2 + Length(1)).raw_num())
    ->Arg((kPagesPerHugePage).raw_num())
    ->Arg((kPagesPerHugePage - Length(1)).raw_num());

static void BM_AllocLoaded(benchmark::State& state) {
  const int nspans = state.range(0);
  ba.Reset();
  std::vector<AllocationState> spans;
  absl::BitGen rng;
  for (int i = 0; i < nspans; ++i) {
    auto len = Length(absl::LogUniform<int32_t>(rng, 0, (1 << 9) - 1) + 1);
    spans.push_back(ba.New(len));
  }

  Length total;
  for (auto s : state) {
    auto len = Length(absl::LogUniform<int32_t>(rng, 0, (1 << 9) - 1) + 1);
    total += len;
    size_t index = absl::Uniform<int32_t>(rng, 0, spans.size());
    ba.Delete(spans[index]);
    spans[index] = ba.New(len);
  }
  for (auto s : spans) {
    ba.Delete(s);
  }
  ba.Done();
  state.SetItemsProcessed(state.iterations());
  state.SetBytesProcessed(total.in_bytes());
}

BENCHMARK(BM_AllocLoaded)->Range(100, 6400);

static void BM_Growth(benchmark::State& state) {
  ABSL_CONST_INIT static absl::Mutex m(absl::kConstInit);
  absl::InsecureBitGen gen;
  std::vector<AllocationState> spans;
  Length lifetime_alloc;
  Length total;

  const Length target =
      LengthFromBytes(absl::GetFlag(FLAGS_growth_bytes)) / state.threads();
  const Length min = target / absl::GetFlag(FLAGS_shrink_factor);

  if (state.thread_index() == 0) {
    ba.Reset();
  }

  for (auto _ : state) {
    while (total < target) {
      auto k = Length(absl::LogUniform<uint64_t>(gen, 1, 256));

      total += k;
      lifetime_alloc += k;
      AllocationState s;
      {
        // Why this lock? Because otherwise we just contend on the spinlock,
        // which is less scalable.
        absl::MutexLock l(m);
        s = ba.New(k);
      }
      TC_CHECK_EQ(k, s.r.n);

      spans.push_back(s);
      // Ensure we pay for page faults.
      Touch(s);
    }
    // Synchronize to all thread's peak
    state.PauseTiming();

    // and make random choices while we're not counting anyway
    std::shuffle(spans.begin(), spans.end(), gen);

    state.ResumeTiming();
    while (total >= min) {
      AllocationState s = spans.back();
      spans.pop_back();
      total -= s.r.n;
      {
        absl::MutexLock l(m);
        ba.Delete(s);
      }
    }
    state.PauseTiming();
    if (state.thread_index() == 0) {
      ba.ReleaseToFrac(0.01);
    }
    state.ResumeTiming();
  }

  for (auto s : spans) {
    ba.Delete(s);
  }

  if (state.thread_index() == 0) {
    ba.Done();
  }

  state.SetBytesProcessed(lifetime_alloc.in_bytes());
}

BENCHMARK(BM_Growth)->ThreadRange(1, NumCPUs());

static void BM_GetStats(benchmark::State& state) {
  if (state.thread_index() == 0) {
    ba.Reset();
  }
  for (auto _ : state) {
    benchmark::DoNotOptimize(ba.stats());
  }
}
BENCHMARK(BM_GetStats)->Threads(1)->ThreadPerCpu();

static void BM_RecordAllocFree(benchmark::State& state) {
  const Length len(state.range(0));
  PageAllocInfo info("bench");
  const Range r(PageId{1}, len);
  for (auto _ : state) {
    info.RecordAlloc(r);
    info.RecordFree(r);
  }
  benchmark::DoNotOptimize(info.small());
  state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_RecordAllocFree)->Arg(1)->Arg(8)->Arg(64)->Arg(128)->Arg(256);

static void BM_ContendedSmallAllocFree(benchmark::State& state) {
  static constexpr size_t kPool = 256;
  static constexpr SpanAllocInfo kInfo = {256, AccessDensityPrediction::kDense};
  struct ContendedState {
    BenchmarkAllocator alloc;
    AllocationState pool[64][kPool];
    ContendedState() {
      alloc.Reset();
      for (int t = 0; t < 64; ++t) {
        for (size_t i = 0; i < kPool; ++i) {
          pool[t][i] = alloc.alloc_->New(Length(1), kInfo);
        }
      }
    }
  };
  static ContendedState* cs = new ContendedState();
  const int tid = state.thread_index();
  size_t idx = 0;
  for (auto _ : state) {
    {
      PageHeapSpinLockHolder l;
      cs->alloc.alloc_->Delete(cs->pool[tid][idx], kInfo);
    }
    cs->pool[tid][idx] = cs->alloc.alloc_->New(Length(1), kInfo);
    idx = (idx + 1) & (kPool - 1);
  }
  state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_ContendedSmallAllocFree)->ThreadRange(1, 16)->UseRealTime();

class BenchmarkNoopUnback final : public MemoryModifyFunction {
 public:
  MemoryModifyStatus operator()(Range r) override {
    return {.success = true, .error_number = 0};
  }
};

class BenchmarkNoopTag final : public MemoryTagFunction {
 public:
  void operator()(Range r, std::optional<absl::string_view> name) override {}
};

// Benchmarks HugeRegion MaybeGet + Put hot-path latency for 1.5 MiB spans with
// partial subrelease disabled (arg=0) vs enabled (arg=1, with prior partial
// holes present in the region).
static void BM_HugeRegionAllocFree(benchmark::State& state) {
  const bool partial_enabled = state.range(0) != 0;
  BenchmarkNoopUnback unback;
  BenchmarkNoopTag tag;
  const HugePage base = HugePageContaining(reinterpret_cast<void*>(
      uintptr_t{static_cast<uint8_t>(MemoryTag::kNormal)} << kTagShift));
  auto region = std::make_unique<HugeRegion>(
      HugeRange{base, HugeRegion::size()}, unback, tag);

  const Length span_len = (kPagesPerHugePage * 3) / 4;  // 1.5 MiB
  constexpr int kSpans = 64;
  std::vector<Range> spans;
  spans.reserve(kSpans);
  for (int i = 0; i < kSpans; ++i) {
    PageId p;
    bool from_released = false;
    TC_CHECK(region->MaybeGet(span_len, &p, &from_released));
    spans.emplace_back(p, span_len);
  }
  for (int i = 1; i < kSpans; i += 2) {
    region->Put(spans[i], /*release=*/false, [] {});
  }
  if (partial_enabled) {
    (void)region->ReleasePartial(
        region->size().in_pages(),
        HugeRegion::kDefaultPartialSubreleaseMinFreeGap,
        HugeRegionAdaptiveRelease::kEnabled, [] {},
        [](HugeLength, HugeLength) {});
  }

  for (auto _ : state) {
    PageId p;
    bool from_released = false;
    TC_CHECK(region->MaybeGet(span_len, &p, &from_released));
    benchmark::DoNotOptimize(p);
    benchmark::DoNotOptimize(from_released);
    region->Put(Range(p, span_len), /*release=*/false, [] {});
  }

  for (int i = 0; i < kSpans; i += 2) {
    region->Put(spans[i], /*release=*/false, [] {});
  }
  state.SetItemsProcessed(state.iterations());
}
BENCHMARK(BM_HugeRegionAllocFree)->Arg(0)->Arg(1);

// Measures real-memory partial-hugepage RSS reclamation (MADV_DONTNEED +
// mincore) for staggered 1.5 MiB spans with partial subrelease disabled (arg=0)
// vs enabled (arg=1).
static void BM_HugeRegionPartialRss(benchmark::State& state) {
  const bool partial_enabled = state.range(0) != 0;
  const size_t kRegionBytes = HugeRegion::size().in_bytes();
  NumaTopology<1, 1> topology;
  topology.Init();
  SystemAllocator<NumaTopology<1, 1>, 1> sys_allocator(topology, kHugePageSize);
  void* base = sys_allocator.MmapAligned(kRegionBytes, kHugePageSize,
                                         MemoryTag::kNormal);
  TC_CHECK_NE(base, nullptr);
  TC_CHECK_EQ(mprotect(base, kRegionBytes, PROT_READ | PROT_WRITE), 0);
  (void)madvise(base, kRegionBytes, MADV_NOHUGEPAGE);

  class RealUnback final : public MemoryModifyFunction {
   public:
    MemoryModifyStatus operator()(Range r) override {
      const int rc = madvise(r.start_addr(), r.in_bytes(), MADV_DONTNEED);
      return {.success = rc == 0, .error_number = rc == 0 ? 0 : errno};
    }
  };
  RealUnback unback;
  BenchmarkNoopTag tag;

  const Length span_len = (kPagesPerHugePage * 3) / 4;  // 1.5 MiB
  constexpr int kSpans = 64;                            // 96 MiB total
  const size_t touched_bytes = (span_len * kSpans).in_bytes();
  const size_t hw_page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
  std::vector<unsigned char> mincore_vec(touched_bytes / hw_page, 0);

  auto count_resident_bytes = [&]() -> double {
    TC_CHECK_EQ(mincore(base, touched_bytes, mincore_vec.data()), 0);
    size_t resident = 0;
    for (unsigned char b : mincore_vec) {
      if (b & 1) ++resident;
    }
    return static_cast<double>(resident * hw_page);
  };

  double last_rss_before = 0.0;
  double last_rss_after = 0.0;
  for (auto _ : state) {
    state.PauseTiming();
    auto region = std::make_unique<HugeRegion>(
        HugeRange{HugePageContaining(base), HugeRegion::size()}, unback, tag);
    std::vector<Range> spans;
    spans.reserve(kSpans);
    for (int i = 0; i < kSpans; ++i) {
      PageId p;
      bool from_released = false;
      TC_CHECK(region->MaybeGet(span_len, &p, &from_released));
      spans.emplace_back(p, span_len);
      uint8_t* ptr = static_cast<uint8_t*>(p.start_addr());
      for (size_t off = 0; off < span_len.in_bytes(); off += hw_page) {
        ptr[off] = 1;
      }
    }
    for (int i = 1; i < kSpans; i += 2) {
      region->Put(spans[i], /*release=*/false, [] {});
    }
    last_rss_before = count_resident_bytes();
    state.ResumeTiming();

    Length released = region
                          ->Release(region->size().in_pages(),
                                    HugeRegionAdaptiveRelease::kEnabled, [] {})
                          .in_pages();
    if (partial_enabled) {
      released += region
                      ->ReleasePartial(
                          region->size().in_pages(),
                          HugeRegion::kDefaultPartialSubreleaseMinFreeGap,
                          HugeRegionAdaptiveRelease::kEnabled, [] {},
                          [](HugeLength, HugeLength) {})
                      .pages_released;
    }
    benchmark::DoNotOptimize(released);

    state.PauseTiming();
    last_rss_after = count_resident_bytes();
    for (int i = 0; i < kSpans; i += 2) {
      region->Put(spans[i], /*release=*/false, [] {});
    }
    (void)madvise(base, touched_bytes, MADV_DONTNEED);
    state.ResumeTiming();
  }

  state.counters["rss_before_mib"] = last_rss_before / (1024.0 * 1024.0);
  state.counters["rss_after_mib"] = last_rss_after / (1024.0 * 1024.0);
  state.counters["rss_drop_mib"] =
      (last_rss_before - last_rss_after) / (1024.0 * 1024.0);
  state.counters["rss_drop_pct"] =
      last_rss_before > 0
          ? 100.0 * (last_rss_before - last_rss_after) / last_rss_before
          : 0.0;

  TC_CHECK_EQ(munmap(base, kRegionBytes), 0);
}
BENCHMARK(BM_HugeRegionPartialRss)->Arg(0)->Arg(1)->Iterations(5);

}  // namespace
}  // namespace tcmalloc_internal
}  // namespace tcmalloc
GOOGLE_MALLOC_SECTION_END

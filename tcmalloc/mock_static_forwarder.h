// Copyright 2021 The TCMalloc Authors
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

#ifndef TCMALLOC_MOCK_STATIC_FORWARDER_H_
#define TCMALLOC_MOCK_STATIC_FORWARDER_H_

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <map>
#include <new>
#include <optional>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/base/thread_annotations.h"
#include "absl/strings/string_view.h"
#include "absl/synchronization/mutex.h"
#include "absl/time/time.h"
#include "absl/types/span.h"
#include "tcmalloc/central_freelist_options.h"
#include "tcmalloc/common.h"
#include "tcmalloc/huge_pages.h"
#include "tcmalloc/internal/central_freelist_hooks.h"
#include "tcmalloc/internal/config.h"
#include "tcmalloc/internal/hook_list.h"
#include "tcmalloc/internal/page_size.h"
#include "tcmalloc/internal/system_allocator.h"
#include "tcmalloc/pages.h"
#include "tcmalloc/parameters.h"
#include "tcmalloc/span.h"

namespace tcmalloc {
namespace tcmalloc_internal {

class FakeStaticForwarder {
 public:
  FakeStaticForwarder()
      : class_size_(0),
        pages_(),
        page_size_(kPageSize),
        hw_page_size_(GetPageSize()) {}
  void Init(size_t class_size, Bytes span_bytes, size_t num_objects_to_move,
            size_t page_size) {
    class_size_ = class_size;
    pages_ = BytesToLengthCeil(span_bytes);
    page_size_ = page_size;
  }

  HookList<CentralFreelistInsertRangeHook> insert_range_hooks_;
  HookList<CentralFreelistRemoveRangeHook> remove_range_hooks_;

  void InvokeInsertRangeHook(size_t size_class, absl::Span<void*> batch) {
    insert_range_hooks_.Invoke(size_class, batch);
  }

  void InvokeRemoveRangeHook(size_t size_class, absl::Span<void*> batch) {
    remove_range_hooks_.Invoke(size_class, batch);
  }

  [[nodiscard]] size_t class_to_size(int size_class) const {
    return class_size_;
  }
  [[nodiscard]] Length class_to_pages(int size_class) const { return pages_; }

  void MapObjectsToSpans(absl::Span<void*> batch, Span** spans,
                         int expected_size_class) {
    for (size_t i = 0; i < batch.size(); ++i) {
      spans[i] = MapObjectToSpan(batch[i]);
    }
  }

  [[nodiscard]] Span* MapObjectToSpan(const void* object) {
    const PageId page = PageIdContaining(object);

    absl::MutexLock l(mu_);
    auto it = map_.lower_bound(page);
    if (it->first != page && it != map_.begin()) {
      --it;
    }

    if (it->first <= page && page < it->first + it->second.pages_per_span) {
      return it->second.span;
    }

    return nullptr;
  }

  // Returns the used pages configured for the hugepage containing `p`, see
  // SetHugepageUsedPages() and set_default_hugepage_used_pages().
  [[nodiscard]] Length HugepageUsedPages(PageId p) {
    absl::MutexLock l(mu_);
    auto it = map_.upper_bound(p);
    if (it == map_.begin()) {
      return default_hugepage_used_pages_;
    }
    --it;
    if (p < it->first + it->second.pages_per_span) {
      return it->second.hugepage_used_pages;
    }
    return default_hugepage_used_pages_;
  }

  // Sets the used pages reported for the hugepage containing `span`.
  void SetHugepageUsedPages(const Span* span, Length used_pages) {
    absl::MutexLock l(mu_);
    auto it = map_.find(span->first_page());
    EXPECT_NE(it, map_.end());
    if (it == map_.end()) {
      return;
    }
    it->second.hugepage_used_pages = used_pages;
  }

  // Sets the used pages reported for spans allocated from now on.
  void set_default_hugepage_used_pages(Length used_pages) {
    absl::MutexLock l(mu_);
    default_hugepage_used_pages_ = used_pages;
  }

  [[nodiscard]] size_t HardwarePageSize() const { return hw_page_size_; }
  void set_hw_page_size(size_t hw_page_size) { hw_page_size_ = hw_page_size; }

  void SetHugepageBroken(const Span* span, bool broken) {
    absl::MutexLock l(mu_);
    auto it = map_.find(span->first_page());
    EXPECT_NE(it, map_.end());
    if (it == map_.end()) {
      return;
    }
    it->second.hugepage_broken = broken;
  }

  void set_default_hugepage_broken(bool broken) {
    absl::MutexLock l(mu_);
    default_hugepage_broken_ = broken;
  }

  void set_fail_subspan_release(bool fail) {
    absl::MutexLock l(mu_);
    fail_subspan_release_ = fail;
  }

  void set_zero_on_subspan_release(bool zero) {
    absl::MutexLock l(mu_);
    zero_on_subspan_release_ = zero;
  }

  void set_on_subspan_release(std::function<void(void*, size_t)> cb) {
    absl::MutexLock l(mu_);
    on_subspan_release_ = std::move(cb);
  }

  void set_align_spans_to_hugepage(bool align) {
    absl::MutexLock l(mu_);
    align_spans_to_hugepage_ = align;
  }

  [[nodiscard]] size_t subspan_released_bytes() {
    absl::MutexLock l(mu_);
    return subspan_released_bytes_;
  }

  [[nodiscard]] size_t subspan_release_calls() {
    absl::MutexLock l(mu_);
    return subspan_release_calls_;
  }

  [[nodiscard]] size_t subspan_release_attempts() {
    absl::MutexLock l(mu_);
    return subspan_release_attempts_;
  }

  [[nodiscard]] bool CanSubreleaseSpan(PageId p, bool is_cold) {
    if (is_cold) {
      return true;
    }
    absl::MutexLock l(mu_);
    auto it = map_.upper_bound(p);
    if (it == map_.begin()) {
      return default_hugepage_broken_;
    }
    --it;
    if (p < it->first + it->second.pages_per_span) {
      return it->second.hugepage_broken;
    }
    return default_hugepage_broken_;
  }

  [[nodiscard]] MemoryModifyStatus ReleaseSubspanPages(void* addr, size_t len) {
    EXPECT_EQ(reinterpret_cast<uintptr_t>(addr) % hw_page_size_, 0);
    EXPECT_EQ(len % hw_page_size_, 0);
    EXPECT_GT(len, 0);
    bool simulate_zero = true;
    std::function<void(void*, size_t)> cb;
    {
      absl::MutexLock l(mu_);
      ++subspan_release_attempts_;
      if (fail_subspan_release_) {
        return {false, EAGAIN};
      }
      const PageId page = PageIdContaining(addr);
      auto it = map_.upper_bound(page);
      EXPECT_NE(it, map_.begin());
      if (it != map_.begin()) {
        --it;
        const uintptr_t span_start = it->first.start_uintptr();
        const uintptr_t span_end =
            span_start + it->second.pages_per_span.raw_num() * page_size_;
        const uintptr_t rel_start = reinterpret_cast<uintptr_t>(addr);
        EXPECT_GE(rel_start, span_start);
        EXPECT_LE(rel_start + len, span_end);
      }
      subspan_released_bytes_ += len;
      ++subspan_release_calls_;
      simulate_zero = zero_on_subspan_release_;
      cb = on_subspan_release_;
    }
    if (simulate_zero) {
      memset(addr, 0, len);
    }
    if (cb) {
      cb(addr, len);
    }
    return {true, 0};
  }

  [[nodiscard]] Span* AllocateSpan(int, size_t objects_per_span,
                                   Length pages_per_span) {
    bool align_to_hugepage = false;
    {
      absl::MutexLock l(mu_);
      align_to_hugepage = align_spans_to_hugepage_;
    }
    const size_t alloc_align = align_to_hugepage ? kHugePageSize : page_size_;
    const size_t alloc_size =
        align_to_hugepage
            ? std::max(pages_per_span.raw_num() * page_size_, kHugePageSize)
            : pages_per_span.raw_num() * page_size_;
    void* backing = ::operator new(alloc_size, std::align_val_t(alloc_align));
    PageId page = PageIdContaining(backing);

    auto* span = new Span(page);

    absl::MutexLock l(mu_);
    SpanInfo info;
    info.span = span;
    info.pages_per_span = pages_per_span;
    SpanAllocInfo span_alloc_info = {
        .objects_per_span = objects_per_span,
        .density = AccessDensityPrediction::kSparse};
    info.span_alloc_info = span_alloc_info;
    info.hugepage_used_pages = default_hugepage_used_pages_;
    info.hugepage_broken = default_hugepage_broken_;
    info.alloc_align = alloc_align;
    map_.emplace(page, info);
    return span;
  }

  void DeallocateSpans(size_t, Length, absl::Span<Span*> free_spans) {
    std::vector<size_t> alignments;
    alignments.reserve(free_spans.size());
    {
      absl::MutexLock l(mu_);
      for (Span* span : free_spans) {
        auto it = map_.find(span->first_page());
        EXPECT_NE(it, map_.end());
        alignments.push_back(it != map_.end() ? it->second.alloc_align
                                              : page_size_);
        if (it != map_.end()) {
          map_.erase(it);
        }
      }
    }

    for (size_t i = 0; i < free_spans.size(); ++i) {
      Span* span = free_spans[i];
      ::operator delete(span->start_address(), std::align_val_t(alignments[i]));
      delete span;
    }
  }

  void SetAnonVmaName(void* ptr, size_t size,
                      std::optional<absl::string_view> name) {
    EXPECT_EQ(reinterpret_cast<uintptr_t>(ptr) % kHugePageSize, 0);
    EXPECT_EQ(size % kHugePageSize, 0);
  }

  CapacityControlMode capacity_pi() const {
    return CapacityControlMode::kClassic;
  }
  float capacity_single_span_lambda() const { return 1.0f; }
  float capacity_multi_span_lambda() const { return 0.17f; }

  [[nodiscard]] static absl::Duration background_process_sleep_interval() {
    return absl::Seconds(1);
  }

 private:
  struct SpanInfo {
    Span* span;
    Length pages_per_span;
    SpanAllocInfo span_alloc_info;
    // Number of allocated pages reported for the hugepage backing this span.
    Length hugepage_used_pages;
    bool hugepage_broken;
    size_t alloc_align;
  };

  absl::Mutex mu_;
  std::map<PageId, SpanInfo> map_ ABSL_GUARDED_BY(mu_);
  // Defaults to a fully allocated hugepage (hugepage occupancy tier 0).
  Length default_hugepage_used_pages_ ABSL_GUARDED_BY(mu_) = kPagesPerHugePage;
  bool default_hugepage_broken_ ABSL_GUARDED_BY(mu_) = true;
  bool align_spans_to_hugepage_ ABSL_GUARDED_BY(mu_) = false;
  bool fail_subspan_release_ ABSL_GUARDED_BY(mu_) = false;
  bool zero_on_subspan_release_ ABSL_GUARDED_BY(mu_) = true;
  size_t subspan_released_bytes_ ABSL_GUARDED_BY(mu_) = 0;
  size_t subspan_release_calls_ ABSL_GUARDED_BY(mu_) = 0;
  size_t subspan_release_attempts_ ABSL_GUARDED_BY(mu_) = 0;
  std::function<void(void*, size_t)> on_subspan_release_ ABSL_GUARDED_BY(mu_);
  size_t class_size_;
  Length pages_;
  size_t page_size_;
  size_t hw_page_size_;
};

class RawMockStaticForwarder : public FakeStaticForwarder {
 public:
  RawMockStaticForwarder() {
    ON_CALL(*this, class_to_size).WillByDefault([this](int size_class) {
      return FakeStaticForwarder::class_to_size(size_class);
    });
    ON_CALL(*this, class_to_pages).WillByDefault([this](int size_class) {
      return FakeStaticForwarder::class_to_pages(size_class);
    });
    ON_CALL(*this, Init)
        .WillByDefault([this](size_t size_class, Bytes span_bytes,
                              size_t num_objects_to_move, size_t page_size) {
          FakeStaticForwarder::Init(size_class, span_bytes, num_objects_to_move,
                                    page_size);
        });

    ON_CALL(*this, MapObjectsToSpans)
        .WillByDefault([this](absl::Span<void*> batch, Span** spans,
                              int expected_size_class) {
          return FakeStaticForwarder::MapObjectsToSpans(batch, spans,
                                                        expected_size_class);
        });
    ON_CALL(*this, AllocateSpan)
        .WillByDefault([this](int size_class, size_t objects_per_span,
                              Length pages_per_span) {
          return FakeStaticForwarder::AllocateSpan(size_class, objects_per_span,
                                                   pages_per_span);
        });
    ON_CALL(*this, DeallocateSpans)
        .WillByDefault([this](size_t objects_per_span, Length pages_per_span,
                              absl::Span<Span*> free_spans) {
          FakeStaticForwarder::DeallocateSpans(objects_per_span, pages_per_span,
                                               free_spans);
        });
  }

  MOCK_METHOD(size_t, class_to_size, (int size_class));
  MOCK_METHOD(Length, class_to_pages, (int size_class));
  MOCK_METHOD(void, Init,
              (size_t class_size, Bytes span_bytes, size_t num_objects_to_move,
               size_t page_size));
  MOCK_METHOD(void, MapObjectsToSpans,
              (absl::Span<void*> batch, Span** spans, int expected_size_class));
  MOCK_METHOD(Span*, AllocateSpan,
              (int size_class, size_t objects_per_span, Length pages_per_span));
  MOCK_METHOD(void, DeallocateSpans,
              (size_t object_per_span, Length pages_per_span,
               absl::Span<Span*> free_spans));
};

using MockStaticForwarder = testing::NiceMock<RawMockStaticForwarder>;

// Wires up a largely functional CentralFreeList + MockStaticForwarder.
//
// By default, it fills allocations and responds sensibly.  Because it backs
// onto malloc/free, it will detect leaks and memory misuse when run under
// sanitizers.
//
// Exposes the underlying mocks to allow for more whitebox tests.
template <typename CentralFreeListT>
class FakeCentralFreeListEnvironment {
 public:
  using CentralFreeList = CentralFreeListT;
  using Forwarder = typename CentralFreeListT::Forwarder;

  static constexpr int kSizeClass = 1;
  [[nodiscard]] size_t objects_per_span() const {
    return cache_.objects_per_span();
  }
  [[nodiscard]] size_t batch_size() const { return batch_size_; }

  explicit FakeCentralFreeListEnvironment(
      size_t class_size, Bytes span_bytes, size_t num_objects_to_move,
      central_freelist_internal::CflHugepageOccupancyPrioritization
          cfl_hugepage_occupancy_prioritization,
      size_t page_size = kPageSize)
      : batch_size_(num_objects_to_move) {
    forwarder().Init(class_size, span_bytes, num_objects_to_move, page_size);
    cache_.Init(kSizeClass, cfl_hugepage_occupancy_prioritization);
  }

  ~FakeCentralFreeListEnvironment() { EXPECT_EQ(cache_.length(), 0); }

  [[nodiscard]] CentralFreeList& central_freelist() { return cache_; }

  [[nodiscard]] Forwarder& forwarder() { return cache_.forwarder(); }

 private:
  size_t batch_size_;
  CentralFreeList cache_;
};

}  // namespace tcmalloc_internal
}  // namespace tcmalloc

#endif  // TCMALLOC_MOCK_STATIC_FORWARDER_H_

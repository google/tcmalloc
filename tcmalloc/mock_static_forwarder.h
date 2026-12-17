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
#include <cstddef>
#include <cstdint>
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
#include "tcmalloc/pages.h"
#include "tcmalloc/parameters.h"
#include "tcmalloc/span.h"

namespace tcmalloc {
namespace tcmalloc_internal {

class FakeStaticForwarder {
 public:
  FakeStaticForwarder() : class_size_(0), pages_(), page_size_(kPageSize) {}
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

  [[nodiscard]] Span* AllocateSpan(int, size_t objects_per_span,
                                   Length pages_per_span) {
    void* backing = ::operator new(pages_per_span.raw_num() * page_size_,
                                   std::align_val_t(page_size_));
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
    map_.emplace(page, info);
    return span;
  }

  void DeallocateSpans(size_t, Length, absl::Span<Span*> free_spans) {
    {
      absl::MutexLock l(mu_);
      for (Span* span : free_spans) {
        auto it = map_.find(span->first_page());
        EXPECT_NE(it, map_.end());
        map_.erase(it);
      }
    }

    for (Span* span : free_spans) {
      ::operator delete(span->start_address(), std::align_val_t(page_size_));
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
  };

  absl::Mutex mu_;
  std::map<PageId, SpanInfo> map_ ABSL_GUARDED_BY(mu_);
  // Defaults to a fully allocated hugepage (hugepage occupancy tier 0).
  Length default_hugepage_used_pages_ ABSL_GUARDED_BY(mu_) = kPagesPerHugePage;
  size_t class_size_;
  Length pages_;
  size_t page_size_;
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
    ON_CALL(*this, HugepageUsedPages).WillByDefault([this](PageId p) {
      return FakeStaticForwarder::HugepageUsedPages(p);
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
  MOCK_METHOD(Length, HugepageUsedPages, (PageId p));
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
      size_t page_size = kPageSize, size_t size_class = kSizeClass)
      : batch_size_(num_objects_to_move) {
    forwarder().Init(class_size, span_bytes, num_objects_to_move, page_size);
    cache_.Init(size_class, cfl_hugepage_occupancy_prioritization);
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

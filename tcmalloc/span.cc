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

#include "tcmalloc/span.h"

#include <stdint.h>

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <new>

#include "absl/base/optimization.h"
#include "absl/types/span.h"
#include "tcmalloc/common.h"
#include "tcmalloc/error_reporting.h"
#include "tcmalloc/internal/atomic_stats_counter.h"
#include "tcmalloc/internal/config.h"
#include "tcmalloc/internal/logging.h"
#include "tcmalloc/internal/optimization.h"
#include "tcmalloc/internal/sampled_allocation.h"
#include "tcmalloc/pages.h"
#include "tcmalloc/parameters.h"
#include "tcmalloc/sampler.h"
#include "tcmalloc/sizemap.h"
#include "tcmalloc/static_vars.h"

GOOGLE_MALLOC_SECTION_BEGIN
namespace tcmalloc {
namespace tcmalloc_internal {

#ifdef NDEBUG
#else
static_assert(sizeof(Span) == 128);
#endif  // NDEBUG

// Freelist organization.
//
// Partially full spans in CentralFreeList contain a list of free objects
// (freelist). We could use the free objects as linked list nodes and form
// a stack, but since the free objects are not likely to be cache-hot the
// chain of dependent misses is very cache-unfriendly. The current
// organization reduces number of cache misses during push/pop.
//
// Objects in the freelist are represented by 2-byte indices. The index is
// object offset from the span start divided by a constant. For small objects
// (<512) divider is 8, for larger -- 64. This allows to fit all indices into
// 2 bytes.
//
// The freelist has two components. First, we have a small array-based cache
// (4 objects) embedded directly into the Span (cache and cache_size_). We can
// access this without touching any objects themselves.
//
// The rest of the freelist is stored as arrays inside free objects themselves.
// We can store object_size / 2 indexes in any object, but this is not always
// sufficient to store the entire contents of a Span in a single object. So we
// reserve the first index slot in an object to form a linked list. We use the
// first object in that list (freelist_) as an array to push/pop from; any
// subsequent objects in the list's arrays are guaranteed to be full.
//
// Graphically this can be depicted as follows:
//
//         freelist_  embed_count_         cache        cache_size_
// Span: [  |idx|         4          |idx|idx|---|---|        2      ]
//            |
//            \/
//            [idx|idx|idx|idx|idx|---|---|---]  16-byte object
//              |
//              \/
//              [---|idx|idx|idx|idx|idx|idx|idx]  16-byte object
//

void Span::BuildBitmap(size_t size, size_t count) __restrict__ {
  // We are using a bitmap to indicate whether objects are used or not. The
  // maximum capacity for the bitmap is bitmap.size() objects.
  TC_ASSERT_LE(count, bitmap_.size());
  allocated_ = 0;
  bitmap_.Clear();  // bitmap can be non-zero from a previous use.
  bitmap_.SetRange(0, count);
  TC_ASSERT_EQ(bitmap_.CountBits(), count);
}

int Span::BuildFreelist(size_t size, size_t count, absl::Span<void*> batch,
                        BitmapMode mode) __restrict__ {
  TC_ASSERT_GT(count, 0);
#ifdef TCMALLOC_INTERNAL_LEGACY_LOCKING2
  freelist_ = kListEnd;
#endif

  if (mode != BitmapMode::kDisabled) {
    return DynamicBitmapBuild(size, count, batch, mode);
  }

#ifdef TCMALLOC_INTERNAL_LEGACY_LOCKING2
  if (UseBitmapForSize(size, mode)) {
    BuildBitmap(size, count);
    return BitmapPopBatch(batch, size);
  }
#endif

  // First, push as much as we can into the batch.
  const uintptr_t start = first_page().start_uintptr();
  char* ptr = reinterpret_cast<char*>(start);
  int result = batch.size() <= count ? batch.size() : count;
  for (int i = 0; i < result; ++i) {
    batch[i] = ptr;
    ptr += size;
  }
  allocated_ = result;

#ifndef TCMALLOC_INTERNAL_LEGACY_LOCKING2
  if (ABSL_PREDICT_TRUE(UseBitmapForSize(size, mode))) {
    TC_ASSERT_LE(count, bitmap_.size());
    if (result < count) {
      bitmap_.SetRange(result, count - result);
    }
    TC_ASSERT_EQ(bitmap_.CountBits(), count - result);
    return result;
  }
  freelist_ = kListEnd;
#endif

  const ObjIdx idxStep = size / static_cast<size_t>(kAlignment);
  // Valid objects are {0, idxStep, idxStep * 2, ..., idxStep * (count - 1)}.
  ObjIdx idx = idxStep * result;

  // Verify that the end of the useful portion of the span (and the beginning of
  // the span waste) has an index that doesn't overflow or risk confusion with
  // kListEnd. This is slightly stronger than we actually need (see comment in
  // PtrToIdx for that) but rules out some bugs and weakening it wouldn't
  // actually help. One example of the potential bugs that are ruled out is the
  // possibility of idxEnd (below) overflowing.
  TC_ASSERT_LT(count * idxStep, kListEnd);

  // The index of the end of the useful portion of the span.
  ObjIdx idxEnd = count * idxStep;

  // Then, push as much as we can into the cache.
  int cache_size = 0;
  for (; idx < idxEnd && cache_size < kCacheSize; idx += idxStep) {
    list_.cache[cache_size] = idx;
    cache_size++;
  }
  cache_size_ = cache_size;
  TC_ASSERT_EQ(cache_size_, cache_size);

  // Now, build freelist and stack other objects onto freelist objects.
  // Note: we take freelist objects from the beginning and stacked objects
  // from the end. This has a nice property of not paging in whole span at once
  // and not draining whole cache.
  ObjIdx* host = nullptr;  // cached first object on freelist
  const size_t max_embed = size / sizeof(ObjIdx) - 1;
  int embed_count = 0;
  while (idx < idxEnd) {
    // Check the no idx can be confused with kListEnd.
    TC_ASSERT_NE(idx, kListEnd);
    if (host && embed_count != max_embed) {
      // Push onto first object on the freelist.
      embed_count++;
      idxEnd -= idxStep;
      host[embed_count] = idxEnd;
    } else {
      // The first object is full, push new object onto freelist.
      host = IdxToPtr(idx, size, start);
      host[0] = freelist_;
      freelist_ = idx;
      embed_count = 0;
      idx += idxStep;
    }
  }
  embed_count_ = embed_count;
  return result;
}

namespace {

// Returns a bitmap with bits [start, end) set to 1, and the rest set to 0.
Span::BitmapElem BitmapWordInit(size_t start, size_t end) {
  TC_ASSERT_LT(start, end);
  return (~Span::BitmapElem{0} << start) &
         (~Span::BitmapElem{0} >> (Span::kBitsPerWord - end));
}

// Initialize the bitmap range [0, start) to 0, and [start, end) to 1.
// If kBackward is set, bitmap words are counted backwards from the end
// (L1 bitmap). Otherwise, they are counted forwards (L2 bitmap).
template <bool kBackward>
void InitBitmapRange(Span::BitmapElem* bm, size_t start, size_t end) {
  constexpr ptrdiff_t kDir = kBackward ? -1 : 1;
  constexpr size_t kBitsPerWord = Span::kBitsPerWord;
  const ptrdiff_t start_word = start / kBitsPerWord;
  const size_t start_bit = start % kBitsPerWord;
  const ptrdiff_t end_word = end / kBitsPerWord;
  const size_t end_bit = end % kBitsPerWord;
  for (ptrdiff_t w = 0; w < start_word; ++w) {
    bm[w * kDir] = 0;
  }
  if (start == end) {
    if (start_bit != 0) {
      bm[start_word * kDir] = 0;
    }
    return;
  }
  if (start_word == end_word) {
    bm[start_word * kDir] = BitmapWordInit(start_bit, end_bit);
    return;
  }
  bm[start_word * kDir] = BitmapWordInit(start_bit, Span::kBitsPerWord);
  for (ptrdiff_t w = start_word + 1; w < end_word; ++w) {
    bm[w * kDir] = ~Span::BitmapElem{0};
  }
  if (end_bit != 0) {
    bm[end_word * kDir] = BitmapWordInit(0, end_bit);
  }
}

}  // namespace

int Span::DynamicBitmapBuild(size_t size, size_t count, absl::Span<void*> batch,
                             BitmapMode mode) __restrict__ {
  TC_ASSERT_GT(count, 0);
  TC_ASSERT_NE(mode, BitmapMode::kDisabled);
  const size_t result = std::min(batch.size(), count);
  char* ptr = static_cast<char*>(start_address());
  for (size_t i = 0; i < result; ++i, ptr += size) {
    batch[i] = ptr;
  }
  allocated_ = result;

  BitmapElem* bm = DynamicBitmap(mode);
  // Initialize L1 bitmap.
  InitBitmapRange<true>(bm, result, count);

  // Initialize L2 bitmap depending on the mode.
  const size_t l1_start = result / kBitsPerWord;
  const size_t l1_words = (count + kBitsPerWord - 1) / kBitsPerWord;
  switch (mode) {
    case BitmapMode::kInline64:
      // No L2 bitmap.
      break;
    case BitmapMode::kInline256:
      TC_ASSERT_LE(l1_words, kRawBitmapSize);
      level2_bitmap_ =
          result == count
              ? 0
              : static_cast<uint8_t>(BitmapWordInit(l1_start, l1_words));
      break;
    case BitmapMode::kOutlineL2_1:
      TC_ASSERT_LE(l1_words, kBitsPerWord);
      raw_bitmap_[0] = result == count ? 0 : BitmapWordInit(l1_start, l1_words);
      break;
    case BitmapMode::kOutlineL2_4: {
      TC_ASSERT_LE(l1_words, kRawBitmapSize * kBitsPerWord);
      // Here and in kOutlineL2_8 case, we can leave some trailing bitmap words
      // uninitialized. This is OK since we never try to pop more elements than
      // are available in the span.
      const size_t l2_start = result == count ? l1_words : l1_start;
      InitBitmapRange<false>(raw_bitmap_, l2_start, l1_words);
      break;
    }
    case BitmapMode::kOutlineL2_8: {
      // Each L2 bit covers two L1 bits.
      if ((l1_words & 1) != 0) {
        bm[-static_cast<ptrdiff_t>(l1_words)] = 0;
      }
      const size_t l2_end = (l1_words + 1) / 2;
      const size_t l2_start = result == count ? l2_end : l1_start / 2;
      TC_ASSERT_LE(l2_end, kRawBitmapSize * kBitsPerWord);
      InitBitmapRange<false>(raw_bitmap_, l2_start, l2_end);
      break;
    }
    case BitmapMode::kDisabled:
      ABSL_UNREACHABLE();
  }
  return result;
}

Span* absl_nonnull Span::New(PageId first_page) {
  return tc_globals.span_allocator().New(first_page);
}

void Span::Delete(Span* absl_nonnull span) { Delete(absl::MakeSpan(&span, 1)); }

void Span::Delete(absl::Span<Span* absl_nonnull> spans) {
#ifndef NDEBUG
  for (Span* span : spans) {
    // In debug mode, trash the contents of deleted Spans
    memset(static_cast<void*>(span), 0x3f, sizeof(*span));
  }
#endif
  tc_globals.span_allocator().Delete(spans);
}

}  // namespace tcmalloc_internal
}  // namespace tcmalloc
GOOGLE_MALLOC_SECTION_END

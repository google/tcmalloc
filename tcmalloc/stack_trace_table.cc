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

#include <errno.h>
#include <stddef.h>
#include <string.h>
#include <sys/mman.h>

#include <atomic>
#include <cstdint>
#include <new>

#include "absl/base/const_init.h"
#include "absl/base/nullability.h"
#include "absl/base/optimization.h"
#include "absl/functional/function_ref.h"
#include "tcmalloc/common.h"
#include "tcmalloc/internal/config.h"
#include "tcmalloc/internal/logging.h"
#include "tcmalloc/internal/page_size.h"
#include "tcmalloc/internal/util.h"
#include "tcmalloc/malloc_extension.h"
#include "tcmalloc/metadata_object_allocator.h"
#include "tcmalloc/sampler.h"

GOOGLE_MALLOC_SECTION_BEGIN
namespace tcmalloc {
namespace tcmalloc_internal {

ABSL_CONST_INIT std::atomic<size_t> StackTraceTable::samples_in_use_{0};
ABSL_CONST_INIT std::atomic<size_t> StackTraceTable::samples_created_{0};

AllocatorStats StackTraceTable::GetStats() {
  const size_t in_use = samples_in_use_.load(std::memory_order_acquire);
  const size_t total = samples_created_.load(std::memory_order_relaxed);
  return {.in_use = in_use, .total = total};
}

StackTraceTable::StackTraceTable(ProfileType type)
    : type_(type), depth_total_(0), chunks_(nullptr) {}

StackTraceTable::~StackTraceTable() {
  Chunk* cur = chunks_;
  chunks_ = nullptr;
  while (cur != nullptr) {
    Chunk* next = cur->next;
    const size_t count = cur->count;
    const size_t chunk_size = cur->size;
    Profile::Sample* samples = ChunkSamples(cur);
    // Destroy samples outside any AllocationGuard or internal spinlock because
    // ~Sample() may destroy a ref-counted handle that allocates/deallocates.
    for (size_t i = 0; i < count; ++i) {
      samples[i].~Sample();
    }
    samples_in_use_.fetch_sub(count, std::memory_order_relaxed);
    ErrnoRestorer errno_restorer;
    if (int err = munmap(cur, chunk_size)) {
      TC_LOG("munmap(%p, %v) failed (errno=%d)", cur, chunk_size, errno);
      TC_ASSERT_EQ(err, 0);
    }
    cur = next;
  }
}

StackTraceTable::Chunk* absl_nonnull StackTraceTable::AllocateChunk() {
  ErrnoRestorer errno_restorer;
  const size_t page_size = GetPageSize();
  const size_t target_size =
      chunks_ == nullptr
          ? kInitialChunkSize
          : (chunks_->size >= kMaxChunkSize / 2 ? kMaxChunkSize
                                                : chunks_->size * 2);
  const size_t chunk_size =
      ((target_size + page_size - 1) / page_size) * page_size;
  void* mem = mmap(nullptr, chunk_size, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (ABSL_PREDICT_FALSE(mem == MAP_FAILED)) {
    TC_BUG(
        "FATAL ERROR: Out of memory trying to allocate StackTraceTable chunk "
        "(bytes=%v, errno=%d)",
        chunk_size, errno);
  }
  Chunk* chunk = new (mem) Chunk{
      .next = chunks_,
      .count = 0,
      .capacity = (chunk_size - kChunkHeaderSize) / sizeof(Profile::Sample),
      .size = chunk_size,
  };
  TC_ASSERT_GT(chunk->capacity, 0);
  chunks_ = chunk;
  return chunk;
}

Profile::Sample* absl_nonnull StackTraceTable::AllocateSample() {
  Chunk* chunk = chunks_;
  if (ABSL_PREDICT_FALSE(chunk == nullptr || chunk->count == chunk->capacity)) {
    chunk = AllocateChunk();
  }
  Profile::Sample* slot = ChunkSamples(chunk) + chunk->count;
  chunk->count++;
  samples_created_.fetch_add(1, std::memory_order_relaxed);
  samples_in_use_.fetch_add(1, std::memory_order_release);
  return new (slot) Profile::Sample();
}

void StackTraceTable::AddTrace(double sample_weight, const StackTrace& t) {
  depth_total_ += t.depth;
  // Note this makes a copy of the information from the stack trace and users
  // would call TCMalloc public API and iterate over the copied data in the
  // `StackTraceTable`. Ideally, we would want to avoid the copy and let the API
  // iterate over the stack traces directly. However, this would result in
  // deadlocks when users allocate while iterating. For example, allocationz/
  // holds a global lock when calling `AddTrace` and is on the allocation path.
  // New allocations happening under `AddTrace` can be sampled, re-enter the
  // allocation path and cause deadlocks. Another example of deadlock happens
  // when iterating over `tc_globals.sampled_allocation_recorder()` and
  // allocating, see more details in "HeapProfilingTest.AllocateWhileIterating"
  // under google3/tcmalloc/heap_profiling_test.cc.
  Profile::Sample* s = AllocateSample();

  // Report total bytes that are a multiple of the object size.
  size_t allocated_size = t.allocated_size;
  size_t requested_size = t.requested_size;

  if (allocated_size != 0) {
    uintptr_t bytes = sample_weight * AllocatedBytes(t) + 0.5;
    // We want sum to be a multiple of allocated_size; pick the nearest
    // multiple rather than always rounding up or down.
    // The reported count of samples, with possible rounding up for unsample.
    s->count = (bytes + allocated_size / 2) / allocated_size;
  } else {
    // Zero-byte allocations without any bytes allocated are serviced by
    // GuardedPageAllocator, and we know there was only one sample.
    s->count = 1;
  }
  s->sum = s->count * allocated_size;
  s->requested_size = requested_size;
  s->requested_alignment = t.requested_alignment;
  s->requested_size_returning = t.requested_size_returning;
  s->allocated_size = allocated_size;
  s->alloc_handle = t.sampled_alloc_handle;
  s->access_hint = static_cast<hot_cold_t>(t.access_hint);
  s->token_id = t.token_id;
  s->access_allocated = t.cold_allocated ? Profile::Sample::Access::Cold
                                         : Profile::Sample::Access::Hot;
  s->depth = t.depth;
  s->allocation_time = t.allocation_time;

  s->span_start_address = t.span_start_address;
  s->guarded_status = t.guarded_status;
  s->type = t.allocation_type;

  static_assert(kMaxStackDepth <= Profile::Sample::kMaxStackDepth,
                "Profile stack size smaller than internal stack sizes");
  memcpy(s->stack, t.stack, sizeof(s->stack[0]) * s->depth);
}

void StackTraceTable::Iterate(
    absl::FunctionRef<void(const Profile::Sample&)> func) const {
  for (const Chunk* cur = chunks_; cur != nullptr; cur = cur->next) {
    const Profile::Sample* samples = ChunkSamples(cur);
    for (size_t i = 0; i < cur->count; ++i) {
      func(samples[i]);
    }
  }
}

}  // namespace tcmalloc_internal
}  // namespace tcmalloc
GOOGLE_MALLOC_SECTION_END

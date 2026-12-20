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
//
// Utility class for coalescing sampled stack traces.  Not thread-safe.

#ifndef TCMALLOC_STACK_TRACE_TABLE_H_
#define TCMALLOC_STACK_TRACE_TABLE_H_

#include <stddef.h>

#include <atomic>
#include <optional>

#include "absl/base/nullability.h"
#include "absl/base/thread_annotations.h"
#include "absl/functional/function_ref.h"
#include "absl/time/time.h"
#include "tcmalloc/common.h"
#include "tcmalloc/internal/config.h"
#include "tcmalloc/internal/logging.h"
#include "tcmalloc/malloc_extension.h"
#include "tcmalloc/metadata_object_allocator.h"

GOOGLE_MALLOC_SECTION_BEGIN
namespace tcmalloc {
namespace tcmalloc_internal {

class StackTraceTable final : public ProfileBase {
 public:
  explicit StackTraceTable(ProfileType type) ABSL_LOCKS_EXCLUDED(pageheap_lock);

  ~StackTraceTable() override ABSL_LOCKS_EXCLUDED(pageheap_lock);

  StackTraceTable(const StackTraceTable&) = delete;
  StackTraceTable& operator=(const StackTraceTable&) = delete;

  // base::Profile methods.
  void Iterate(
      absl::FunctionRef<void(const Profile::Sample&)> func) const override;

  [[nodiscard]] ProfileType Type() const override { return type_; }

  void SetStartTime(absl::Time start_time) { start_time_ = start_time; }
  [[nodiscard]] std::optional<absl::Time> StartTime() const override {
    return start_time_;
  }

  void SetDuration(absl::Duration duration) { duration_ = duration; }
  [[nodiscard]] absl::Duration Duration() const override { return duration_; }

  // Adds stack trace "t" of the sample to table with the given weight of the
  // sample. `sample_weight` is a floating point value used to calculate the
  // expected number of objects allocated (might be fractional considering
  // fragmentation) corresponding to a given sample.
  void AddTrace(double sample_weight, const StackTrace& t)
      ABSL_LOCKS_EXCLUDED(pageheap_lock);

  // Returns live and cumulative sample counts across all StackTraceTables.
  [[nodiscard]] static AllocatorStats GetStats();

  // For testing
  [[nodiscard]] int depth_total() const { return depth_total_; }

 private:
  friend class StackTraceTableTestPeer;

  struct Chunk {
    Chunk* absl_nullable next;
    size_t count;
    size_t capacity;
    size_t size;
  };

  static constexpr size_t kInitialChunkSize = 64 << 10;
  static constexpr size_t kMaxChunkSize = 2 << 20;
  static constexpr size_t kChunkHeaderSize =
      ((sizeof(Chunk) + alignof(Profile::Sample) - 1) /
       alignof(Profile::Sample)) *
      alignof(Profile::Sample);

  static_assert(kChunkHeaderSize >= sizeof(Chunk));
  static_assert(kChunkHeaderSize % alignof(Profile::Sample) == 0);
  static_assert(kInitialChunkSize >=
                kChunkHeaderSize + sizeof(Profile::Sample));
  static_assert(kMaxChunkSize >= kInitialChunkSize);

  [[nodiscard]] static Profile::Sample* absl_nonnull ChunkSamples(
      Chunk* absl_nonnull chunk) {
    return reinterpret_cast<Profile::Sample*>(reinterpret_cast<char*>(chunk) +
                                              kChunkHeaderSize);
  }
  [[nodiscard]] static const Profile::Sample* absl_nonnull ChunkSamples(
      const Chunk* absl_nonnull chunk) {
    return reinterpret_cast<const Profile::Sample*>(
        reinterpret_cast<const char*>(chunk) + kChunkHeaderSize);
  }

  [[nodiscard]] Chunk* absl_nonnull AllocateChunk();
  [[nodiscard]] Profile::Sample* absl_nonnull AllocateSample();

  static std::atomic<size_t> samples_in_use_;
  static std::atomic<size_t> samples_created_;

  ProfileType type_;
  absl::Duration duration_ = absl::ZeroDuration();
  absl::Time start_time_;
  int depth_total_;
  Chunk* absl_nullable chunks_;
};

}  // namespace tcmalloc_internal
}  // namespace tcmalloc
GOOGLE_MALLOC_SECTION_END

#endif  // TCMALLOC_STACK_TRACE_TABLE_H_

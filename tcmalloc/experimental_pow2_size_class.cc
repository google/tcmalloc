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

#include "absl/types/span.h"
#include "tcmalloc/common.h"
#include "tcmalloc/internal/config.h"
#include "tcmalloc/internal/size_class_info.h"

GOOGLE_MALLOC_SECTION_BEGIN
namespace tcmalloc {
namespace tcmalloc_internal {

// Columns in the following tables:
// - bytes: size of the size class
// - span_bytes: number of bytes per span
// - batch: preferred number of objects for transfers between caches
// - class: size class number
// - objs: number of objects per span
// - waste/fixed: fixed per-size-class overhead due to end-of-span fragmentation
//   and other factors. For instance, if we have a 96 byte size class, and use
//   a single 8KiB page, then we will hold 85 objects per span, and have 32
//   bytes left over. There is also a fixed component of 64 bytes of TCMalloc
//   metadata per span. Together, the fixed overhead would be wasted/allocated
//   = (32 + 64) / (8192 - 32) ~= 1.2%.
// - waste/sampling: overhead due to heap sampling
//   (rounding to page size, metadata).
// - waste/int.frag: overhead due to internal fragmentation (allocations that
//   were smaller than the size class). Does not take into account the rounding
//   to 8 or 16 bytes required for alignment.
// - inc: increment from the previous size class. This caps the internal
//   fragmentation overhead component based on mismatches between the number
//   of bytes requested and the number of bytes provided by the size class.
//   Together they sum to the total overhead; for instance if you asked for
//   a 50-byte allocation that rounds up to a 64-byte size class, the internal
//   fragmentation would be (64-50)/50 = 28%, and if waste were 22% it would
//   mean (on average) 25 bytes of overhead for allocations of that size.
// - used: average number of gigabytes used, per process, by allocations
//   landing in this size class.
// - delayed: allocations that were small enough to land in this size class,
//   but that got delayed due to alignment requirements. Keyed by alignment.
//   Allocations can be included in multiple lines if they skip multiple
//   size classes. Very small holdovers (<0.01 MiB) are not shown.

// clang-format off
#if defined(__cpp_aligned_new) && __STDCPP_DEFAULT_NEW_ALIGNMENT__ <= 8
#if TCMALLOC_PAGE_SHIFT == 13
static_assert(kMaxSize == 262144, "kMaxSize mismatch");
static constexpr SizeClassAssumptions Assumptions{
  .has_cold_classes = true,
  .span_size = 64,
  .sampling_interval = 2097152,
  .large_size = 1024,
  .large_size_alignment = 128,
};
static constexpr SizeClassInfo List[] = {
//                                          |           waste            |
//  bytes  span_bytes batch    class   objs | fixed   sampling  int.frag |     inc     used      delayed
  {     0,          0,    0},  //   0     0   0.00%      0.00%  ---------    0.00%  -----------  -------
  {     8,       8192,   32},  //   1  1024   0.78%      0.42%  ---------    0.00%  -----------  -------
  {    16,       8192,   32},  //   2   512   0.78%      0.42%  ---------  100.00%  -----------  -------
  {    32,       8192,   32},  //   3   256   0.78%      0.42%  ---------  100.00%  -----------  -------
  {    64,       8192,   32},  //   4   128   0.78%      0.42%  ---------  100.00%  -----------  -------
  {   128,       8192,   32},  //   5    64   0.78%      0.42%  ---------  100.00%  -----------  -------
  {   256,       8192,   32},  //   6    32   0.78%      0.41%  ---------  100.00%  -----------  -------
  {   512,       8192,   32},  //   7    16   0.78%      0.40%  ---------  100.00%  -----------  -------
  {  1024,       8192,   32},  //   8     8   0.78%      0.38%  ---------  100.00%  -----------  -------
  {  2048,       8192,   32},  //   9     4   0.78%      0.33%  ---------  100.00%  -----------  -------
  {  4096,       8192,   16},  //  10     2   0.78%      0.23%  ---------  100.00%  -----------  -------
  {  8192,       8192,    8},  //  11     1   0.78%      0.03%  ---------  100.00%  -----------  -------
  { 16384,      16384,    4},  //  12     1   0.39%      0.03%  ---------  100.00%  -----------  -------
  { 32768,      32768,    2},  //  13     1   0.20%      0.03%  ---------  100.00%  -----------  -------
  { 65536,      65536,    2},  //  14     1   0.10%      0.03%  ---------  100.00%  -----------  -------
  {131072,     131072,    2},  //  15     1   0.05%      0.03%  ---------  100.00%  -----------  -------
  {262144,     262144,    2},  //  16     1   0.02%      0.03%  ---------  100.00%  -----------  -------
};
#elif TCMALLOC_PAGE_SHIFT == 15
static_assert(kMaxSize == 262144, "kMaxSize mismatch");
static constexpr SizeClassAssumptions Assumptions{
  .has_cold_classes = true,
  .span_size = 64,
  .sampling_interval = 2097152,
  .large_size = 1024,
  .large_size_alignment = 128,
};
static constexpr SizeClassInfo List[] = {
//                                          |           waste            |
//  bytes  span_bytes batch    class   objs | fixed   sampling  int.frag |     inc     used      delayed
  {     0,          0,    0},  //   0     0   0.00%      0.00%  ---------    0.00%  -----------  -------
  {     8,      32768,   32},  //   1  4096   0.20%      1.60%  ---------    0.00%  -----------  -------
  {    16,      32768,   32},  //   2  2048   0.20%      1.60%  ---------  100.00%  -----------  -------
  {    32,      32768,   32},  //   3  1024   0.20%      1.59%  ---------  100.00%  -----------  -------
  {    64,      32768,   32},  //   4   512   0.20%      1.59%  ---------  100.00%  -----------  -------
  {   128,      32768,   32},  //   5   256   0.20%      1.59%  ---------  100.00%  -----------  -------
  {   256,      32768,   32},  //   6   128   0.20%      1.58%  ---------  100.00%  -----------  -------
  {   512,      32768,   32},  //   7    64   0.20%      1.57%  ---------  100.00%  -----------  -------
  {  1024,      32768,   32},  //   8    32   0.20%      1.55%  ---------  100.00%  -----------  -------
  {  2048,      32768,   32},  //   9    16   0.20%      1.50%  ---------  100.00%  -----------  -------
  {  4096,      32768,   16},  //  10     8   0.20%      1.40%  ---------  100.00%  -----------  -------
  {  8192,      32768,    8},  //  11     4   0.20%      1.21%  ---------  100.00%  -----------  -------
  { 16384,      32768,    4},  //  12     2   0.20%      0.81%  ---------  100.00%  -----------  -------
  { 32768,      32768,    2},  //  13     1   0.20%      0.03%  ---------  100.00%  -----------  -------
  { 65536,      65536,    2},  //  14     1   0.10%      0.03%  ---------  100.00%  -----------  -------
  {131072,     131072,    2},  //  15     1   0.05%      0.03%  ---------  100.00%  -----------  -------
  {262144,     262144,    2},  //  16     1   0.02%      0.03%  ---------  100.00%  -----------  -------
};
#elif TCMALLOC_PAGE_SHIFT == 18
static_assert(kMaxSize == 262144, "kMaxSize mismatch");
static constexpr SizeClassAssumptions Assumptions{
  .has_cold_classes = true,
  .span_size = 64,
  .sampling_interval = 2097152,
  .large_size = 1024,
  .large_size_alignment = 128,
};
static constexpr SizeClassInfo List[] = {
//                                          |           waste            |
//  bytes  span_bytes batch    class   objs | fixed   sampling  int.frag |     inc     used      delayed
  {     0,          0,    0},  //   0     0   0.00%      0.00%  ---------    0.00%  -----------  -------
  {     8,     262144,   32},  //   1 32768   0.02%     12.53%  ---------    0.00%  -----------  -------
  {    16,     262144,   32},  //   2 16384   0.02%     12.53%  ---------  100.00%  -----------  -------
  {    32,     262144,   32},  //   3  8192   0.02%     12.53%  ---------  100.00%  -----------  -------
  {    64,     262144,   32},  //   4  4096   0.02%     12.53%  ---------  100.00%  -----------  -------
  {   128,     262144,   32},  //   5  2048   0.02%     12.53%  ---------  100.00%  -----------  -------
  {   256,     262144,   32},  //   6  1024   0.02%     12.52%  ---------  100.00%  -----------  -------
  {   512,     262144,   32},  //   7   512   0.02%     12.51%  ---------  100.00%  -----------  -------
  {  1024,     262144,   32},  //   8   256   0.02%     12.48%  ---------  100.00%  -----------  -------
  {  2048,     262144,   32},  //   9   128   0.02%     12.44%  ---------  100.00%  -----------  -------
  {  4096,     262144,   16},  //  10    64   0.02%     12.34%  ---------  100.00%  -----------  -------
  {  8192,     262144,    8},  //  11    32   0.02%     12.14%  ---------  100.00%  -----------  -------
  { 16384,     262144,    4},  //  12    16   0.02%     11.75%  ---------  100.00%  -----------  -------
  { 32768,     262144,    2},  //  13     8   0.02%     10.97%  ---------  100.00%  -----------  -------
  { 65536,     262144,    2},  //  14     4   0.02%      9.41%  ---------  100.00%  -----------  -------
  {131072,     262144,    2},  //  15     2   0.02%      6.28%  ---------  100.00%  -----------  -------
  {262144,     262144,    2},  //  16     1   0.02%      0.03%  ---------  100.00%  -----------  -------
};
#elif TCMALLOC_PAGE_SHIFT == 12
static_assert(kMaxSize == 8192, "kMaxSize mismatch");
static constexpr SizeClassAssumptions Assumptions{
  .has_cold_classes = false,
  .span_size = 64,
  .sampling_interval = 2097152,
  .large_size = 1024,
  .large_size_alignment = 128,
};
static constexpr SizeClassInfo List[] = {
//                                          |           waste            |
//  bytes  span_bytes batch    class   objs | fixed   sampling  int.frag |     inc     used      delayed
  {     0,          0,    0},  //   0     0   0.00%      0.00%  ---------    0.00%  -----------  -------
  {     8,       4096,   32},  //   1   512   1.56%      0.23%  ---------    0.00%  -----------  -------
  {    16,       4096,   32},  //   2   256   1.56%      0.23%  ---------  100.00%  -----------  -------
  {    32,       4096,   32},  //   3   128   1.56%      0.23%  ---------  100.00%  -----------  -------
  {    64,       4096,   32},  //   4    64   1.56%      0.23%  ---------  100.00%  -----------  -------
  {   128,       4096,   32},  //   5    32   1.56%      0.22%  ---------  100.00%  -----------  -------
  {   256,       4096,   32},  //   6    16   1.56%      0.22%  ---------  100.00%  -----------  -------
  {   512,       4096,   32},  //   7     8   1.56%      0.20%  ---------  100.00%  -----------  -------
  {  1024,       8192,   32},  //   8     8   0.78%      0.18%  ---------  100.00%  -----------  -------
  {  2048,      16384,   32},  //   9     8   0.39%      0.13%  ---------  100.00%  -----------  -------
  {  4096,      16384,   16},  //  10     4   0.39%      0.03%  ---------  100.00%  -----------  -------
  {  8192,      16384,    8},  //  11     2   0.39%      0.03%  ---------  100.00%  -----------  -------
};
#else
#error "Unsupported TCMALLOC_PAGE_SHIFT value!"
#endif
#else
#if TCMALLOC_PAGE_SHIFT == 13
static_assert(kMaxSize == 262144, "kMaxSize mismatch");
static constexpr SizeClassAssumptions Assumptions{
  .has_cold_classes = true,
  .span_size = 64,
  .sampling_interval = 2097152,
  .large_size = 1024,
  .large_size_alignment = 128,
};
static constexpr SizeClassInfo List[] = {
//                                          |           waste            |
//  bytes  span_bytes batch    class   objs | fixed   sampling  int.frag |     inc     used      delayed
  {     0,          0,    0},  //   0     0   0.00%      0.00%  ---------    0.00%  -----------  -------
  {     8,       8192,   32},  //   1  1024   0.78%      0.42%  ---------    0.00%  -----------  -------
  {    16,       8192,   32},  //   2   512   0.78%      0.42%  ---------  100.00%  -----------  -------
  {    32,       8192,   32},  //   3   256   0.78%      0.42%  ---------  100.00%  -----------  -------
  {    64,       8192,   32},  //   4   128   0.78%      0.42%  ---------  100.00%  -----------  -------
  {   128,       8192,   32},  //   5    64   0.78%      0.42%  ---------  100.00%  -----------  -------
  {   256,       8192,   32},  //   6    32   0.78%      0.41%  ---------  100.00%  -----------  -------
  {   512,       8192,   32},  //   7    16   0.78%      0.40%  ---------  100.00%  -----------  -------
  {  1024,       8192,   32},  //   8     8   0.78%      0.38%  ---------  100.00%  -----------  -------
  {  2048,       8192,   32},  //   9     4   0.78%      0.33%  ---------  100.00%  -----------  -------
  {  4096,       8192,   16},  //  10     2   0.78%      0.23%  ---------  100.00%  -----------  -------
  {  8192,       8192,    8},  //  11     1   0.78%      0.03%  ---------  100.00%  -----------  -------
  { 16384,      16384,    4},  //  12     1   0.39%      0.03%  ---------  100.00%  -----------  -------
  { 32768,      32768,    2},  //  13     1   0.20%      0.03%  ---------  100.00%  -----------  -------
  { 65536,      65536,    2},  //  14     1   0.10%      0.03%  ---------  100.00%  -----------  -------
  {131072,     131072,    2},  //  15     1   0.05%      0.03%  ---------  100.00%  -----------  -------
  {262144,     262144,    2},  //  16     1   0.02%      0.03%  ---------  100.00%  -----------  -------
};
#elif TCMALLOC_PAGE_SHIFT == 15
static_assert(kMaxSize == 262144, "kMaxSize mismatch");
static constexpr SizeClassAssumptions Assumptions{
  .has_cold_classes = true,
  .span_size = 64,
  .sampling_interval = 2097152,
  .large_size = 1024,
  .large_size_alignment = 128,
};
static constexpr SizeClassInfo List[] = {
//                                          |           waste            |
//  bytes  span_bytes batch    class   objs | fixed   sampling  int.frag |     inc     used      delayed
  {     0,          0,    0},  //   0     0   0.00%      0.00%  ---------    0.00%  -----------  -------
  {     8,      32768,   32},  //   1  4096   0.20%      1.60%  ---------    0.00%  -----------  -------
  {    16,      32768,   32},  //   2  2048   0.20%      1.60%  ---------  100.00%  -----------  -------
  {    32,      32768,   32},  //   3  1024   0.20%      1.59%  ---------  100.00%  -----------  -------
  {    64,      32768,   32},  //   4   512   0.20%      1.59%  ---------  100.00%  -----------  -------
  {   128,      32768,   32},  //   5   256   0.20%      1.59%  ---------  100.00%  -----------  -------
  {   256,      32768,   32},  //   6   128   0.20%      1.58%  ---------  100.00%  -----------  -------
  {   512,      32768,   32},  //   7    64   0.20%      1.57%  ---------  100.00%  -----------  -------
  {  1024,      32768,   32},  //   8    32   0.20%      1.55%  ---------  100.00%  -----------  -------
  {  2048,      32768,   32},  //   9    16   0.20%      1.50%  ---------  100.00%  -----------  -------
  {  4096,      32768,   16},  //  10     8   0.20%      1.40%  ---------  100.00%  -----------  -------
  {  8192,      32768,    8},  //  11     4   0.20%      1.21%  ---------  100.00%  -----------  -------
  { 16384,      32768,    4},  //  12     2   0.20%      0.81%  ---------  100.00%  -----------  -------
  { 32768,      32768,    2},  //  13     1   0.20%      0.03%  ---------  100.00%  -----------  -------
  { 65536,      65536,    2},  //  14     1   0.10%      0.03%  ---------  100.00%  -----------  -------
  {131072,     131072,    2},  //  15     1   0.05%      0.03%  ---------  100.00%  -----------  -------
  {262144,     262144,    2},  //  16     1   0.02%      0.03%  ---------  100.00%  -----------  -------
};
#elif TCMALLOC_PAGE_SHIFT == 18
static_assert(kMaxSize == 262144, "kMaxSize mismatch");
static constexpr SizeClassAssumptions Assumptions{
  .has_cold_classes = true,
  .span_size = 64,
  .sampling_interval = 2097152,
  .large_size = 1024,
  .large_size_alignment = 128,
};
static constexpr SizeClassInfo List[] = {
//                                          |           waste            |
//  bytes  span_bytes batch    class   objs | fixed   sampling  int.frag |     inc     used      delayed
  {     0,          0,    0},  //   0     0   0.00%      0.00%  ---------    0.00%  -----------  -------
  {     8,     262144,   32},  //   1 32768   0.02%     12.53%  ---------    0.00%  -----------  -------
  {    16,     262144,   32},  //   2 16384   0.02%     12.53%  ---------  100.00%  -----------  -------
  {    32,     262144,   32},  //   3  8192   0.02%     12.53%  ---------  100.00%  -----------  -------
  {    64,     262144,   32},  //   4  4096   0.02%     12.53%  ---------  100.00%  -----------  -------
  {   128,     262144,   32},  //   5  2048   0.02%     12.53%  ---------  100.00%  -----------  -------
  {   256,     262144,   32},  //   6  1024   0.02%     12.52%  ---------  100.00%  -----------  -------
  {   512,     262144,   32},  //   7   512   0.02%     12.51%  ---------  100.00%  -----------  -------
  {  1024,     262144,   32},  //   8   256   0.02%     12.48%  ---------  100.00%  -----------  -------
  {  2048,     262144,   32},  //   9   128   0.02%     12.44%  ---------  100.00%  -----------  -------
  {  4096,     262144,   16},  //  10    64   0.02%     12.34%  ---------  100.00%  -----------  -------
  {  8192,     262144,    8},  //  11    32   0.02%     12.14%  ---------  100.00%  -----------  -------
  { 16384,     262144,    4},  //  12    16   0.02%     11.75%  ---------  100.00%  -----------  -------
  { 32768,     262144,    2},  //  13     8   0.02%     10.97%  ---------  100.00%  -----------  -------
  { 65536,     262144,    2},  //  14     4   0.02%      9.41%  ---------  100.00%  -----------  -------
  {131072,     262144,    2},  //  15     2   0.02%      6.28%  ---------  100.00%  -----------  -------
  {262144,     262144,    2},  //  16     1   0.02%      0.03%  ---------  100.00%  -----------  -------
};
#elif TCMALLOC_PAGE_SHIFT == 12
static_assert(kMaxSize == 8192, "kMaxSize mismatch");
static constexpr SizeClassAssumptions Assumptions{
  .has_cold_classes = false,
  .span_size = 64,
  .sampling_interval = 2097152,
  .large_size = 1024,
  .large_size_alignment = 128,
};
static constexpr SizeClassInfo List[] = {
//                                          |           waste            |
//  bytes  span_bytes batch    class   objs | fixed   sampling  int.frag |     inc     used      delayed
  {     0,          0,    0},  //   0     0   0.00%      0.00%  ---------    0.00%  -----------  -------
  {     8,       4096,   32},  //   1   512   1.56%      0.23%  ---------    0.00%  -----------  -------
  {    16,       4096,   32},  //   2   256   1.56%      0.23%  ---------  100.00%  -----------  -------
  {    32,       4096,   32},  //   3   128   1.56%      0.23%  ---------  100.00%  -----------  -------
  {    64,       4096,   32},  //   4    64   1.56%      0.23%  ---------  100.00%  -----------  -------
  {   128,       4096,   32},  //   5    32   1.56%      0.22%  ---------  100.00%  -----------  -------
  {   256,       4096,   32},  //   6    16   1.56%      0.22%  ---------  100.00%  -----------  -------
  {   512,       4096,   32},  //   7     8   1.56%      0.20%  ---------  100.00%  -----------  -------
  {  1024,       8192,   32},  //   8     8   0.78%      0.18%  ---------  100.00%  -----------  -------
  {  2048,      16384,   32},  //   9     8   0.39%      0.13%  ---------  100.00%  -----------  -------
  {  4096,      16384,   16},  //  10     4   0.39%      0.03%  ---------  100.00%  -----------  -------
  {  8192,      16384,    8},  //  11     2   0.39%      0.03%  ---------  100.00%  -----------  -------
};
#else
#error "Unsupported TCMALLOC_PAGE_SHIFT value!"
#endif
#endif
// clang-format on

static_assert(sizeof(List) / sizeof(List[0]) <= kNumBaseClasses);
extern constexpr SizeClasses kExperimentalPow2SizeClasses{List, Assumptions};

// clang-format off
static_assert(SizeClassesAreDivisibleByPageSize(
    kExperimentalPow2SizeClasses.classes, Bytes(kPageSize)),
    "size classes must be divisible by page size");
// clang-format on

}  // namespace tcmalloc_internal
}  // namespace tcmalloc
GOOGLE_MALLOC_SECTION_END

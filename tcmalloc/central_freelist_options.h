// Copyright 2026 The TCMalloc Authors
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

#ifndef TCMALLOC_CENTRAL_FREELIST_OPTIONS_H_
#define TCMALLOC_CENTRAL_FREELIST_OPTIONS_H_

#include <cstddef>

#include "tcmalloc/internal/config.h"

GOOGLE_MALLOC_SECTION_BEGIN
namespace tcmalloc::tcmalloc_internal::central_freelist_internal {

// Specifies the threshold for number of objects per span. The threshold is
// used to consider a span sparsely- vs. densely-accessed.
static constexpr size_t kFewObjectsAllocMaxLimit = 16;

// Whether CentralFreeList also prioritizes spans by the occupancy of the
// hugepage they reside on.
enum class CflHugepageOccupancyPrioritization : bool {
  kDisabled = false,
  kEnabled = true
};

// Whether background actions may MADV_DONTNEED completely free hardware pages
// within stranded bitmap-backed CentralFreeList spans.
enum class CflSubspanSubrelease : bool {
  kDisabled = false,
  kEnabled = true,
};

}  // namespace tcmalloc::tcmalloc_internal::central_freelist_internal
GOOGLE_MALLOC_SECTION_END

#endif  // TCMALLOC_CENTRAL_FREELIST_OPTIONS_H_

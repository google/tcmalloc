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

#ifndef TCMALLOC_INTERNAL_PAUSE_H_
#define TCMALLOC_INTERNAL_PAUSE_H_

namespace tcmalloc {
namespace tcmalloc_internal {

// A function to use when spin-waiting for something.
// Note that the time each call takes is CPU-dependent.
inline void PauseCPU() {
#if defined(__x86_64__)
  __asm__ __volatile__("pause\n");
#elif defined(__aarch64__)
  __asm__ __volatile__("yield\n");
#endif
}

}  // namespace tcmalloc_internal
}  // namespace tcmalloc

#endif  // TCMALLOC_INTERNAL_PAUSE_H_

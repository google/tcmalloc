// Copyright 2023 The TCMalloc Authors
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

// /proc/self/pageflags is not available without kernel patches such as
// https://patchwork.kernel.org/project/linux-mm/patch/20211028205854.830200-1-almasrymina@google.com/
// The pageflags that we look at are subject to change.

#ifndef TCMALLOC_INTERNAL_PAGEFLAGS_H_
#define TCMALLOC_INTERNAL_PAGEFLAGS_H_

#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <unistd.h>

#include <optional>

#include "absl/status/status.h"
#include "tcmalloc/internal/config.h"
#include "tcmalloc/internal/page_size.h"
#include "tcmalloc/internal/range_tracker.h"

GOOGLE_MALLOC_SECTION_BEGIN
namespace tcmalloc {
namespace tcmalloc_internal {

struct PageStats {
  size_t bytes_stale = 0;
  // Number of mlocked bytes (KPF_MLOCKED); counts mlocked pages only and
  // excludes non-mlocked unevictable pages.
  size_t bytes_locked = 0;
  // Number of bytes on pages marked KPF_INCOMPRESSIBLE in /proc/self/pageflags
  // (set by kernels when a page is rejected by in-memory swap compression; 0 on
  // kernels without this flag). Distinct from userspace compressibility and
  // zero-byte estimates computed by CompressionAnalyzer.
  size_t bytes_incompressible = 0;
  // The number of seconds that must elapse (at minimum) for a page to be
  // considered "stale". 0 indicates that kstaled is disabled or we weren't
  // able to read from the scan_seconds sysfs control. (See b/111239799
  // regarding machines that disable kstaled).
  //
  // This isn't set if bytes_stale is zero because there are no bytes
  // that it would refer to, and Get(nullptr, 0) will return an all-zero
  // object as expected.
  uint64_t stale_scan_seconds = 0;

  // This is currently used only by tests. It'll be good to convert this to
  // C++20 "= default" when we increase the baseline compiler requirement.
  bool operator==(const PageStats& rhs) const {
    return bytes_stale == rhs.bytes_stale && bytes_locked == rhs.bytes_locked &&
           bytes_incompressible == rhs.bytes_incompressible &&
           stale_scan_seconds == rhs.stale_scan_seconds;
  }

  bool operator!=(const PageStats& rhs) const { return !(*this == rhs); }
};

// Base pageflags class that may be mocked for testing.
class PageFlagsBase {
 public:
  PageFlagsBase() = default;
  virtual ~PageFlagsBase() = default;
  PageFlagsBase(const PageFlagsBase&) = delete;
  PageFlagsBase(PageFlagsBase&&) = delete;
  PageFlagsBase& operator=(const PageFlagsBase&) = delete;
  PageFlagsBase& operator=(PageFlagsBase&&) = delete;
  [[nodiscard]] virtual std::optional<bool> IsHugepageBacked(
      const void* addr) = 0;
  [[nodiscard]] virtual std::optional<PageStats> Get(const void* addr,
                                                     size_t size) = 0;

  struct PageFlagsBitmaps {
    ResidencyBitmap stale;
    ResidencyBitmap locked;
    ResidencyBitmap incompressible;
    uint64_t stale_scan_seconds = 0;
    absl::StatusCode status = absl::StatusCode::kOk;
  };

  [[nodiscard]] virtual PageFlagsBitmaps GetSinglePageBitmaps(
      const void* addr) = 0;
};

// PageFlags offers a look at kernel page flags to identify pieces of memory as
// stale. This class is very similar to Residency but has some substantial
// differences to be hugepage aware.
//
// Specifically, if a page is huge, KPF_STALE is set only on the head native
// page of a hugepage and means that the entire hugepage is stale. Thus, when
// encountering tail pages, we must rewind to find the head page to get the
// information related to them. Native pages have KPF_STALE set as normal; no
// special handling needs to be done for them.
class PageFlags final : public PageFlagsBase {
 public:
  // This class keeps an open file handle to procfs. Destroy the object to
  // reclaim it.
  PageFlags();
  ~PageFlags() override;

  static void operator delete(void*) { __builtin_trap(); }

  // Query a span of memory starting from `addr` for `size` bytes. The memory
  // span must consist of only native-size pages and THP hugepages; the behavior
  // is undefined if we encounter other hugepages (such as hugetlbfs). We try to
  // bail out if we find hugetlbfs immediately, but in esoteric cases like a
  // hugetlbfs in the middle of another mapping, this won't work.
  //
  // We use std::optional for return value as std::optional guarantees that no
  // dynamic memory allocation would happen.  In contrast, absl::StatusOr may
  // dynamically allocate memory when needed.  Using std::optional allows us to
  // use the function in places where memory allocation is prohibited.
  [[nodiscard]] std::optional<PageStats> Get(const void* addr,
                                             size_t size) override;
  [[nodiscard]] PageFlagsBitmaps GetSinglePageBitmaps(
      const void* addr) override;
  [[nodiscard]] std::optional<bool> IsHugepageBacked(const void* addr) override;

 private:
  // Returns the offset in the pageflags file for the given virtual address.
  [[nodiscard]] off_t GetOffset(uintptr_t vaddr) const;

  // Tries to read staleness information about the page that contains vaddr.
  // Reads the head page if vaddr is a tail hugepage.
  [[nodiscard]] absl::StatusCode MaybeReadOne(uintptr_t vaddr, uint64_t& flags,
                                              bool& is_huge);

  // Number of pageflags entries in one hugepage-aligned window.
  [[nodiscard]] size_t EntriesPerWindow() const;

  // Reads the pageflags entries [first, last) of the hugepage-aligned window
  // starting at `window_start` into buf_[first, last). Returns false if the
  // read failed.
  [[nodiscard]] bool LoadWindow(uintptr_t window_start, size_t first,
                                size_t last);

  // Returns the index in buf_ of the compound head page for the page at index
  // `i`, walking backwards over tail pages and over the native or unbacked
  // holes of a deferred-split THP, or -1 if no head page precedes `i` in the
  // loaded window. buf_[0, i] must be loaded.
  [[nodiscard]] int FindHead(int i) const;

  static constexpr const char* kKstaledScanSeconds =
      "/sys/kernel/mm/kstaled/scan_seconds";
  [[nodiscard]] uint64_t MaybeReadStaleScanSeconds(
      const char* filename = kKstaledScanSeconds);

  // For testing.
  friend class PageFlagsFriend;
  explicit PageFlags(const char* alternate_filename);

  // Size of the buffer used to gather results.
  static constexpr int kBufferLength = 4096;
  static constexpr int kPagemapEntrySize = 8;
  static constexpr int kEntriesInBuf = kBufferLength / kPagemapEntrySize;

  const size_t kHardwarePageSize = GetPageSize();
  // THP folios never straddle a PMD (2 MiB) boundary, so a 2 MiB-aligned
  // window always contains the head page of any tail page inside it. buf_
  // holds the entries of one such window.
  static constexpr int kHugePageSize = (2 << 20);
  static constexpr uintptr_t kHugePageMask = ~(kHugePageSize - 1);

  uint64_t buf_[kEntriesInBuf];
  // Information about the previous head page. For any future-encountered tail
  // pages, we use the information from this page to determine staleness of the
  // tail page.
  uint64_t last_head_read_ = -1;
  // Scan seconds. If zero, unknown / disabled.
  uint64_t cached_scan_seconds_ = 0;
  const int fd_;
};

}  // namespace tcmalloc_internal
}  // namespace tcmalloc
GOOGLE_MALLOC_SECTION_END

#endif  // TCMALLOC_INTERNAL_PAGEFLAGS_H_

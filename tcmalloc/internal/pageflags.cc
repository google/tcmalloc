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

#include "tcmalloc/internal/pageflags.h"

#include <fcntl.h>
#include <linux/kernel-page-flags.h>
#include <stddef.h>
#include <sys/types.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <optional>

#include "absl/base/optimization.h"
#include "absl/cleanup/cleanup.h"
#include "absl/status/status.h"
#include "absl/strings/numbers.h"
#include "tcmalloc/internal/config.h"
#include "tcmalloc/internal/is_aligned_to.h"
#include "tcmalloc/internal/logging.h"
#include "tcmalloc/internal/util.h"

GOOGLE_MALLOC_SECTION_BEGIN
namespace tcmalloc {
namespace tcmalloc_internal {
namespace {
// From include/uapi/linux/kernel-page-flags.h
#define KPF_COMPOUND_HEAD 15
#define KPF_COMPOUND_TAIL 16
#define KPF_THP 22

#ifndef KPF_HUGE
#define KPF_HUGE 17
#endif

#ifndef KPF_MLOCKED
#define KPF_MLOCKED 33
#endif
#define KPF_STALE 44
#ifndef KPF_INCOMPRESSIBLE
// Set by kernels that track pages rejected by in-memory swap compression.
#define KPF_INCOMPRESSIBLE 47
#endif

// If a page is Head or Tail it is a compound page. It cannot be both, but it
// can be neither, in which case it's just a native page and no special handling
// needs to be done.
constexpr bool PageHead(uint64_t flags) {
  constexpr uint64_t kPageHead{uint64_t{1} << KPF_COMPOUND_HEAD};
  return (flags & kPageHead) == kPageHead;
}
constexpr bool PageTail(uint64_t flags) {
  constexpr uint64_t kPageTail{uint64_t{1} << KPF_COMPOUND_TAIL};
  return (flags & kPageTail) == kPageTail;
}
constexpr bool PageThp(uint64_t flags) {
  constexpr uint64_t kPageThp{uint64_t{1} << KPF_THP};
  return (flags & kPageThp) == kPageThp;
}
constexpr bool PageHugetlbfs(uint64_t flags) {
  constexpr uint64_t kPageHuge{uint64_t{1} << KPF_HUGE};
  return (flags & kPageHuge) == kPageHuge;
}
constexpr bool IsHugepage(uint64_t flags) {
  return PageThp(flags) || PageHugetlbfs(flags);
}
constexpr bool PageStale(uint64_t flags) {
  constexpr uint64_t kPageStale{uint64_t{1} << KPF_STALE};
  return (flags & kPageStale) == kPageStale;
}
constexpr bool PageLocked(uint64_t flags) {
  constexpr uint64_t kPageMlocked{uint64_t{1} << KPF_MLOCKED};
  // Counts mlocked pages only (KPF_MLOCKED). KPF_LOCKED is the short-lived
  // page-level buffer lock, not mlock, and KPF_UNEVICTABLE is also set on
  // non-mlocked unevictable pages (such as pages rejected by in-memory swap
  // compression).
  return (flags & kPageMlocked) == kPageMlocked;
}
constexpr bool PageIncompressible(uint64_t flags) {
  constexpr uint64_t kPageIncompressible{uint64_t{1} << KPF_INCOMPRESSIBLE};
  return (flags & kPageIncompressible) == kPageIncompressible;
}

void MaybeAddToStats(PageStats& stats, const uint64_t flags,
                     const size_t delta) {
  if (PageStale(flags)) stats.bytes_stale += delta;
  if (PageLocked(flags)) stats.bytes_locked += delta;
  if (PageIncompressible(flags)) stats.bytes_incompressible += delta;
}

// Updates a contiguous run of set bits in `bitmap` at page index `i`.
// `cond` indicates whether page `i` has the flag set; `run_start` tracks the
// start index of the current contiguous run of set pages (or -1 if not in a
// run) and is flushed to `bitmap` via `SetRange` when `cond` becomes false.
void UpdateBitmapRun(bool cond, int i, int& run_start,
                     ResidencyBitmap& bitmap) {
  if (cond) {
    if (run_start == -1) {
      run_start = i;
    }
  } else if (run_start != -1) {
    bitmap.SetRange(run_start, i - run_start);
    run_start = -1;
  }
}

}  // namespace

PageFlags::PageFlags()
    : fd_(signal_safe_open("/proc/self/pageflags", O_RDONLY | O_CLOEXEC)) {}

PageFlags::PageFlags(const char* const alternate_filename)
    : fd_(signal_safe_open(alternate_filename, O_RDONLY | O_CLOEXEC)) {
  if (fd_ == -1) {
    TC_LOG("Could not open %s (errno %d)", alternate_filename, errno);
  }
}

PageFlags::~PageFlags() {
  if (fd_ >= 0) {
    signal_safe_close(fd_);
  }
}

off_t PageFlags::GetOffset(const uintptr_t vaddr) const {
  TC_ASSERT_EQ(vaddr % kHardwarePageSize, 0);
  return static_cast<off_t>(vaddr / kHardwarePageSize * kPagemapEntrySize);
}

size_t PageFlags::EntriesPerWindow() const {
  // Linux base page sizes are powers of two no larger than 64 KiB, so a 2 MiB
  // window always holds a whole number of them that fits in buf_.
  TC_ASSERT_EQ(kHugePageSize % kHardwarePageSize, 0);
  const size_t entries = kHugePageSize / kHardwarePageSize;
  TC_ASSERT_LE(entries, kEntriesInBuf);
  return entries;
}

bool PageFlags::LoadWindow(uintptr_t window_start, size_t first, size_t last) {
  TC_ASSERT(IsAlignedTo(window_start, kHugePageSize));
  TC_ASSERT_LT(first, last);
  TC_ASSERT_LE(last, EntriesPerWindow());
  const size_t to_read = kPagemapEntrySize * (last - first);
  if (signal_safe_pread(fd_, reinterpret_cast<char*>(buf_ + first), to_read,
                        GetOffset(window_start + first * kHardwarePageSize),
                        /*bytes_read=*/nullptr) != to_read) {
    return false;
  }
  return true;
}

int PageFlags::FindHead(int i) const {
  // Walk backwards to the nearest head page.  Pages between the head and `i`
  // may be tails of the same folio, or unbacked/native pages of a
  // deferred-split THP whose remaining tails still belong to that head.
  // /proc/self/pageflags does not expose the folio order, so the nearest
  // preceding head is the best available attribution.
  for (; i >= 0; --i) {
    if (PageHead(buf_[i])) return i;
  }
  return -1;
}

absl::StatusCode PageFlags::MaybeReadOne(uintptr_t vaddr, uint64_t& flags,
                                         bool& is_huge) {
  static_assert(sizeof(flags) == kPagemapEntrySize);
  if (signal_safe_pread(fd_, reinterpret_cast<char*>(&flags), kPagemapEntrySize,
                        GetOffset(vaddr),
                        /*bytes_read=*/nullptr) != kPagemapEntrySize) {
    return absl::StatusCode::kUnavailable;
  }

  if (ABSL_PREDICT_FALSE((PageHead(flags) || PageTail(flags)) &&
                         !PageThp(flags))) {
    TC_LOG("PageFlags asked for information on non-THP hugepage??");
    return absl::StatusCode::kFailedPrecondition;
  }

  if (PageTail(flags)) {
    if (signal_safe_pread(fd_, reinterpret_cast<char*>(&flags),
                          kPagemapEntrySize, GetOffset(vaddr & kHugePageMask),
                          /*bytes_read=*/nullptr) != kPagemapEntrySize) {
      return absl::StatusCode::kUnavailable;
    }
    if (ABSL_PREDICT_FALSE(!PageHead(flags) || !PageThp(flags))) {
      TC_LOG("Somehow still at tail page even after seeking?");
      return absl::StatusCode::kFailedPrecondition;
    }
    // NOMUTANTS--Efficiency improvement that's not visible
    is_huge = true;
  } else {
    // The current page is not a tail page, but it could still be the very first
    // page of a hugepage. If this is the case, also plumb the information
    // upward so we don't waste time re-reading the next 511 tail pages.
    // NOMUTANTS--Efficiency improvement that's not visible
    is_huge = PageHead(flags);
  }

  return absl::StatusCode::kOk;
}

std::optional<bool> PageFlags::IsHugepageBacked(const void* const addr) {
  if (fd_ < 0) {
    return std::nullopt;
  }

  uint64_t flags = 0;
  uintptr_t uaddr = reinterpret_cast<uintptr_t>(addr);
  // Round address down to get the start of the first page that has any bytes
  // corresponding to the span [addr, addr+size).
  uintptr_t basePage = uaddr & ~(kHardwarePageSize - 1);
  // Read entry
  static_assert(sizeof(flags) == kPagemapEntrySize);
  if (signal_safe_pread(fd_, reinterpret_cast<char*>(&flags), kPagemapEntrySize,
                        GetOffset(basePage),
                        /*bytes_read=*/nullptr) != kPagemapEntrySize) {
    return std::nullopt;
  }
  // pass entry to check if its hugepage backed.
  return IsHugepage(flags);
}

std::optional<PageStats> PageFlags::Get(const void* const addr,
                                        const size_t size) {
  if (fd_ < 0) {
    return std::nullopt;
  }
  last_head_read_ = -1;

  PageStats ret;
  if (size == 0) return ret;

  const uintptr_t uaddr = reinterpret_cast<uintptr_t>(addr);
  const uintptr_t uend = uaddr + size;
  // Round address down to get the start of the first page that has any bytes
  // corresponding to the span [addr, addr+size).
  uintptr_t vaddr = uaddr & ~(kHardwarePageSize - 1);
  // Round end address up to get the start of the first page that does not
  // have any bytes corresponding to the span [addr, addr+size).
  // The span is a subset of [vaddr, endPage).
  const uintptr_t endPage =
      (uend + kHardwarePageSize - 1) & ~(kHardwarePageSize - 1);

  int64_t remainingPages = (endPage - vaddr) / kHardwarePageSize;
  while (remainingPages > 0) {
    const size_t batch_size = std::min<int64_t>(kEntriesInBuf, remainingPages);
    const size_t to_read = kPagemapEntrySize * batch_size;
    if (signal_safe_pread(fd_, reinterpret_cast<char*>(buf_), to_read,
                          GetOffset(vaddr),
                          /*bytes_read=*/nullptr) != to_read) {
      return std::nullopt;
    }
    for (size_t i = 0; i < batch_size; ++i, vaddr += kHardwarePageSize) {
      if (IsAlignedTo(vaddr, kHugePageSize)) {
        last_head_read_ = -1;
      }
      uint64_t flags = buf_[i];
      if (ABSL_PREDICT_FALSE((PageHead(flags) || PageTail(flags)) &&
                             !PageThp(flags))) {
        // TODO(b/127849243): Support non-THP hugepages.
        return std::nullopt;
      }
      if (PageHead(flags)) {
        last_head_read_ = flags;
      } else if (PageTail(flags)) {
        // A tail page's flags are only on the compound head page, which we may
        // not have read yet (either because the span starts on a tail page or
        // because earlier pages in a deferred-split THP were unbacked/native).
        // Simplifying to four native pages per hugepage to make the diagram
        // fit, an entire hugepage looks like (where X is the span of interest):
        // .                     vaddr & kHugePageMask (head page)
        //      .                vaddr
        // [....|..XX|XXXX|XXXX]
        //  ^^^^^^^              some other stale object(s)
        if (ABSL_PREDICT_FALSE(last_head_read_ == -1)) {
          bool is_huge = false;
          if (MaybeReadOne(vaddr & kHugePageMask, last_head_read_, is_huge) !=
                  absl::StatusCode::kOk ||
              ABSL_PREDICT_FALSE(!is_huge)) {
            return std::nullopt;
          }
        }
        flags = last_head_read_;
      }
      // Intersect [uaddr, uend) (where X is the span of interest) with each
      // page [vaddr, vaddr + kHardwarePageSize) (delimited by |) to get
      // [max(uaddr, vaddr), min(uend, vaddr + kHardwarePageSize)):
      //         .         .           . .       uaddr, uend
      // [....|..XX|XXXX|XX..]   or   [.XX.]
      //         ^^ ^^^^ ^^            ^^        page_bytes
      const size_t page_bytes =
          std::min(uend, vaddr + kHardwarePageSize) - std::max(uaddr, vaddr);
      MaybeAddToStats(ret, flags, page_bytes);
    }
    remainingPages -= batch_size;
  }

  if (ret.bytes_stale > 0) {
    ret.stale_scan_seconds = MaybeReadStaleScanSeconds();
  }
  return ret;
}
PageFlagsBase::PageFlagsBitmaps PageFlags::GetSinglePageBitmaps(
    const void* addr) {
  PageFlagsBitmaps ret;
  uintptr_t currPage = reinterpret_cast<uintptr_t>(addr);
  if (!IsAlignedTo(currPage, kHugePageSize)) {
    TC_LOG("Address is not hugepage aligned");
    ret.status = absl::StatusCode::kFailedPrecondition;
    return ret;
  }

  if (fd_ < 0) {
    ret.status = absl::StatusCode::kUnavailable;
    return ret;
  }

  const size_t kHardwarePagesInHugePage = EntriesPerWindow();
  if (!LoadWindow(currPage, 0, kHardwarePagesInHugePage)) {
    TC_LOG("Could not read from pageflags file");
    ret.status = absl::StatusCode::kUnavailable;
    return ret;
  }

  // Index of the most recent head page; tail pages take their flags from it.
  int head = -1;
  int stale_start = -1;
  int locked_start = -1;
  int incompressible_start = -1;
  for (int i = 0; i < kHardwarePagesInHugePage; ++i) {
    uint64_t flags = buf_[i];

    if (PageHead(flags)) {
      head = i;
    } else if (PageTail(flags)) {
      if (ABSL_PREDICT_FALSE(head < 0)) {
        ret.status = absl::StatusCode::kFailedPrecondition;
        return ret;
      }
      flags = buf_[head];
    }

    UpdateBitmapRun(PageStale(flags), i, stale_start, ret.stale);
    UpdateBitmapRun(PageLocked(flags), i, locked_start, ret.locked);
    UpdateBitmapRun(PageIncompressible(flags), i, incompressible_start,
                    ret.incompressible);
  }
  UpdateBitmapRun(/*cond=*/false, kHardwarePagesInHugePage, stale_start,
                  ret.stale);
  UpdateBitmapRun(/*cond=*/false, kHardwarePagesInHugePage, locked_start,
                  ret.locked);
  UpdateBitmapRun(/*cond=*/false, kHardwarePagesInHugePage,
                  incompressible_start, ret.incompressible);

  if (!ret.stale.IsZero()) {
    ret.stale_scan_seconds = MaybeReadStaleScanSeconds();
  }

  ret.status = absl::StatusCode::kOk;
  return ret;
}

uint64_t PageFlags::MaybeReadStaleScanSeconds(const char* filename) {
  if (cached_scan_seconds_ != 0) return cached_scan_seconds_;

  int fd = signal_safe_open(filename, O_RDONLY | O_CLOEXEC);
  if (fd == -1) {
    TC_LOG("could not open %s (errno %d)", filename, errno);
    return 0;
  }
  absl::Cleanup closer([fd] { signal_safe_close(fd); });
  char buf[32];
  int read = signal_safe_read(fd, buf, 32, /*bytes_read=*/nullptr);
  if (read == -1) {
    TC_LOG("could not read %s (errno %d)", filename, errno);
    return 0;
  }
  if (read >= 32) {
    buf[31] = '\0';
    TC_LOG("read nonsense from %s (%s)", filename, buf);
    return 0;
  }
  buf[read] = '\0';
  if (!absl::SimpleAtoi(buf, &cached_scan_seconds_)) {
    TC_LOG("read nonsense from %s (%s)", filename, buf);
    cached_scan_seconds_ = 0;
  }

  return cached_scan_seconds_;
}

}  // namespace tcmalloc_internal
}  // namespace tcmalloc
GOOGLE_MALLOC_SECTION_END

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

#ifndef TCMALLOC_HUGE_PAGE_SUBRELEASE_H_
#define TCMALLOC_HUGE_PAGE_SUBRELEASE_H_

#include <stddef.h>
#include <stdint.h>

#include <algorithm>
#include <limits>

#include "absl/base/optimization.h"
#include "absl/strings/string_view.h"
#include "absl/time/time.h"
#include "tcmalloc/common.h"
#include "tcmalloc/huge_pages.h"
#include "tcmalloc/internal/clock.h"
#include "tcmalloc/internal/config.h"
#include "tcmalloc/internal/logging.h"
#include "tcmalloc/internal/timeseries_tracker.h"
#include "tcmalloc/pages.h"

GOOGLE_MALLOC_SECTION_BEGIN
namespace tcmalloc {
namespace tcmalloc_internal {

// This and the following classes implement the adaptive hugepage subrelease
// mechanism and realized fragmentation metric described in "Adaptive Hugepage
// Subrelease for Non-moving Memory Allocators in Warehouse-Scale Computers"
// (ISMM 2021).

// Tracks correctness of skipped subrelease decisions over time.
template <size_t kSlots = 16>
class SkippedSubreleaseCorrectnessTracker {
 public:
  struct SkippedSubreleaseDecision {
    Length pages;  // Number of pages we skipped subreleasing.
    size_t count;  // Number of times we skipped a subrelease.

    SkippedSubreleaseDecision() : pages(0), count(0) {}
    explicit SkippedSubreleaseDecision(Length pages) : pages(pages), count(1) {}
    explicit SkippedSubreleaseDecision(Length pages, size_t count)
        : pages(pages), count(count) {}

    SkippedSubreleaseDecision& operator+=(SkippedSubreleaseDecision rhs) {
      pages += rhs.pages;
      count += rhs.count;
      return *this;
    }

    [[nodiscard]] static SkippedSubreleaseDecision Zero() {
      return SkippedSubreleaseDecision();
    }
  };

  explicit constexpr SkippedSubreleaseCorrectnessTracker(
      Clock clock, absl::Duration w, absl::Duration correctness_interval)
      : correctness_window_ns_(
            absl::ToInt64Nanoseconds(correctness_interval + w / kSlots)),
        last_confirmed_peak_(0),
        tracker_(clock, w / kSlots) {}

  // Not copyable or movable
  SkippedSubreleaseCorrectnessTracker(
      const SkippedSubreleaseCorrectnessTracker&) = delete;
  SkippedSubreleaseCorrectnessTracker& operator=(
      const SkippedSubreleaseCorrectnessTracker&) = delete;

  void ReportSkippedSubreleasePages(Length skipped_pages, Length peak_pages) {
    total_skipped_ += SkippedSubreleaseDecision(skipped_pages);
    pending_skipped_ += SkippedSubreleaseDecision(skipped_pages);

    SkippedSubreleaseUpdate update;
    update.decision = SkippedSubreleaseDecision(skipped_pages);
    update.num_pages_at_decision = peak_pages;
    tracker_.Report(update);
  }

  void ReportUpdatedPeak(Length current_peak, int64_t now) {
    // Record this peak for the current epoch (so we don't double-count correct
    // predictions later) and advance the tracker.
    SkippedSubreleaseUpdate update;
    update.confirmed_peak = current_peak;
    if (tracker_.Report(update, now)) {
      // Also keep track of the largest peak we have confirmed this epoch.
      last_confirmed_peak_ = Length(0);
    }

    // Recompute currently pending decisions.
    pending_skipped_ = SkippedSubreleaseDecision::Zero();

    Length largest_peak_already_confirmed = last_confirmed_peak_;
    // Going through all subrelease decisions recorded in the last
    // correctness_interval_ (inclusive) to see if they can
    // be marked correct by the new peak.
    tracker_.IterBackwards(
        [&](size_t offset, size_t epoch_delta,
            const SkippedSubreleaseEntry& e) {
          // Do not clear any decisions in the current epoch.
          if (offset == 0) {
            return;
          }

          if (e.decisions.count > 0 &&
              e.max_num_pages_at_decision > largest_peak_already_confirmed) {
            if (e.max_num_pages_at_decision <= current_peak) {
              // We can confirm a subrelease decision as correct and it had not
              // been confirmed correct by an earlier peak yet.
              correctly_skipped_ += e.decisions;
            } else {
              pending_skipped_ += e.decisions;
            }
          }

          // Did we clear any earlier decisions based on a peak in this epoch?
          // Keep track of the peak, so we do not clear them again.
          largest_peak_already_confirmed =
              std::max(largest_peak_already_confirmed, e.max_confirmed_peak);
        },
        absl::Nanoseconds(correctness_window_ns_));

    last_confirmed_peak_ = std::max(last_confirmed_peak_, current_peak);
  }

  [[nodiscard]] SkippedSubreleaseDecision total_skipped() const {
    return total_skipped_;
  }

  [[nodiscard]] SkippedSubreleaseDecision correctly_skipped() const {
    return correctly_skipped_;
  }

  [[nodiscard]] SkippedSubreleaseDecision pending_skipped() const {
    return pending_skipped_;
  }

 private:
  struct SkippedSubreleaseUpdate {
    // A subrelease decision that was made at this time step: How much did we
    // decide not to release?
    SkippedSubreleaseDecision decision;

    // What does our future demand have to be for this to be correct? If there
    // were multiple subrelease decisions in the same epoch, use the max.
    Length num_pages_at_decision;

    // At this time step, we confirmed a demand peak at this level, which means
    // all subrelease decisions in earlier time steps that had peak_demand_pages
    // <= this confirmed_peak were confirmed correct and don't need to be
    // considered again in the future.
    Length confirmed_peak;
  };

  struct SkippedSubreleaseEntry {
    SkippedSubreleaseDecision decisions = SkippedSubreleaseDecision::Zero();
    Length max_num_pages_at_decision;
    Length max_confirmed_peak;

    [[nodiscard]] static SkippedSubreleaseEntry Nil() {
      return SkippedSubreleaseEntry();
    }

    void Report(SkippedSubreleaseUpdate e) {
      decisions += e.decision;
      max_num_pages_at_decision =
          std::max(max_num_pages_at_decision, e.num_pages_at_decision);
      max_confirmed_peak = std::max(max_confirmed_peak, e.confirmed_peak);
    }
  };

  const int64_t correctness_window_ns_;

  // The largest peak we processed this epoch. This is required to avoid us
  // double-counting correctly predicted decisions.
  Length last_confirmed_peak_;

  SkippedSubreleaseDecision total_skipped_;
  SkippedSubreleaseDecision correctly_skipped_;
  SkippedSubreleaseDecision pending_skipped_;

  TimeSeriesTracker<SkippedSubreleaseEntry, SkippedSubreleaseUpdate, kSlots>
      tracker_;
};

struct SkipSubreleaseIntervals {
  // Interval that locates recent demand peak.
  absl::Duration peak_interval;
  // Interval that locates recent short-term demand fluctuation.
  absl::Duration short_interval;
  // Interval that locates recent long-term demand trend.
  absl::Duration long_interval;
  // Checks if the peak interval is set.
  [[nodiscard]] bool IsPeakIntervalSet() const {
    return peak_interval > absl::ZeroDuration();
  }
  // Checks if the skip subrelease feature is enabled.
  [[nodiscard]] bool SkipSubreleaseEnabled() const {
    if (peak_interval > absl::ZeroDuration() ||
        short_interval > absl::ZeroDuration() ||
        long_interval > absl::ZeroDuration()) {
      return true;
    }
    return false;
  }
};

struct MinFreePagesToBreak {
  Length dense;
  Length sparse;
};

struct SubreleaseStats {
  Length total_pages_subreleased;                // cumulative since startup
  Length total_partial_alloc_pages_subreleased;  // cumulative since startup
  Length num_pages_subreleased;
  Length num_already_counted_pages_subreleased;
  Length num_partial_alloc_pages_subreleased;
  HugeLength total_hugepages_broken{NHugePages(0)};  // cumulative since startup
  HugeLength num_hugepages_broken{NHugePages(0)};

  // Keep these limit-related stats cumulative since startup only
  Length total_pages_subreleased_due_to_limit;
  HugeLength total_hugepages_broken_due_to_limit{NHugePages(0)};

  void reset() {
    TC_ASSERT_GE(num_pages_subreleased, num_already_counted_pages_subreleased);
    if (ABSL_PREDICT_TRUE((num_pages_subreleased.raw_num() |
                           num_already_counted_pages_subreleased.raw_num() |
                           num_partial_alloc_pages_subreleased.raw_num() |
                           num_hugepages_broken.raw_num()) == 0)) {
      return;
    }
    total_pages_subreleased +=
        num_pages_subreleased - num_already_counted_pages_subreleased;
    total_partial_alloc_pages_subreleased +=
        num_partial_alloc_pages_subreleased;
    total_hugepages_broken += num_hugepages_broken;
    num_pages_subreleased = Length(0);
    num_already_counted_pages_subreleased = Length(0);
    num_partial_alloc_pages_subreleased = Length(0);
    num_hugepages_broken = NHugePages(0);
  }
};

// Track subrelease statistics over a time window.
template <size_t kSlots = 16>
class SubreleaseStatsTracker {
 public:
  struct SubreleaseStats {
    Length num_pages;
    Length free_pages;
    Length unmapped_pages;
    Length num_pages_subreleased;
  };

  struct NumberOfFreePages {
    Length free;
    Length free_backed;
  };

  explicit constexpr SubreleaseStatsTracker(Clock clock, absl::Duration w,
                                            absl::Duration summary_interval)
      : window_ns_(absl::ToInt64Nanoseconds(w)),
        epoch_ticks_(static_cast<uint64_t>(absl::ToDoubleSeconds(w / kSlots) *
                                           clock.freq())),
        summary_interval_ns_(absl::ToInt64Nanoseconds(summary_interval)),
        tracker_(clock, w / kSlots),
        skipped_subrelease_correctness_(clock, w, summary_interval) {
    // The summary_interval is used in two trackers: SubreleaseStatsTracker for
    // evaluating realized fragmentation, and
    // SkippedSubreleaseCorrectnessTracker for evaluating the correctness of
    // skipped subrelease. Here we check the length of the two trackers are
    // sufficient for the evaluation.
    TC_ASSERT_LE(summary_interval, w);
  }

  // Not copyable or movable
  SubreleaseStatsTracker(const SubreleaseStatsTracker&) = delete;
  SubreleaseStatsTracker& operator=(const SubreleaseStatsTracker&) = delete;

  ABSL_ATTRIBUTE_ALWAYS_INLINE void Report(const SubreleaseStats& stats,
                                           int64_t now) {
    const Length total_free = stats.free_pages + stats.unmapped_pages;
    if (ABSL_PREDICT_TRUE(now >= fast_epoch_lo_ && now < fast_epoch_hi_ &&
                          stats.num_pages_subreleased == Length(0) &&
                          stats.num_pages.raw_num() >= fast_min_demand_ &&
                          stats.num_pages.raw_num() <= fast_max_demand_ &&
                          total_free.raw_num() >= fast_min_free_ &&
                          stats.free_pages.raw_num() >=
                              fast_min_free_backed_)) {
      return;
    }
    ReportSlow(stats, now);
  }

  ABSL_ATTRIBUTE_NOINLINE void ReportSlow(const SubreleaseStats& stats,
                                          int64_t now) {
    const bool was_in_fast_epoch =
        (now >= fast_epoch_lo_ && now < fast_epoch_hi_);
    if (ABSL_PREDICT_FALSE(tracker_.Report(stats, now))) {
      if (ABSL_PREDICT_FALSE(pending_skipped().count > 0)) {
        Length peak = stats.num_pages;
        auto most_recent_record = tracker_.GetMostRecentRecord();
        const size_t summary_epochs =
            static_cast<size_t>(summary_interval_dur() / epoch_length());
        if (most_recent_record.epoch_taken <= summary_epochs) {
          peak = std::max(peak, most_recent_record.data.max_demand_pages);
        }
        skipped_subrelease_correctness_.ReportUpdatedPeak(peak, now);
      }
    }
    const Length total_free = stats.free_pages + stats.unmapped_pages;
    constexpr size_t kMaxU32 = std::numeric_limits<uint32_t>::max();
    if (ABSL_PREDICT_FALSE(epoch_ticks_ == 0 || now < 0 ||
                           stats.num_pages.raw_num() > kMaxU32 ||
                           total_free.raw_num() > kMaxU32)) {
      fast_epoch_lo_ = 1;
      fast_epoch_hi_ = 0;
      return;
    }
    if (was_in_fast_epoch) {
      const uint32_t demand = static_cast<uint32_t>(stats.num_pages.raw_num());
      const uint32_t free_all = static_cast<uint32_t>(total_free.raw_num());
      const uint32_t free_b = static_cast<uint32_t>(stats.free_pages.raw_num());
      fast_min_demand_ = std::min(fast_min_demand_, demand);
      fast_max_demand_ = std::max(fast_max_demand_, demand);
      fast_min_free_ = std::min(fast_min_free_, free_all);
      fast_min_free_backed_ = std::min(fast_min_free_backed_, free_b);
      return;
    }
    const uint64_t ep = static_cast<uint64_t>(now) / epoch_ticks_;
    const uint64_t max_ep =
        static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) /
        epoch_ticks_;
    if (ABSL_PREDICT_FALSE(ep >= max_ep)) {
      fast_epoch_lo_ = 1;
      fast_epoch_hi_ = 0;
      return;
    }
    fast_epoch_lo_ = static_cast<int64_t>(ep * epoch_ticks_);
    fast_epoch_hi_ = static_cast<int64_t>((ep + 1) * epoch_ticks_);
    const uint32_t demand = static_cast<uint32_t>(stats.num_pages.raw_num());
    fast_min_demand_ = demand;
    fast_max_demand_ = demand;
    fast_min_free_ = static_cast<uint32_t>(total_free.raw_num());
    fast_min_free_backed_ = static_cast<uint32_t>(stats.free_pages.raw_num());
  }

  void Print(Printer& out, absl::string_view field) const;
  void PrintSubreleaseStatsInPbtxt(PbtxtRegion& hpaa,
                                   absl::string_view field) const;
  void PrintTimeseriesStatsInPbtxt(PbtxtRegion& hpaa,
                                   absl::string_view field) const;

  // Calculates recent peaks for skipping subrelease decisions. If our allocated
  // memory is below the demand peak within the last peak_interval, we stop
  // subreleasing. If our demand is going above that peak again within another
  // realized fragemenation interval, we report that we made the correct
  // decision.
  [[nodiscard]] Length GetRecentPeak(absl::Duration peak_interval) {
    const absl::Duration clamped_peak =
        std::max(std::min(peak_interval, window_dur()), absl::ZeroDuration());
    last_skip_peak_ms_ =
        static_cast<uint32_t>(absl::ToInt64Milliseconds(clamped_peak));
    return CalculateDemandPeak(clamped_peak);
  }

  // Calculates demand requirements for the skip subrelease: we do not
  // subrelease if the number of free pages are lower than (or equal to) the
  // demand computed by GetRecentDemand. The demand requirement is the sum of
  // short-term demand fluctuation peak with in the last <short_interval> and
  // long-term demand trend in the previous <long_interval>. When both are set,
  // short_interval should be (significantly) shorter or equal to long_interval
  // to avoid realized fragmentation caused by non-recent (short-term) demand
  // spikes. The demand is capped to the peak observed in the history window.
  [[nodiscard]] Length GetRecentDemand(absl::Duration short_interval,
                                       absl::Duration long_interval) {
    return GetRecentDemand(short_interval, long_interval, window_dur());
  }

  // Calculates demand requirements for the skip subrelease: we do not
  // subrelease if the number of free pages are lower than (or equal to) the
  // demand computed by GetRecentDemand. The demand requirement is the sum of
  // short-term demand fluctuation peak with in the last <short_interval> and
  // long-term demand trend in the previous <long_interval>. When both are set,
  // short_interval should be (significantly) shorter or equal to long_interval
  // to avoid realized fragmentation caused by non-recent (short-term) demand
  // spikes. The demand is capped to the peak observed in the time series over
  // the last <peak_interval>.
  [[nodiscard]] Length GetRecentDemand(absl::Duration short_interval,
                                       absl::Duration long_interval,
                                       absl::Duration peak_interval) {
    Length demand_trend =
        CalculateCombinedDemandTrend(short_interval, long_interval);
    Length demand_peak = CalculateDemandPeak(peak_interval);
    return std::min(demand_peak, demand_trend);
  }

  // Reports a skipped subrelease, which is evaluated by the correctness
  // tracker.
  void ReportSkippedSubreleasePages(Length pages, Length peak_pages) {
    if (pages == Length(0)) {
      return;
    }
    fast_epoch_lo_ = 1;
    fast_epoch_hi_ = 0;
    skipped_subrelease_correctness_.ReportSkippedSubreleasePages(pages,
                                                                 peak_pages);
  }

  [[nodiscard]] typename SkippedSubreleaseCorrectnessTracker<
      kSlots>::SkippedSubreleaseDecision
  total_skipped() const {
    return skipped_subrelease_correctness_.total_skipped();
  }

  [[nodiscard]] typename SkippedSubreleaseCorrectnessTracker<
      kSlots>::SkippedSubreleaseDecision
  correctly_skipped() const {
    return skipped_subrelease_correctness_.correctly_skipped();
  }

  [[nodiscard]] typename SkippedSubreleaseCorrectnessTracker<
      kSlots>::SkippedSubreleaseDecision
  pending_skipped() const {
    return skipped_subrelease_correctness_.pending_skipped();
  }

  // Returns the minimum number of free pages throughout the tracker period.
  // The first value of the pair is the number of all free pages, the second
  // value contains only the backed ones.
  [[nodiscard]] NumberOfFreePages min_free_pages(absl::Duration w) const {
    NumberOfFreePages mins;
    mins.free = Length::max();
    mins.free_backed = Length::max();

    w = std::max(w, absl::ZeroDuration());

    tracker_.IterBackwards(
        [&](size_t offset, size_t epoch_delta, const SubreleaseStatsEntry& e) {
          if (!e.empty()) {
            mins.free = std::min(mins.free, e.min_free_pages);
            mins.free_backed =
                std::min(mins.free_backed, e.min_free_backed_pages);
          }
        },
        w);
    mins.free = (mins.free == Length::max()) ? Length(0) : mins.free;
    mins.free_backed =
        (mins.free_backed == Length::max()) ? Length(0) : mins.free_backed;
    return mins;
  }

  // Returns the realized fragmentation, which is the minimum number of free
  // backed pages over the last summary_interval_ (default 5 min).
  [[nodiscard]] Length RealizedFragmentation() const {
    Length min_free_backed = Length::max();
    tracker_.IterBackwards(
        [&](size_t offset, size_t epoch_delta, const SubreleaseStatsEntry& e) {
          if (!e.empty()) {
            min_free_backed =
                std::min(min_free_backed, e.min_free_backed_pages);
          }
        },
        summary_interval_dur());
    min_free_backed =
        (min_free_backed == Length::max()) ? Length(0) : min_free_backed;
    return min_free_backed;
  }

 private:
  struct SubreleaseStatsEntry {
    // Collect demand bounds within this epoch. Only peak-demand free and
    // unmapped counts are reported by Print().
    Length min_demand_pages;
    Length max_demand_pages;
    Length max_demand_free_pages;
    Length max_demand_unmapped_pages;
    static constexpr Length kDefaultValue = Length::max();
    Length min_free_pages = kDefaultValue;
    Length min_free_backed_pages = kDefaultValue;
    Length num_pages_subreleased;

    [[nodiscard]] static SubreleaseStatsEntry Nil() {
      return SubreleaseStatsEntry();
    }

    ABSL_ATTRIBUTE_ALWAYS_INLINE void Report(const SubreleaseStats& e) {
      if (ABSL_PREDICT_FALSE(empty())) {
        min_demand_pages = e.num_pages;
        max_demand_pages = e.num_pages;
        max_demand_free_pages = e.free_pages;
        max_demand_unmapped_pages = e.unmapped_pages;
        min_free_pages = e.free_pages + e.unmapped_pages;
        min_free_backed_pages = e.free_pages;
        num_pages_subreleased = e.num_pages_subreleased;
        return;
      }

      const Length total_free = e.free_pages + e.unmapped_pages;
      if (ABSL_PREDICT_TRUE(e.num_pages >= min_demand_pages &&
                            e.num_pages <= max_demand_pages &&
                            total_free >= min_free_pages &&
                            e.free_pages >= min_free_backed_pages &&
                            e.num_pages_subreleased == Length(0))) {
        return;
      }

      if (e.num_pages < min_demand_pages) {
        min_demand_pages = e.num_pages;
      } else if (e.num_pages > max_demand_pages) {
        max_demand_pages = e.num_pages;
        max_demand_free_pages = e.free_pages;
        max_demand_unmapped_pages = e.unmapped_pages;
      }

      if (total_free < min_free_pages) {
        min_free_pages = total_free;
      }
      if (e.free_pages < min_free_backed_pages) {
        min_free_backed_pages = e.free_pages;
      }

      // Subrelease stats
      num_pages_subreleased += e.num_pages_subreleased;
    }

    [[nodiscard]] bool empty() const { return min_free_pages == kDefaultValue; }
  };

  // Gets the peak demand recorded in the time series over the last
  // <peak_interval>.
  [[nodiscard]] Length CalculateDemandPeak(absl::Duration peak_interval) {
    peak_interval =
        std::max(std::min(peak_interval, window_dur()), absl::ZeroDuration());
    Length max_demand_pages;
    tracker_.IterBackwards(
        [&](size_t offset, size_t epoch_delta, const SubreleaseStatsEntry& e) {
          if (!e.empty()) {
            // Identify the maximum number of demand pages we have seen within
            // the time interval.
            if (e.max_demand_pages > max_demand_pages) {
              max_demand_pages = e.max_demand_pages;
            }
          }
        },
        peak_interval);
    return max_demand_pages;
  }

  // Gets the combined demand trend, which is the sum of the maximum demand
  // difference in <short_interval> and the max-min demand in <long_interval>.
  [[nodiscard]] Length CalculateCombinedDemandTrend(
      absl::Duration short_interval, absl::Duration long_interval) {
    if (short_interval > absl::ZeroDuration() &&
        long_interval > absl::ZeroDuration()) {
      short_interval = std::min(short_interval, long_interval);
    }
    const absl::Duration clamped_short =
        std::max(std::min(short_interval, window_dur()), absl::ZeroDuration());
    const absl::Duration clamped_long =
        std::max(std::min(long_interval, window_dur()), absl::ZeroDuration());
    last_skip_short_ms_ =
        static_cast<uint32_t>(absl::ToInt64Milliseconds(clamped_short));
    last_skip_long_ms_ =
        static_cast<uint32_t>(absl::ToInt64Milliseconds(clamped_long));
    Length short_term_fluctuation_pages, long_term_trend_pages;
    tracker_.IterBackwards(
        [&](size_t offset, size_t epoch_delta, const SubreleaseStatsEntry& e) {
          if (!e.empty()) {
            Length demand_difference = e.max_demand_pages - e.min_demand_pages;
            // Identifies the highest demand fluctuation (i.e., difference
            // between max_demand and min_demand) that we have seen within the
            // time interval.
            if (demand_difference > short_term_fluctuation_pages) {
              short_term_fluctuation_pages = demand_difference;
            }
          }
        },
        clamped_short);
    tracker_.IterBackwards(
        [&](size_t offset, size_t epoch_delta, const SubreleaseStatsEntry& e) {
          if (!e.empty()) {
            // Identifies the long-term demand peak (i.e., largest minimum
            // demand) that we have seen within the time interval.
            if (e.min_demand_pages > long_term_trend_pages) {
              long_term_trend_pages = e.min_demand_pages;
            }
          }
        },
        clamped_long);
    return short_term_fluctuation_pages + long_term_trend_pages;
  }

  [[nodiscard]] constexpr absl::Duration window_dur() const {
    return absl::Nanoseconds(window_ns_);
  }
  [[nodiscard]] constexpr absl::Duration summary_interval_dur() const {
    return absl::Nanoseconds(summary_interval_ns_);
  }
  [[nodiscard]] constexpr absl::Duration epoch_length() const {
    return window_dur() / kSlots;
  }

  const int64_t window_ns_;
  const uint64_t epoch_ticks_;
  int64_t fast_epoch_lo_{1};
  int64_t fast_epoch_hi_{0};
  uint32_t fast_min_demand_{0};
  uint32_t fast_max_demand_{0};
  uint32_t fast_min_free_{0};
  uint32_t fast_min_free_backed_{0};
  // The tracker reports pages that have been free for at least this interval,
  // as well as peaks within this interval. The interval is also used for
  // deciding correctness of skipped subreleases by associating past skipping
  // decisions to peaks within this interval.
  const int64_t summary_interval_ns_;
  uint32_t last_skip_peak_ms_{0};
  uint32_t last_skip_short_ms_{0};
  uint32_t last_skip_long_ms_{0};

  TimeSeriesTracker<SubreleaseStatsEntry, SubreleaseStats, kSlots> tracker_;
  SkippedSubreleaseCorrectnessTracker<kSlots> skipped_subrelease_correctness_;
};

// Evaluates a/b, avoiding division by zero.
[[nodiscard]] inline double safe_div(Length a, Length b) {
  return safe_div(a.raw_num(), b.raw_num());
}

template <size_t kSlots>
void SubreleaseStatsTracker<kSlots>::Print(Printer& out,
                                           absl::string_view field) const {
  NumberOfFreePages free_pages = min_free_pages(summary_interval_dur());
  out.printf("%s: time series over %d min interval\n\n", field,
             absl::ToInt64Minutes(summary_interval_dur()));

  // Realized fragmentation is equivalent to backed minimum free pages over a
  // 5-min interval. It is printed for convenience but not included in pbtxt.
  out.printf("%s: realized fragmentation: %.1f MiB\n", field,
             free_pages.free_backed.in_mib());
  out.printf("%s: minimum free pages: %v (%v backed)\n", field, free_pages.free,
             free_pages.free_backed);

  SubreleaseStatsEntry at_peak_demand;

  tracker_.IterBackwards(
      [&](size_t offset, size_t epoch_delta, const SubreleaseStatsEntry& e) {
        if (!e.empty()) {
          if (at_peak_demand.empty() ||
              at_peak_demand.max_demand_pages < e.max_demand_pages) {
            at_peak_demand = e;
          }
        }
      },
      summary_interval_dur());

  out.printf("%s: at peak demand: %v pages (and %v free, %v unmapped)\n", field,
             at_peak_demand.max_demand_pages,
             at_peak_demand.max_demand_free_pages,
             at_peak_demand.max_demand_unmapped_pages);

  out.printf(
      "\n%s: Since the start of the execution, %zu subreleases (%v"
      " pages) were skipped due to either recent (%ds) peaks, or the sum of"
      " short-term (%ds) fluctuations and long-term (%ds) trends.\n",
      field, total_skipped().count, total_skipped().pages,
      absl::ToInt64Seconds(absl::Milliseconds(last_skip_peak_ms_)),
      absl::ToInt64Seconds(absl::Milliseconds(last_skip_short_ms_)),
      absl::ToInt64Seconds(absl::Milliseconds(last_skip_long_ms_)));

  Length skipped_pages = total_skipped().pages - pending_skipped().pages;
  double correctly_skipped_pages_percentage =
      safe_div(100.0 * correctly_skipped().pages, skipped_pages);

  size_t skipped_count = total_skipped().count - pending_skipped().count;
  double correctly_skipped_count_percentage =
      safe_div(100.0 * correctly_skipped().count, skipped_count);

  out.printf(
      "%s: %.4f%% of decisions confirmed correct, %zu "
      "pending (%.4f%% of pages, %v pending), as per anticipated %ds realized "
      "fragmentation.\n",
      field, correctly_skipped_count_percentage, pending_skipped().count,
      correctly_skipped_pages_percentage, pending_skipped().pages,
      absl::ToInt64Seconds(summary_interval_dur()));

  // Print subrelease stats
  Length total_subreleased;
  tracker_.IterBackwards(
      [&](size_t offset, size_t epoch_delta, const SubreleaseStatsEntry& e) {
        if (!e.empty()) {
          total_subreleased += e.num_pages_subreleased;
        }
      },
      window_dur());
  out.printf("%s: Subrelease stats last %d min: total %v pages subreleased.\n",
             field, static_cast<int64_t>(absl::ToInt64Minutes(window_dur())),
             total_subreleased);
}

template <size_t kSlots>
void SubreleaseStatsTracker<kSlots>::PrintSubreleaseStatsInPbtxt(
    PbtxtRegion& hpaa, absl::string_view field) const {
  PbtxtRegion region = hpaa.CreateSubRegion(field);
  region.PrintI64(
      "skipped_subrelease_interval_ms",
      absl::ToInt64Milliseconds(absl::Milliseconds(last_skip_peak_ms_)));
  region.PrintI64("skipped_subrelease_short_interval_ms", last_skip_short_ms_);
  region.PrintI64("skipped_subrelease_long_interval_ms", last_skip_long_ms_);
  region.PrintI64("skipped_subrelease_pages", total_skipped().pages.raw_num());
  region.PrintI64("correctly_skipped_subrelease_pages",
                  correctly_skipped().pages.raw_num());
  region.PrintI64("pending_skipped_subrelease_pages",
                  pending_skipped().pages.raw_num());
  region.PrintI64("skipped_subrelease_count", total_skipped().count);
  region.PrintI64("correctly_skipped_subrelease_count",
                  correctly_skipped().count);
  region.PrintI64("pending_skipped_subrelease_count", pending_skipped().count);
  region.PrintI64("next_peak_interval_ms",
                  absl::ToInt64Milliseconds(summary_interval_dur()));
}

template <size_t kSlots>
void SubreleaseStatsTracker<kSlots>::PrintTimeseriesStatsInPbtxt(
    PbtxtRegion& hpaa, absl::string_view field) const {
  PbtxtRegion region = hpaa.CreateSubRegion(field);
  region.PrintI64("window_ms", absl::ToInt64Milliseconds(epoch_length()));
  region.PrintI64("epochs", kSlots);

  NumberOfFreePages free_pages = min_free_pages(summary_interval_dur());
  region.PrintI64("min_free_pages_interval_ms",
                  absl::ToInt64Milliseconds(summary_interval_dur()));
  region.PrintI64("min_free_pages", free_pages.free.raw_num());
  region.PrintI64("min_free_backed_pages", free_pages.free_backed.raw_num());

  int64_t accumulated_delta_ms = 0;
  tracker_.Iter(
      [&](size_t offset, size_t epoch_delta,
          const SubreleaseStatsEntry& e) GOOGLE_MALLOC_SECTION {
        accumulated_delta_ms +=
            absl::ToInt64Milliseconds(epoch_delta * epoch_length());
        auto subregion = region.CreateSubRegion("measurements");
        subregion.PrintI64("epoch", offset);
        subregion.PrintI64("time_offset_ms", accumulated_delta_ms);
        subregion.PrintI64("min_free_pages", e.min_free_pages.raw_num());
        subregion.PrintI64("min_free_backed_pages",
                           e.min_free_backed_pages.raw_num());
        subregion.PrintI64("num_pages_subreleased",
                           e.num_pages_subreleased.raw_num());
        {
          auto m = subregion.CreateSubRegion("at_minimum_demand");
          m.PrintI64("num_pages", e.min_demand_pages.raw_num());
        }
        {
          auto m = subregion.CreateSubRegion("at_maximum_demand");
          m.PrintI64("num_pages", e.max_demand_pages.raw_num());
        }
      });
}

}  // namespace tcmalloc_internal
}  // namespace tcmalloc
GOOGLE_MALLOC_SECTION_END

#endif  // TCMALLOC_HUGE_PAGE_SUBRELEASE_H_

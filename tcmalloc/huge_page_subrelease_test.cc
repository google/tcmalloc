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

#include "tcmalloc/huge_page_subrelease.h"

#include <stddef.h>
#include <stdio.h>

#include <cstdint>
#include <string>

#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include "absl/strings/string_view.h"
#include "absl/time/time.h"
#include "tcmalloc/huge_pages.h"
#include "tcmalloc/internal/clock.h"
#include "tcmalloc/internal/logging.h"
#include "tcmalloc/pages.h"

using tcmalloc::tcmalloc_internal::Length;
using testing::StrEq;

#include "tcmalloc/testing/testutil.h"

namespace tcmalloc {
namespace tcmalloc_internal {
namespace {

class StatsTrackerTest : public testing::Test {
 private:
  static int64_t clock_;
  static int64_t FakeClock() { return clock_; }
  static void ResetClock() { clock_ = 0; }
  static double GetFakeClockFrequency() {
    return absl::ToDoubleNanoseconds(absl::Seconds(2));
  }

  // Helper struct whose sole purpose is to call ResetClock() upon construction.
  struct ClockResetter {
    ClockResetter() { ResetClock(); }
  };

  // This ensures ResetClock() is called before the constructor runs
  // (where tracker_ inits), so its time series has the same initial state
  // (e.g., first epoch)
  ClockResetter clock_resetter_;

 protected:
  static constexpr absl::Duration kWindow = absl::Minutes(10);

  // Epoch length: 0.5 min (i.e., 10-min window in 20 slots). The tracker can
  // hold records longer than 10 mins, and we expect it to account the epoch
  // coverage correctly.
  using StatsTrackerType = SubreleaseStatsTracker<20>;
  StatsTrackerType tracker_{
      Clock{.now = FakeClock, .freq = GetFakeClockFrequency}, kWindow,
      /*summary_interval=*/absl::Minutes(5)};

  void Advance(absl::Duration d) {
    clock_ += static_cast<int64_t>(absl::ToDoubleSeconds(d) *
                                   GetFakeClockFrequency());
  }

  // Generates four data points for the tracker that represent "interesting"
  // points (i.e., min/max pages demand).
  void GenerateInterestingPoints(Length num_pages, Length num_free_pages);

  // Generates a data point with a particular amount of demand pages, while
  // ignoring the specific number of hugepages.
  void GenerateDemandPoint(Length num_pages, Length num_free_pages);

  void ReportStats(Length num_pages, Length free_pages, Length unmapped_pages) {
    StatsTrackerType::SubreleaseStats stats;
    stats.num_pages = num_pages;
    stats.free_pages = free_pages;
    stats.unmapped_pages = unmapped_pages;
    tracker_.Report(stats, clock_);
  }

  [[nodiscard]] std::string PrintSummary() const {
    return PrintToString(1024 * 1024, [&](Printer& printer) {
      tracker_.Print(printer, "StatsTracker");
    });
  }
};

int64_t StatsTrackerTest::clock_{0};

void StatsTrackerTest::GenerateInterestingPoints(Length num_pages,
                                                 Length num_free_pages) {
  for (int i = 0; i <= 1; ++i) {
    for (int j = 0; j <= 1; ++j) {
      StatsTrackerType::SubreleaseStats stats;
      stats.num_pages = num_pages + Length((i == 0) ? 4 : 8 * j);
      stats.free_pages = num_free_pages + Length(10 * i + j);
      stats.unmapped_pages = Length(10);
      tracker_.Report(stats, clock_);
    }
  }
}

void StatsTrackerTest::GenerateDemandPoint(Length num_pages,
                                           Length num_free_pages) {
  StatsTrackerType::SubreleaseStats stats;
  stats.num_pages = num_pages;
  stats.free_pages = num_free_pages;
  stats.unmapped_pages = Length(0);
  tracker_.Report(stats, clock_);
}

// Tests that the tracker aggregates all data correctly. The output is tested by
// comparing the text output of the tracker. While this is a bit verbose, it is
// much cleaner than extracting and comparing all data manually.
TEST_F(StatsTrackerTest, Works) {
  // Epoch 1.
  GenerateInterestingPoints(Length(1), Length(1));
  // Epoch 11.
  Advance(absl::Minutes(5));
  GenerateInterestingPoints(Length(100), Length(200));
  // Epoch 13.
  Advance(absl::Minutes(1));
  GenerateInterestingPoints(Length(200), Length(100));

  // Test text output (time series summary).
  {
    std::string buffer = PrintToString(1024 * 1024, [&](Printer& printer) {
      tracker_.Print(printer, "StatsTracker");
    });

    EXPECT_THAT(buffer, StrEq(R"(StatsTracker: time series over 5 min interval

StatsTracker: realized fragmentation: 0.8 MiB
StatsTracker: minimum free pages: 110 (100 backed)
StatsTracker: at peak demand: 208 pages (and 111 free, 10 unmapped)

StatsTracker: Since the start of the execution, 0 subreleases (0 pages) were skipped due to either recent (0s) peaks, or the sum of short-term (0s) fluctuations and long-term (0s) trends.
StatsTracker: 0.0000% of decisions confirmed correct, 0 pending (0.0000% of pages, 0 pending), as per anticipated 300s realized fragmentation.
StatsTracker: Subrelease stats last 10 min: total 0 pages subreleased.
)"));
  }
}

TEST_F(StatsTrackerTest, InvalidDurations) {
  // These should not crash.
  (void)tracker_.min_free_pages(absl::InfiniteDuration());
  (void)tracker_.min_free_pages(kWindow + absl::Seconds(1));
  (void)tracker_.min_free_pages(-(kWindow + absl::Seconds(1)));
  (void)tracker_.min_free_pages(-absl::InfiniteDuration());
}

TEST_F(StatsTrackerTest, ComputeRecentPeaks) {
  // Epoch 1.
  GenerateDemandPoint(Length(3000), Length(1000));
  // Epoch 4.
  Advance(absl::Minutes(1.5));
  GenerateDemandPoint(Length(1500), Length(0));
  // Epoch 6.
  Advance(absl::Minutes(1));
  GenerateDemandPoint(Length(100), Length(2000));
  // Epoch 8.
  Advance(absl::Minutes(1));
  GenerateDemandPoint(Length(500), Length(3000));

  Length peak = tracker_.GetRecentPeak(absl::Minutes(3));
  EXPECT_EQ(peak, Length(1500));
  Length peak2 = tracker_.GetRecentPeak(absl::Minutes(5));
  EXPECT_EQ(peak2, Length(3000));
  // Epoch 16.
  Advance(absl::Minutes(4));
  GenerateDemandPoint(Length(200), Length(3000));

  Length peak3 = tracker_.GetRecentPeak(absl::Minutes(4));
  EXPECT_EQ(peak3, Length(200));

  Advance(absl::Minutes(5));
  GenerateDemandPoint(Length(150), Length(3000));

  Length peak4 = tracker_.GetRecentPeak(absl::Minutes(5));
  EXPECT_EQ(peak4, Length(150));
}

TEST_F(StatsTrackerTest, ComputeRecentDemand) {
  // Generates max and min demand in each epoch to create short-term demand
  // fluctuations.
  // Epoch 1.
  GenerateDemandPoint(Length(1500), Length(2000));
  GenerateDemandPoint(Length(3000), Length(1000));
  // Epoch 4.
  Advance(absl::Minutes(1.5));
  GenerateDemandPoint(Length(500), Length(1000));
  GenerateDemandPoint(Length(1500), Length(0));
  // Epoch 6.
  Advance(absl::Minutes(1));
  GenerateDemandPoint(Length(50), Length(1000));
  GenerateDemandPoint(Length(100), Length(2000));
  // Epoch 8.
  Advance(absl::Minutes(1));
  GenerateDemandPoint(Length(100), Length(2000));
  GenerateDemandPoint(Length(300), Length(3000));

  Length short_long_peak_pages =
      tracker_.GetRecentDemand(absl::Minutes(2), absl::Minutes(3));
  EXPECT_EQ(short_long_peak_pages, Length(700));
  Length short_long_peak_pages2 =
      tracker_.GetRecentDemand(absl::Minutes(5), absl::Minutes(5));
  EXPECT_EQ(short_long_peak_pages2, Length(3000));
  // Epoch 16.
  Advance(absl::Minutes(4));
  GenerateDemandPoint(Length(150), Length(500));
  GenerateDemandPoint(Length(200), Length(3000));

  Length short_long_peak_pages3 =
      tracker_.GetRecentDemand(absl::Minutes(1), absl::ZeroDuration());
  EXPECT_EQ(short_long_peak_pages3, Length(50));
  // Epoch 36.
  Advance(absl::Minutes(5));
  GenerateDemandPoint(Length(100), Length(700));
  GenerateDemandPoint(Length(150), Length(800));

  Length short_long_peak_pages4 =
      tracker_.GetRecentDemand(absl::ZeroDuration(), absl::Minutes(5));
  EXPECT_EQ(short_long_peak_pages4, Length(100));
  // The short_interval needs to be shorter or equal to the long_interval when
  // they are both set.  We cap short_interval to long_interval when this is not
  // the case.
  EXPECT_EQ(tracker_.GetRecentDemand(absl::Minutes(2), absl::Minutes(1)),
            tracker_.GetRecentDemand(absl::Minutes(1), absl::Minutes(1)));
}

TEST_F(StatsTrackerTest, ComputeRecentDemandAndCappedToPeak) {
  // Generates max and min demand in each epoch to create short-term demand
  // fluctuations.
  GenerateDemandPoint(Length(50), Length(2000));
  GenerateDemandPoint(Length(3000), Length(1000));
  Advance(absl::Minutes(2));
  GenerateDemandPoint(Length(1500), Length(0));
  Advance(absl::Minutes(1));
  GenerateDemandPoint(Length(50), Length(1000));
  GenerateDemandPoint(Length(100), Length(2000));
  // The calculated demand is 2500 (maximum demand diff) + 1500 (max
  // min_demand), but capped by the peak observed in the time series.
  Length demand_1 =
      tracker_.GetRecentDemand(absl::Minutes(5), absl::Minutes(5));
  EXPECT_EQ(demand_1, Length(3000));
  // Capped by the peak observed in 2 mins.
  Length demand_2 = tracker_.GetRecentDemand(absl::Minutes(5), absl::Minutes(5),
                                             absl::Minutes(2));
  EXPECT_EQ(demand_2, Length(1500));
}

// Tests that we can compute the realized fragmentation correctly.
TEST_F(StatsTrackerTest, ComputeRealizedFragmentation) {
  GenerateDemandPoint(Length(50), Length(500));
  Advance(absl::Minutes(2));
  GenerateDemandPoint(Length(3000), Length(1000));
  Advance(absl::Minutes(1));
  GenerateDemandPoint(Length(1500), Length(2000));

  Length fragmentation_1 = tracker_.RealizedFragmentation();
  EXPECT_EQ(fragmentation_1, Length(500));

  Advance(absl::Minutes(30));
  GenerateDemandPoint(Length(1500), Length(2000));

  Length fragmentation_2 = tracker_.RealizedFragmentation();
  EXPECT_EQ(fragmentation_2, Length(2000));
}

TEST_F(StatsTrackerTest, TrackCorrectSubreleaseDecisions) {
  // First peak (large)
  GenerateDemandPoint(Length(1000), Length(1000));

  // Incorrect subrelease: Subrelease to 1000
  Advance(absl::Minutes(1));
  GenerateDemandPoint(Length(100), Length(1000));
  tracker_.ReportSkippedSubreleasePages(Length(900), Length(1000));

  // Second peak (small)
  Advance(absl::Minutes(1));
  GenerateDemandPoint(Length(500), Length(1000));

  EXPECT_EQ(tracker_.total_skipped().pages, Length(900));
  EXPECT_EQ(tracker_.total_skipped().count, 1);
  EXPECT_EQ(tracker_.correctly_skipped().pages, Length(0));
  EXPECT_EQ(tracker_.correctly_skipped().count, 0);
  EXPECT_EQ(tracker_.pending_skipped().pages, Length(900));
  EXPECT_EQ(tracker_.pending_skipped().count, 1);

  // Correct subrelease: Subrelease to 500
  Advance(absl::Minutes(1));
  GenerateDemandPoint(Length(500), Length(100));
  tracker_.ReportSkippedSubreleasePages(Length(50), Length(550));
  GenerateDemandPoint(Length(500), Length(50));
  tracker_.ReportSkippedSubreleasePages(Length(50), Length(500));
  GenerateDemandPoint(Length(500), Length(0));

  EXPECT_EQ(tracker_.total_skipped().pages, Length(1000));
  EXPECT_EQ(tracker_.total_skipped().count, 3);
  EXPECT_EQ(tracker_.correctly_skipped().pages, Length(0));
  EXPECT_EQ(tracker_.correctly_skipped().count, 0);
  EXPECT_EQ(tracker_.pending_skipped().pages, Length(1000));
  EXPECT_EQ(tracker_.pending_skipped().count, 3);

  // Third peak (large, too late for first peak)
  Advance(absl::Minutes(4));
  GenerateDemandPoint(Length(1100), Length(1000));

  EXPECT_EQ(tracker_.total_skipped().pages, Length(1000));
  EXPECT_EQ(tracker_.total_skipped().count, 3);
  EXPECT_EQ(tracker_.correctly_skipped().pages, Length(100));
  EXPECT_EQ(tracker_.correctly_skipped().count, 2);
  EXPECT_EQ(tracker_.pending_skipped().pages, Length(0));
  EXPECT_EQ(tracker_.pending_skipped().count, 0);
}

TEST_F(StatsTrackerTest, NegativeAndUnboundedSubreleaseIntervals) {
  GenerateDemandPoint(Length(100), Length(1000));
  GenerateDemandPoint(Length(400), Length(1000));
  // Advance 12 minutes (> kWindow = 10 min) in a single step so the old record
  // remains in the ring buffer but outside kWindow.
  Advance(absl::Minutes(12));
  GenerateDemandPoint(Length(100), Length(1000));
  GenerateDemandPoint(Length(150), Length(1000));

  SkipSubreleaseIntervals neg_intervals{-absl::Seconds(1), -absl::Seconds(1),
                                        -absl::Seconds(1)};
  EXPECT_FALSE(neg_intervals.IsPeakIntervalSet());
  EXPECT_FALSE(neg_intervals.SkipSubreleaseEnabled());

  // Negative peak intervals must clamp to 0 and not crash in IterBackwards.
  EXPECT_EQ(tracker_.GetRecentPeak(-absl::Nanoseconds(1)), Length(0));
  EXPECT_EQ(tracker_.GetRecentPeak(-absl::Minutes(1)), Length(0));
  EXPECT_EQ(tracker_.GetRecentDemand(absl::ZeroDuration(), absl::ZeroDuration(),
                                     -absl::Nanoseconds(1)),
            Length(0));

  // A negative long_interval must not erase a positive short_interval.
  EXPECT_EQ(tracker_.GetRecentDemand(absl::Minutes(1), -absl::Minutes(1)),
            Length(50));

  // GetRecentDemand with peak_interval > kWindow must clamp peak_interval to
  // kWindow (150 pages), not read the stale 400-page peak from 12 minutes ago.
  EXPECT_EQ(tracker_.GetRecentDemand(absl::Minutes(5), absl::Minutes(5),
                                     kWindow + absl::Minutes(5)),
            Length(150));
}

TEST_F(StatsTrackerTest, PeakDemandTieBreakingAndEmptyPrint) {
  EXPECT_THAT(
      PrintSummary(),
      testing::HasSubstr(
          "StatsTracker: at peak demand: 0 pages (and 0 free, 0 unmapped)\n"));

  ReportStats(/*num_pages=*/Length(100), /*free_pages=*/Length(20),
              /*unmapped_pages=*/Length(5));

  // Equal max demand in the same epoch must preserve the first peak's free and
  // unmapped counts (strict '>').
  ReportStats(/*num_pages=*/Length(100), /*free_pages=*/Length(99),
              /*unmapped_pages=*/Length(88));

  // Lower demand updates min_demand_pages without overwriting peak stats.
  ReportStats(/*num_pages=*/Length(60), /*free_pages=*/Length(10),
              /*unmapped_pages=*/Length(1));

  EXPECT_THAT(PrintSummary(),
              testing::HasSubstr("StatsTracker: at peak demand: 100 pages (and "
                                 "20 free, 5 unmapped)\n"));
  EXPECT_EQ(tracker_.GetRecentDemand(absl::ZeroDuration(), absl::Minutes(1)),
            Length(60));
  EXPECT_EQ(tracker_.GetRecentDemand(absl::Minutes(1), absl::ZeroDuration()),
            Length(40));

  // Strictly higher demand updates peak pages, free pages, and unmapped pages.
  ReportStats(/*num_pages=*/Length(150), /*free_pages=*/Length(40),
              /*unmapped_pages=*/Length(12));

  EXPECT_THAT(PrintSummary(),
              testing::HasSubstr("StatsTracker: at peak demand: 150 pages (and "
                                 "40 free, 12 unmapped)\n"));
  EXPECT_EQ(tracker_.GetRecentPeak(absl::Minutes(1)), Length(150));
  EXPECT_EQ(tracker_.GetRecentDemand(absl::ZeroDuration(), absl::Minutes(1)),
            Length(60));
  EXPECT_EQ(tracker_.GetRecentDemand(absl::Minutes(1), absl::ZeroDuration()),
            Length(90));
}

TEST_F(StatsTrackerTest, ZeroDemandNonEmptyReport) {
  ReportStats(/*num_pages=*/Length(0), /*free_pages=*/Length(7),
              /*unmapped_pages=*/Length(3));
  // Equal zero demand in the same epoch preserves the first free/unmapped
  // counts.
  ReportStats(/*num_pages=*/Length(0), /*free_pages=*/Length(99),
              /*unmapped_pages=*/Length(88));

  EXPECT_THAT(
      PrintSummary(),
      testing::HasSubstr(
          "StatsTracker: at peak demand: 0 pages (and 7 free, 3 unmapped)\n"));
  EXPECT_EQ(tracker_.GetRecentPeak(absl::Minutes(1)), Length(0));
  EXPECT_EQ(tracker_.GetRecentDemand(absl::ZeroDuration(), absl::Minutes(1)),
            Length(0));
  EXPECT_EQ(tracker_.min_free_pages(absl::Minutes(1)).free, Length(10));
  EXPECT_EQ(tracker_.min_free_pages(absl::Minutes(1)).free_backed, Length(7));
}

TEST_F(StatsTrackerTest, PeekDemandPeakDoesNotMutateState) {
  GenerateDemandPoint(Length(500), Length(100));
  Advance(absl::Minutes(2));
  GenerateDemandPoint(Length(200), Length(400));

  EXPECT_EQ(tracker_.GetRecentDemand(absl::Minutes(1), absl::Minutes(4)),
            Length(500));

  const StatsTrackerType& const_tracker = tracker_;
  EXPECT_EQ(const_tracker.PeekDemandPeak(absl::Minutes(1)), Length(200));
  EXPECT_EQ(const_tracker.PeekDemandPeak(absl::Minutes(4)), Length(500));
  EXPECT_EQ(const_tracker.PeekDemandPeak(-absl::Seconds(1)), Length(0));
  EXPECT_EQ(const_tracker.PeekDemandPeak(kWindow + absl::Minutes(5)),
            Length(500));

  // PeekDemandPeak must leave last_skip_subrelease_intervals_ and skipped
  // subrelease counters untouched.
  EXPECT_EQ(const_tracker.total_skipped().count, 0);
  EXPECT_EQ(const_tracker.total_skipped().pages, Length(0));
  EXPECT_THAT(
      PrintSummary(),
      testing::HasSubstr(
          "short-term (60s) fluctuations and long-term (240s) trends."));
}

}  // namespace
}  // namespace tcmalloc_internal
}  // namespace tcmalloc

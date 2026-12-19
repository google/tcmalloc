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

#include "tcmalloc/internal/min_max_tracker.h"

#include <stdint.h>

#include "gtest/gtest.h"
#include "absl/time/time.h"
#include "tcmalloc/internal/clock.h"
#include "tcmalloc/internal/hardware_pages.h"

namespace tcmalloc {
namespace tcmalloc_internal {
namespace {

class MinMaxTrackerTest : public testing::Test {
 protected:
  void Advance(absl::Duration d) {
    clock_ += absl::ToDoubleSeconds(d) * GetFakeClockFrequency();
  }

  static int64_t FakeClock() { return clock_; }

  static double GetFakeClockFrequency() {
    return absl::ToDoubleNanoseconds(absl::Seconds(2));
  }

 private:
  static int64_t clock_;
};

int64_t MinMaxTrackerTest::clock_{0};

TEST_F(MinMaxTrackerTest, Works) {
  const absl::Duration kDuration = absl::Seconds(2);
  MinMaxTracker<HardwareLength> tracker{
      Clock{.now = FakeClock, .freq = GetFakeClockFrequency}, kDuration};

  tracker.Report(NHardwarePages(0));
  EXPECT_EQ(NHardwarePages(0), tracker.MaxOverTime(kDuration));
  EXPECT_EQ(NHardwarePages(0), tracker.MinOverTime(kDuration));

  tracker.Report(NHardwarePages(10));
  EXPECT_EQ(NHardwarePages(10), tracker.MaxOverTime(kDuration));
  EXPECT_EQ(NHardwarePages(0), tracker.MinOverTime(kDuration));

  tracker.Report(NHardwarePages(5));
  EXPECT_EQ(NHardwarePages(10), tracker.MaxOverTime(kDuration));
  EXPECT_EQ(NHardwarePages(0), tracker.MinOverTime(kDuration));

  tracker.Report(NHardwarePages(100));
  EXPECT_EQ(NHardwarePages(100), tracker.MaxOverTime(kDuration));
  EXPECT_EQ(NHardwarePages(0), tracker.MinOverTime(kDuration));

  // Some tests for advancing time
  Advance(kDuration / 3);
  tracker.Report(NHardwarePages(2));
  EXPECT_EQ(NHardwarePages(2), tracker.MaxOverTime(absl::Nanoseconds(1)));
  EXPECT_EQ(NHardwarePages(100), tracker.MaxOverTime(kDuration / 2));
  EXPECT_EQ(NHardwarePages(100), tracker.MaxOverTime(kDuration));
  EXPECT_EQ(NHardwarePages(2), tracker.MinOverTime(absl::Nanoseconds(1)));
  EXPECT_EQ(NHardwarePages(0), tracker.MinOverTime(kDuration / 2));
  EXPECT_EQ(NHardwarePages(0), tracker.MinOverTime(kDuration));

  Advance(kDuration / 3);
  tracker.Report(NHardwarePages(5));
  EXPECT_EQ(NHardwarePages(5), tracker.MaxOverTime(absl::Nanoseconds(1)));
  EXPECT_EQ(NHardwarePages(5), tracker.MaxOverTime(kDuration / 2));
  EXPECT_EQ(NHardwarePages(100), tracker.MaxOverTime(kDuration));
  EXPECT_EQ(NHardwarePages(5), tracker.MinOverTime(absl::Nanoseconds(1)));
  EXPECT_EQ(NHardwarePages(2), tracker.MinOverTime(kDuration / 2));
  EXPECT_EQ(NHardwarePages(0), tracker.MinOverTime(kDuration));

  // This should annihilate everything.
  Advance(kDuration * 2);
  tracker.Report(NHardwarePages(1));
  EXPECT_EQ(NHardwarePages(1), tracker.MaxOverTime(absl::Nanoseconds(1)));
  EXPECT_EQ(NHardwarePages(1), tracker.MinOverTime(absl::Nanoseconds(1)));
  EXPECT_EQ(NHardwarePages(1), tracker.MaxOverTime(kDuration));
  EXPECT_EQ(NHardwarePages(1), tracker.MinOverTime(kDuration));
}

TEST_F(MinMaxTrackerTest, MaxDiffAndMaxMinOverTime) {
  const absl::Duration kDuration = absl::Seconds(16);
  MinMaxTracker<HardwareLength, 16> tracker{
      Clock{.now = FakeClock, .freq = GetFakeClockFrequency}, kDuration};

  // Empty tracker returns 0 for both queries.
  EXPECT_EQ(tracker.MaxDiffOverTime(kDuration), NHardwarePages(0));
  EXPECT_EQ(tracker.MaxMinOverTime(kDuration), NHardwarePages(0));

  // Epoch 0: sustained high usage [80, 100] -> min=80, diff=20.
  tracker.Report(NHardwarePages(80));
  tracker.Report(NHardwarePages(100));
  EXPECT_EQ(tracker.MaxDiffOverTime(kDuration), NHardwarePages(20));
  EXPECT_EQ(tracker.MaxMinOverTime(kDuration), NHardwarePages(80));
  EXPECT_EQ(tracker.MaxDiffOverTime(absl::ZeroDuration()), NHardwarePages(0));
  EXPECT_EQ(tracker.MaxMinOverTime(absl::ZeroDuration()), NHardwarePages(0));

  // Epoch 2 (+2s): transient spike [10, 60] -> min=10, diff=50.
  Advance(absl::Seconds(2));
  tracker.Report(NHardwarePages(10));
  tracker.Report(NHardwarePages(60));
  EXPECT_EQ(tracker.MaxDiffOverTime(absl::Seconds(1)), NHardwarePages(50));
  EXPECT_EQ(tracker.MaxMinOverTime(absl::Seconds(1)), NHardwarePages(10));
  EXPECT_EQ(tracker.MaxDiffOverTime(kDuration), NHardwarePages(50));
  EXPECT_EQ(tracker.MaxMinOverTime(kDuration), NHardwarePages(80));

  // Epoch 7 (+5s): steady low usage [10, 10] -> min=10, diff=0.
  // Short window (3s) only covers the steady epoch; long window (16s) still
  // sees the earlier min=80 and diff=50.
  Advance(absl::Seconds(5));
  tracker.Report(NHardwarePages(10));
  EXPECT_EQ(tracker.MaxDiffOverTime(absl::Seconds(3)), NHardwarePages(0));
  EXPECT_EQ(tracker.MaxMinOverTime(absl::Seconds(3)), NHardwarePages(10));
  EXPECT_EQ(tracker.MaxDiffOverTime(kDuration), NHardwarePages(50));
  EXPECT_EQ(tracker.MaxMinOverTime(kDuration), NHardwarePages(80));

  // Advance past the full window: old peaks roll off completely.
  Advance(kDuration);
  tracker.Report(NHardwarePages(10));
  EXPECT_EQ(tracker.MaxDiffOverTime(kDuration), NHardwarePages(0));
  EXPECT_EQ(tracker.MaxMinOverTime(kDuration), NHardwarePages(10));
}

TEST_F(MinMaxTrackerTest, CoarseBucketTransientBurstDoesNotPinMaxMin) {
  const absl::Duration kDuration = absl::Minutes(10);
  const absl::Duration kBucket = absl::Seconds(30);
  MinMaxTracker<HardwareLength, 600> tracker{
      Clock{.now = FakeClock, .freq = GetFakeClockFrequency}, kDuration};

  // t=0: baseline 10.
  tracker.Report(NHardwarePages(10));
  // t=1: transient burst to 100 crossing a 1s epoch boundary (epoch 1 has
  // min=100, max=100).
  Advance(absl::Seconds(1));
  tracker.Report(NHardwarePages(100));
  // t=2: freed back to 10.
  Advance(absl::Seconds(1));
  tracker.Report(NHardwarePages(10));

  // Fine 1s epochs see e.min=100 at t=1 and pin MaxMinOverTime at 100, whereas
  // 30s coarse aggregation combines t=0..2 into one bucket [10, 100] so
  // MaxMinOverTime stays at 10 and MaxDiffOverTime captures the 90 fluctuation.
  EXPECT_EQ(tracker.MaxMinOverTime(absl::Minutes(5)), NHardwarePages(100));
  EXPECT_EQ(tracker.MaxMinOverTime(absl::Minutes(5), kBucket),
            NHardwarePages(10));
  EXPECT_EQ(tracker.MaxDiffOverTime(absl::Seconds(60), kBucket),
            NHardwarePages(90));

  // Even when a 120s query's exact start lands inside bucket 0 (t=29 after a
  // burst at t=29 in bucket 0), coarse aggregation completes bucket 0 so t=0
  // keeps bucket 0's min at 10.
  Advance(absl::Seconds(27));  // t=29 (end of bucket 0)
  tracker.Report(NHardwarePages(100));
  Advance(absl::Seconds(1));  // t=30 (start of bucket 1)
  tracker.Report(NHardwarePages(10));
  Advance(absl::Seconds(118));  // t=148: 120s lookback starts at t=29
  tracker.Report(NHardwarePages(10));
  EXPECT_EQ(tracker.MaxMinOverTime(absl::Seconds(120), kBucket),
            NHardwarePages(10));

  // A genuinely sustained level spanning an entire 30s bucket (bucket 6:
  // [180, 210)) raises MaxMinOverTime(5m, 30s) to 80 until it ages out.
  Advance(absl::Seconds(32));  // t=180 (bucket 6)
  tracker.Report(NHardwarePages(80));
  Advance(absl::Seconds(30));  // t=210 (bucket 7)
  tracker.Report(NHardwarePages(10));
  EXPECT_EQ(tracker.MaxMinOverTime(absl::Minutes(5), kBucket),
            NHardwarePages(80));
  EXPECT_EQ(tracker.MaxDiffOverTime(absl::Seconds(60), kBucket),
            NHardwarePages(0));

  Advance(absl::Minutes(5) + kBucket);
  tracker.Report(NHardwarePages(10));
  EXPECT_EQ(tracker.MaxMinOverTime(absl::Minutes(5), kBucket),
            NHardwarePages(10));
}

}  // namespace
}  // namespace tcmalloc_internal
}  // namespace tcmalloc

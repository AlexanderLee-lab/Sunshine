/**
 * @file tests/unit/test_stream_adaptive.cpp
 * @brief Unit tests for the adaptive anti-jitter streaming controller.
 */

// test includes
#include "../tests_common.h"

// local includes
#include "src/stream_adaptive.h"

using namespace std::chrono_literals;

namespace {
  stream::adaptive_controller_t::time_point_t t0() {
    return stream::adaptive_controller_t::time_point_t {10s};
  }
}  // namespace

TEST(StreamAdaptiveTest, DisabledModeIsStrictNoOp) {
  stream::adaptive_controller_t ctrl {{
    .mode = stream::adaptive_mode_e::disabled,
    .base_bitrate_kbps = 15000,
    .min_bitrate_kbps = 4000,
    .base_fec_pct = 20,
    .fec_min_pct = 10,
    .fec_max_pct = 35,
    .idr_cooldown_ms = 250,
  }};

  const auto start = t0();
  EXPECT_FALSE(ctrl.enabled());
  EXPECT_TRUE(ctrl.on_idr_request(start));
  EXPECT_TRUE(ctrl.on_idr_request(start + 10ms));
  EXPECT_TRUE(ctrl.on_idr_request(start + 20ms));
  ctrl.on_loss_stats(10, 200, 42, start + 30ms);
  ctrl.on_rtt_sample(200, 80, 5000, 1, start + 40ms);
  ctrl.on_frame_fec_status(1, 0, 10, 5, 0, 5, start + 50ms);
  EXPECT_EQ(ctrl.target_bitrate_kbps(), 15000);
  EXPECT_EQ(ctrl.target_fec_pct(), 20);
  EXPECT_FALSE(ctrl.congested());
  EXPECT_FALSE(ctrl.consume_deferred_idr(start + 1000ms));
}

TEST(StreamAdaptiveTest, StartupHandshakeIdrIsIgnoredAndFirstRecoveryIsAllowed) {
  stream::adaptive_controller_t ctrl {{
    .mode = stream::adaptive_mode_e::weak_net,
    .base_bitrate_kbps = 15000,
    .min_bitrate_kbps = 4000,
    .base_fec_pct = 20,
    .fec_min_pct = 15,
    .fec_max_pct = 35,
    .idr_cooldown_ms = 300,
  }};

  const auto start = t0();
  // START A handshake 0x0302 must pass through without counting as packet loss.
  EXPECT_TRUE(ctrl.on_idr_request(start));
  EXPECT_FALSE(ctrl.congested());
  EXPECT_EQ(ctrl.snapshot().idr_events_in_window, 0u);

  // Real first recovery 100 ms later must still pass through immediately without cooldown!
  EXPECT_TRUE(ctrl.on_idr_request(start + 100ms));
  EXPECT_FALSE(ctrl.congested());
  EXPECT_EQ(ctrl.snapshot().idr_events_in_window, 1u);

  // Second real IDR inside 2s enters congestion and enforces cooldown.
  EXPECT_FALSE(ctrl.on_idr_request(start + 200ms));
  EXPECT_TRUE(ctrl.congested());
  EXPECT_EQ(ctrl.target_bitrate_kbps(), 10800);  // 15000 * 0.72
}

TEST(StreamAdaptiveTest, SingleBurstWithContinuousRttSamplesReducesOnlyOnce) {
  stream::adaptive_controller_t ctrl {{
    .mode = stream::adaptive_mode_e::weak_net,
    .base_bitrate_kbps = 15000,
    .min_bitrate_kbps = 4000,
    .base_fec_pct = 20,
    .fec_min_pct = 15,
    .fec_max_pct = 35,
    .idr_cooldown_ms = 300,
  }};

  const auto start = t0();
  EXPECT_TRUE(ctrl.on_idr_request(start));         // startup handshake
  EXPECT_TRUE(ctrl.on_idr_request(start + 100ms));  // real IDR #1
  EXPECT_FALSE(ctrl.on_idr_request(start + 200ms)); // real IDR #2 => single drop
  EXPECT_EQ(ctrl.target_bitrate_kbps(), 10800);

  // Repeated healthy RTT samples inside the 2s window MUST NOT drop bitrate again.
  for (int ms = 300; ms <= 2500; ms += 150) {
    ctrl.on_rtt_sample(12, 2, 0, 1, start + std::chrono::milliseconds {ms});
    ctrl.tick(start + std::chrono::milliseconds {ms});
  }
  EXPECT_EQ(ctrl.target_bitrate_kbps(), 10800);
}

TEST(StreamAdaptiveTest, DeduplicatesEnetPacketLossByEpoch) {
  stream::adaptive_controller_t ctrl {{
    .mode = stream::adaptive_mode_e::balanced,
    .base_bitrate_kbps = 15000,
    .min_bitrate_kbps = 4000,
    .base_fec_pct = 20,
    .fec_min_pct = 10,
    .fec_max_pct = 35,
    .idr_cooldown_ms = 200,
  }};

  const auto start = t0();
  ctrl.on_rtt_sample(15, 3, 2500, 100, start);
  EXPECT_EQ(ctrl.target_bitrate_kbps(), 12000);

  // Reading the same ENet epoch repeatedly must NOT trigger another drop.
  for (int i = 1; i <= 10; ++i) {
    ctrl.on_rtt_sample(15, 3, 2500, 100, start + i * 500ms);
  }
  EXPECT_EQ(ctrl.target_bitrate_kbps(), 12000);

  // When a NEW epoch arrives with decaying weighted loss (2500 -> 2000), DO NOT re-drop!
  ctrl.on_rtt_sample(15, 3, 2000, 101, start + 6s);
  EXPECT_EQ(ctrl.target_bitrate_kbps(), 12000);

  // When a NEW epoch worsens (2000 -> 3000), allow one more drop.
  ctrl.on_rtt_sample(15, 3, 3000, 102, start + 12s);
  EXPECT_EQ(ctrl.target_bitrate_kbps(), 9600);
}

TEST(StreamAdaptiveTest, FecMaxZeroAndBandwidthHardCapOverrideFecMin) {
  // fec_min=10, fec_max=0 MUST enforce effective upper bound 0 (never leak fec_min=10).
  stream::adaptive_controller_t zero_max {{
    .mode = stream::adaptive_mode_e::weak_net,
    .base_bitrate_kbps = 15000,
    .min_bitrate_kbps = 4000,
    .base_fec_pct = 20,
    .fec_min_pct = 10,
    .fec_max_pct = 0,
    .idr_cooldown_ms = 200,
  }};
  EXPECT_EQ(zero_max.target_fec_pct(), 0);
  zero_max.on_frame_fec_status(1, 0, 10, 4, 1, 5, t0());
  EXPECT_EQ(zero_max.target_fec_pct(), 0);

  // base_fec=5, fec_min=10, bitrate pinned at floor MUST stay <= 5% (bandwidth hard cap wins).
  stream::adaptive_controller_t low_base {{
    .mode = stream::adaptive_mode_e::balanced,
    .base_bitrate_kbps = 3000,
    .min_bitrate_kbps = 4000,
    .base_fec_pct = 5,
    .fec_min_pct = 10,
    .fec_max_pct = 35,
    .idr_cooldown_ms = 200,
  }};
  EXPECT_LE(low_base.target_fec_pct(), 5);
  low_base.on_frame_fec_status(1, 0, 10, 4, 0, 6, t0());
  EXPECT_LE(low_base.target_fec_pct(), 5);
}

TEST(StreamAdaptiveTest, RapidCachedRttSpikeCountsOnlyOnce) {
  stream::adaptive_controller_t ctrl {{
    .mode = stream::adaptive_mode_e::weak_net,
    .base_bitrate_kbps = 15000,
    .min_bitrate_kbps = 4000,
    .base_fec_pct = 20,
    .fec_min_pct = 15,
    .fec_max_pct = 35,
    .idr_cooldown_ms = 250,
  }};

  const auto start = t0();
  ctrl.on_rtt_sample(10, 2, 0, 1, start);
  // Dense loop polling cached 80ms RTT within 100ms MUST NOT trigger congestion pullback.
  for (int i = 1; i <= 5; ++i) {
    ctrl.on_rtt_sample(80, 25, 0, 1, start + i * 20ms);
  }
  EXPECT_FALSE(ctrl.congested());
  EXPECT_EQ(ctrl.target_bitrate_kbps(), 15000);
}

TEST(StreamAdaptiveTest, FrameFecStatusDistinguishesRecoveredUnrecoverableAndDupes) {
  stream::adaptive_controller_t ctrl {{
    .mode = stream::adaptive_mode_e::balanced,
    .base_bitrate_kbps = 15000,
    .min_bitrate_kbps = 4000,
    .base_fec_pct = 20,
    .fec_min_pct = 10,
    .fec_max_pct = 35,
    .idr_cooldown_ms = 200,
  }};

  const auto start = t0();
  // Clean frame => ignored.
  ctrl.on_frame_fec_status(1, 0, 10, 10, 2, 0, start);
  EXPECT_EQ(ctrl.snapshot().state, stream::adaptive_state_e::steady);

  // Recovered loss => mild jitter pressure, bumps FEC without dropping bitrate yet.
  ctrl.on_frame_fec_status(2, 0, 10, 8, 2, 2, start + 100ms);
  EXPECT_EQ(ctrl.snapshot().state, stream::adaptive_state_e::jitter);
  EXPECT_EQ(ctrl.target_bitrate_kbps(), 15000);

  // Duplicate report for same (frame, block) => ignored.
  ctrl.on_frame_fec_status(2, 0, 10, 8, 2, 2, start + 150ms);
  EXPECT_EQ(ctrl.snapshot().fec_recovered_in_window, 1u);

  // Unrecoverable block => severe congestion, immediate pullback!
  ctrl.on_frame_fec_status(3, 0, 10, 6, 1, 4, start + 200ms);
  EXPECT_TRUE(ctrl.congested());
  EXPECT_EQ(ctrl.target_bitrate_kbps(), 12000);
  EXPECT_EQ(ctrl.snapshot().fec_unrecoverable_in_window, 1u);
}

TEST(StreamAdaptiveTest, HandlesExtremeFecConfigsWithoutUbAndRespectsZero) {
  // Inverted / above-cap FEC config must not trigger std::clamp assertion/UB.
  stream::adaptive_controller_t extreme {{
    .mode = stream::adaptive_mode_e::weak_net,
    .base_bitrate_kbps = 15000,
    .min_bitrate_kbps = 4000,
    .base_fec_pct = 60,
    .fec_min_pct = 60,
    .fec_max_pct = 80,
    .idr_cooldown_ms = 0,
  }};
  const auto start = t0();
  extreme.on_frame_fec_status(1, 0, 10, 4, 1, 5, start);
  EXPECT_LE(extreme.target_fec_pct(), 50);
  // Explicit idr_cooldown_ms == 0 must stay honored even in weak_net!
  EXPECT_TRUE(extreme.on_idr_request(start));
  EXPECT_TRUE(extreme.on_idr_request(start + 10ms));
  EXPECT_TRUE(extreme.on_idr_request(start + 20ms));

  // fec_percentage == 0 must NEVER re-enable FEC during congestion.
  stream::adaptive_controller_t no_fec {{
    .mode = stream::adaptive_mode_e::weak_net,
    .base_bitrate_kbps = 15000,
    .min_bitrate_kbps = 4000,
    .base_fec_pct = 0,
    .fec_min_pct = 15,
    .fec_max_pct = 35,
    .idr_cooldown_ms = 200,
  }};
  no_fec.on_frame_fec_status(1, 0, 10, 4, 0, 6, start);
  EXPECT_EQ(no_fec.target_fec_pct(), 0);
}

TEST(StreamAdaptiveTest, BandwidthBudgetPreventsFecInflatingTotalTrafficAtFloor) {
  stream::adaptive_controller_t ctrl {{
    .mode = stream::adaptive_mode_e::balanced,
    .base_bitrate_kbps = 3000,
    .min_bitrate_kbps = 4000,
    .base_fec_pct = 20,
    .fec_min_pct = 10,
    .fec_max_pct = 35,
    .idr_cooldown_ms = 200,
  }};

  const auto start = t0();
  ctrl.on_frame_fec_status(1, 0, 10, 4, 1, 5, start);
  EXPECT_EQ(ctrl.target_bitrate_kbps(), 3000);
  // Since bitrate is pinned at 3000 kbps, FEC must NOT rise above 20%.
  EXPECT_LE(ctrl.target_fec_pct(), 20);
}

TEST(StreamAdaptiveTest, DeferredIdrDeadlineAndEncoderReinitGrace) {
  stream::adaptive_controller_t ctrl {{
    .mode = stream::adaptive_mode_e::weak_net,
    .base_bitrate_kbps = 15000,
    .min_bitrate_kbps = 4000,
    .base_fec_pct = 20,
    .fec_min_pct = 15,
    .fec_max_pct = 35,
    .idr_cooldown_ms = 300,
  }};

  const auto start = t0();
  EXPECT_TRUE(ctrl.on_idr_request(start));          // startup
  EXPECT_TRUE(ctrl.on_idr_request(start + 100ms));  // real #1
  EXPECT_FALSE(ctrl.on_idr_request(start + 200ms)); // real #2 suppressed
  const auto delay = ctrl.next_deferred_idr_delay(start + 200ms);
  ASSERT_TRUE(delay.has_value());
  EXPECT_GT(delay->count(), 0);
  EXPECT_TRUE(ctrl.consume_deferred_idr(start + 400ms));

  // After encoder reinit, first IDR bypasses cooldown even while congested.
  ctrl.on_encoder_reinit();
  EXPECT_TRUE(ctrl.on_idr_request(start + 450ms));
  EXPECT_EQ(ctrl.current_rate_target().bitrate_kbps, 10800);
  EXPECT_TRUE(ctrl.current_rate_target().congested);
}

TEST(StreamAdaptiveTest, RecoversBitrateAndStepsFecDownGradually) {
  stream::adaptive_controller_t ctrl {{
    .mode = stream::adaptive_mode_e::balanced,
    .base_bitrate_kbps = 15000,
    .min_bitrate_kbps = 4000,
    .base_fec_pct = 20,
    .fec_min_pct = 10,
    .fec_max_pct = 35,
    .idr_cooldown_ms = 200,
  }};

  const auto start = t0();
  ctrl.on_frame_fec_status(1, 0, 10, 4, 1, 5, start);
  EXPECT_EQ(ctrl.target_bitrate_kbps(), 12000);
  EXPECT_EQ(ctrl.target_fec_pct(), 35);

  // Inside hold: stay reduced.
  ctrl.tick(start + 3s);
  EXPECT_EQ(ctrl.target_bitrate_kbps(), 12000);

  // After hold, bitrate climbs back to 15000 gradually; FEC stays elevated until steady long enough,
  // then steps down by 5% increments (never jumps straight from 35 to 20).
  for (int sec = 7; sec <= 12; sec += 2) {
    ctrl.tick(start + std::chrono::seconds {sec});
  }
  EXPECT_EQ(ctrl.target_bitrate_kbps(), 15000);
  // First step down should not plunge to fec_min instantly.
  EXPECT_GE(ctrl.target_fec_pct(), 20);
  for (int sec = 14; sec <= 30; sec += 2) {
    ctrl.tick(start + std::chrono::seconds {sec});
  }
  EXPECT_EQ(ctrl.target_fec_pct(), 10);
}

TEST(StreamAdaptiveTest, RttSpikeDoesNotPoisonBaselineAndTriggersAfterThreeSpikes) {
  stream::adaptive_controller_t ctrl {{
    .mode = stream::adaptive_mode_e::weak_net,
    .base_bitrate_kbps = 15000,
    .min_bitrate_kbps = 4000,
    .base_fec_pct = 20,
    .fec_min_pct = 15,
    .fec_max_pct = 35,
    .idr_cooldown_ms = 250,
  }};

  const auto start = t0();
  for (int i = 0; i < 5; ++i) {
    ctrl.on_rtt_sample(10, 2, 0, 1, start + i * 200ms);
  }
  EXPECT_DOUBLE_EQ(ctrl.snapshot().baseline_rtt_ms, 10.0);

  ctrl.on_rtt_sample(80, 25, 0, 1, start + 1000ms);
  ctrl.on_rtt_sample(80, 25, 0, 1, start + 1200ms);
  EXPECT_DOUBLE_EQ(ctrl.snapshot().baseline_rtt_ms, 10.0);
  EXPECT_EQ(ctrl.snapshot().state, stream::adaptive_state_e::jitter);

  // Third consecutive spike triggers congestion pullback once.
  ctrl.on_rtt_sample(80, 25, 0, 1, start + 1400ms);
  EXPECT_TRUE(ctrl.congested());
  EXPECT_EQ(ctrl.target_bitrate_kbps(), 10800);
  EXPECT_DOUBLE_EQ(ctrl.snapshot().baseline_rtt_ms, 10.0);
}

TEST(StreamAdaptiveTest, LegacyLossStatsDeduplicatesSameLastGoodFrame) {
  stream::adaptive_controller_t ctrl {{
    .mode = stream::adaptive_mode_e::balanced,
    .base_bitrate_kbps = 15000,
    .min_bitrate_kbps = 4000,
    .base_fec_pct = 20,
    .fec_min_pct = 10,
    .fec_max_pct = 35,
    .idr_cooldown_ms = 200,
  }};

  const auto start = t0();
  ctrl.on_loss_stats(3, 500, 99, start);
  EXPECT_EQ(ctrl.target_bitrate_kbps(), 12000);
  // Duplicate report for same lastGoodFrame ignored; bogus elapsed_ms ignored.
  ctrl.on_loss_stats(5, 500, 99, start + 1s);
  ctrl.on_loss_stats(5, 0, 100, start + 2s);
  EXPECT_EQ(ctrl.target_bitrate_kbps(), 12000);
}

TEST(StreamAdaptiveTest, InvalidateRefFramesFallbackRespectsIdrCooldown) {
  stream::adaptive_controller_t ctrl {{
    .mode = stream::adaptive_mode_e::weak_net,
    .base_bitrate_kbps = 15000,
    .min_bitrate_kbps = 4000,
    .base_fec_pct = 20,
    .fec_min_pct = 15,
    .fec_max_pct = 35,
    .idr_cooldown_ms = 300,
  }};

  const auto start = t0();
  EXPECT_TRUE(ctrl.on_invalidate_ref_frames(start, true));
  EXPECT_FALSE(ctrl.on_invalidate_ref_frames(start + 100ms, true));
  EXPECT_TRUE(ctrl.congested());
  EXPECT_EQ(ctrl.snapshot().suppressed_idr_count, 1u);
  EXPECT_TRUE(ctrl.consume_deferred_idr(start + 350ms));
}

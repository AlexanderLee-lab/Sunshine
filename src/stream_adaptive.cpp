/**
 * @file src/stream_adaptive.cpp
 * @brief Session-level adaptive streaming controller for weak and jittery networks.
 */

// header include
#include "stream_adaptive.h"

// standard includes
#include <algorithm>
#include <cmath>

namespace stream {

  using namespace std::chrono_literals;

  namespace {
    constexpr std::size_t MAX_SEEN_FEC_BLOCKS = 128;
    constexpr std::uint32_t ENET_LOSS_THRESHOLD_2PCT = 1310;  // 2% * 65536
  }  // namespace

  adaptive_controller_t::policy_t adaptive_controller_t::make_policy(const adaptive_config_t &cfg) {
    const int base_fec = std::clamp(cfg.base_fec_pct, 0, 100);
    // Normalize user maximum first, then clamp minimum down to it so fec_max=0 is strictly respected.
    const int profile_cap = (cfg.mode == adaptive_mode_e::weak_net) ? 50 : 45;
    const int raw_max = std::clamp(cfg.fec_max_pct, 0, 100);
    const int raw_min = std::clamp(cfg.fec_min_pct, 0, 100);
    const auto cfg_cooldown = std::chrono::milliseconds {std::clamp(cfg.idr_cooldown_ms, 0, 1000)};

    // Respect fec_percentage == 0 strictly: never silently re-enable FEC when user turned it off.
    int fec_min = 0;
    int fec_max = 0;
    if (base_fec > 0) {
      fec_max = std::min(raw_max, profile_cap);
      fec_min = std::min(raw_min, fec_max);
    }

    if (cfg.mode == adaptive_mode_e::weak_net) {
      return {
        .decrease_factor = 0.72,
        .recovery_step_ratio = 0.08,
        .recovery_step_min_kbps = 600,
        .window = 2000ms,
        .decrease_cooldown = 700ms,
        .recovery_hold = 10000ms,
        .recovery_interval = 2500ms,
        .idr_cooldown = cfg_cooldown,
        .rtt_spike_ratio = 1.6,
        .rtt_spike_abs_ms = 25,
        .rtt_var_threshold_ms = 12,
        .fec_jitter_bump = 5,
        .fec_min = fec_min,
        .fec_max = fec_max,
      };
    }

    return {
      .decrease_factor = 0.80,
      .recovery_step_ratio = 0.10,
      .recovery_step_min_kbps = 800,
      .window = 2000ms,
      .decrease_cooldown = 750ms,
      .recovery_hold = 6000ms,
      .recovery_interval = 2000ms,
      .idr_cooldown = cfg_cooldown,
      .rtt_spike_ratio = 1.9,
      .rtt_spike_abs_ms = 35,
      .rtt_var_threshold_ms = 18,
      .fec_jitter_bump = 5,
      .fec_min = fec_min,
      .fec_max = fec_max,
    };
  }

  adaptive_controller_t::adaptive_controller_t(adaptive_config_t cfg):
      mode_(cfg.mode),
      base_bitrate_kbps_(std::max(0, cfg.base_bitrate_kbps)),
      min_bitrate_kbps_(
        cfg.base_bitrate_kbps > 0
          ? std::min(std::max(500, cfg.min_bitrate_kbps), cfg.base_bitrate_kbps)
          : std::max(0, cfg.min_bitrate_kbps)
      ),
      base_fec_pct_(std::clamp(cfg.base_fec_pct, 0, 100)),
      policy_(make_policy(cfg)),
      cached_bitrate_kbps_(std::max(0, cfg.base_bitrate_kbps)),
      cached_fec_pct_(
        cfg.mode == adaptive_mode_e::disabled
          ? std::clamp(cfg.base_fec_pct, 0, 100)
          : cap_fec_for_bandwidth_locked(cfg.base_fec_pct, std::max(0, cfg.base_bitrate_kbps))
      ),
      target_bitrate_kbps_(std::max(0, cfg.base_bitrate_kbps)),
      target_fec_pct_(
        cfg.mode == adaptive_mode_e::disabled
          ? std::clamp(cfg.base_fec_pct, 0, 100)
          : cap_fec_for_bandwidth_locked(cfg.base_fec_pct, std::max(0, cfg.base_bitrate_kbps))
      ) {
  }

  void adaptive_controller_t::prune_windows(time_point_t now) {
    const auto cutoff = now - policy_.window;
    while (!idr_times_.empty() && idr_times_.front() < cutoff) {
      idr_times_.pop_front();
    }
    while (!invalidate_times_.empty() && invalidate_times_.front() < cutoff) {
      invalidate_times_.pop_front();
    }
    while (!fec_recovered_times_.empty() && fec_recovered_times_.front() < cutoff) {
      fec_recovered_times_.pop_front();
    }
    while (!fec_unrecoverable_times_.empty() && fec_unrecoverable_times_.front() < cutoff) {
      fec_unrecoverable_times_.pop_front();
    }
    while (!loss_samples_.empty() && loss_samples_.front().at < cutoff) {
      loss_samples_.pop_front();
    }
  }

  std::int64_t adaptive_controller_t::sum_loss_locked() const {
    std::int64_t total = 0;
    for (const auto &sample : loss_samples_) {
      total += sample.count;
    }
    return total;
  }

  bool adaptive_controller_t::is_rtt_spiking_locked() const {
    if (last_rtt_ms_ == 0 || baseline_rtt_ms_ <= 0.0) {
      return false;
    }
    const bool high_var = last_rtt_var_ms_ >= policy_.rtt_var_threshold_ms;
    const double rtt = static_cast<double>(last_rtt_ms_);
    const bool elevated = rtt >= baseline_rtt_ms_ * policy_.rtt_spike_ratio &&
                          (rtt - baseline_rtt_ms_) >= static_cast<double>(policy_.rtt_spike_abs_ms);
    return elevated && high_var;
  }

  int adaptive_controller_t::cap_fec_for_bandwidth_locked(int candidate_fec_pct, int target_bitrate_kbps) const {
    if (base_fec_pct_ == 0 || policy_.fec_max == 0) {
      return 0;
    }
    candidate_fec_pct = std::clamp(candidate_fec_pct, policy_.fec_min, policy_.fec_max);
    if (base_bitrate_kbps_ <= 0 || target_bitrate_kbps <= 0) {
      return std::min(candidate_fec_pct, base_fec_pct_);
    }
    // Bandwidth hard cap takes precedence over fec_min so congestion never raises total wire traffic.
    const std::int64_t budget = static_cast<std::int64_t>(base_bitrate_kbps_) * (100 + base_fec_pct_);
    const std::int64_t max_allowed_fec = std::max<std::int64_t>(0, (budget / target_bitrate_kbps) - 100);
    return static_cast<int>(std::min<std::int64_t>(candidate_fec_pct, std::min<std::int64_t>(max_allowed_fec, policy_.fec_max)));
  }

  void adaptive_controller_t::record_evidence_locked(bool severe, time_point_t now) {
    last_pressure_ = now;
    steady_since_ = {};
    if (severe) {
      ++severe_evidence_seq_;
    }
  }

  void adaptive_controller_t::publish_locked(adaptive_state_e new_state, int new_bitrate_kbps, int new_fec_pct, time_point_t now) {
    if (base_bitrate_kbps_ > 0) {
      new_bitrate_kbps = std::clamp(new_bitrate_kbps, min_bitrate_kbps_, base_bitrate_kbps_);
    }
    new_fec_pct = cap_fec_for_bandwidth_locked(new_fec_pct, new_bitrate_kbps);

    const bool rate_changed = (new_bitrate_kbps != target_bitrate_kbps_) ||
                              ((new_state == adaptive_state_e::congested) != (state_ == adaptive_state_e::congested));
    const bool changed = rate_changed || (new_state != state_) || (new_fec_pct != target_fec_pct_);

    state_ = new_state;
    target_bitrate_kbps_ = new_bitrate_kbps;
    target_fec_pct_ = new_fec_pct;

    if (rate_changed) {
      ++rate_version_;
      cached_rate_version_.store(rate_version_, std::memory_order_release);
    }
    cached_bitrate_kbps_.store(target_bitrate_kbps_, std::memory_order_relaxed);
    cached_fec_pct_.store(target_fec_pct_, std::memory_order_relaxed);
    cached_congested_.store(state_ == adaptive_state_e::congested, std::memory_order_relaxed);

    if (changed) {
      pending_change_log_ = true;
      last_log_ = now;
    }
  }

  void adaptive_controller_t::evaluate_locked(time_point_t now) {
    prune_windows(now);

    const auto idr_count = idr_times_.size();
    const auto inv_count = invalidate_times_.size();
    const auto fec_rec_count = fec_recovered_times_.size();
    const auto fec_unrec_count = fec_unrecoverable_times_.size();
    const auto loss_total = sum_loss_locked();
    const bool rtt_spike = is_rtt_spiking_locked();

    const bool severe_pressure = (idr_count >= 2) ||
                                 (inv_count >= 2) ||
                                 (fec_unrec_count >= 1) ||
                                 (loss_total >= 2) ||
                                 (fec_rec_count >= 4) ||
                                 (rtt_spike && (idr_count >= 1 || inv_count >= 1 || fec_rec_count >= 1 || loss_total >= 1)) ||
                                 (consecutive_rtt_spikes_ >= 3) ||
                                 ctrl_loss_epoch_active_;
    const bool mild_pressure = (idr_count == 1) ||
                               (inv_count == 1) ||
                               (fec_rec_count >= 1) ||
                               (loss_total == 1) ||
                               rtt_spike;

    adaptive_state_e next_state = state_;
    int next_bitrate = target_bitrate_kbps_;
    int next_fec = target_fec_pct_;

    if (severe_pressure) {
      next_state = adaptive_state_e::congested;
      next_fec = policy_.fec_max;

      const bool has_new_evidence = (severe_evidence_seq_ > last_decrease_evidence_seq_);
      const bool cooldown_ok = (last_decrease_ == time_point_t {}) ||
                               ((now - last_decrease_) >= policy_.decrease_cooldown);
      if (has_new_evidence && cooldown_ok && base_bitrate_kbps_ > 0) {
        const auto reduced = static_cast<std::int64_t>(
          std::llround(static_cast<double>(target_bitrate_kbps_) * policy_.decrease_factor)
        );
        next_bitrate = static_cast<int>(std::max<std::int64_t>(min_bitrate_kbps_, reduced));
        last_decrease_ = now;
        last_decrease_evidence_seq_ = severe_evidence_seq_;
        last_bitrate_recovery_ = now;
        last_fec_recovery_ = now;
      } else if (has_new_evidence && !cooldown_ok) {
        // Absorb additional reports belonging to the same burst cooldown so one cluster does not re-drop.
        last_decrease_evidence_seq_ = severe_evidence_seq_;
      }
    } else if (mild_pressure) {
      const bool in_hold = (last_pressure_ != time_point_t {}) &&
                           ((now - last_pressure_) < policy_.recovery_hold);
      next_state = (state_ == adaptive_state_e::congested && in_hold)
                     ? adaptive_state_e::congested
                     : adaptive_state_e::jitter;
      if (base_fec_pct_ > 0) {
        const int jitter_target = std::max(base_fec_pct_, policy_.fec_min + policy_.fec_jitter_bump);
        next_fec = std::clamp(jitter_target, policy_.fec_min, policy_.fec_max);
      }
    } else {
      const bool quiet_enough = (last_pressure_ == time_point_t {}) ||
                                ((now - last_pressure_) >= policy_.recovery_hold);
      if (quiet_enough) {
        if (steady_since_ == time_point_t {}) {
          steady_since_ = now;
        }
        next_state = adaptive_state_e::steady;
        if (base_bitrate_kbps_ > 0 && target_bitrate_kbps_ < base_bitrate_kbps_) {
          const bool recovery_due = (last_bitrate_recovery_ == time_point_t {}) ||
                                    ((now - last_bitrate_recovery_) >= policy_.recovery_interval);
          if (recovery_due) {
            const std::int64_t step = std::max<std::int64_t>(
              policy_.recovery_step_min_kbps,
              static_cast<std::int64_t>(std::llround(static_cast<double>(base_bitrate_kbps_) * policy_.recovery_step_ratio))
            );
            next_bitrate = static_cast<int>(std::min<std::int64_t>(base_bitrate_kbps_, static_cast<std::int64_t>(target_bitrate_kbps_) + step));
            last_bitrate_recovery_ = now;
          }
        } else if (base_fec_pct_ > 0 && target_fec_pct_ > policy_.fec_min) {
          // Only ramp FEC down after sustained steady period (and strictly 5% per step).
          const bool steady_long_enough = (now - steady_since_) >= policy_.recovery_hold;
          const bool fec_due = (last_fec_recovery_ == time_point_t {}) ||
                               ((now - last_fec_recovery_) >= policy_.recovery_interval);
          if (steady_long_enough && fec_due) {
            next_fec = std::max(policy_.fec_min, target_fec_pct_ - 5);
            last_fec_recovery_ = now;
          }
        }
      } else {
        next_state = (state_ == adaptive_state_e::congested)
                       ? adaptive_state_e::congested
                       : adaptive_state_e::jitter;
      }
    }

    publish_locked(next_state, next_bitrate, next_fec, now);
  }

  bool adaptive_controller_t::gate_idr_locked(time_point_t now) {
    // Never suppress the very first recovery after stream start or encoder reinit.
    if (first_recovery_grace_ || !has_emitted_idr_) {
      first_recovery_grace_ = false;
      has_emitted_idr_ = true;
      last_idr_emit_ = now;
      deferred_idr_ = false;
      return true;
    }

    const bool enforce_cooldown = (state_ == adaptive_state_e::congested) &&
                                  (policy_.idr_cooldown > 0ms);
    if (enforce_cooldown && ((now - last_idr_emit_) < policy_.idr_cooldown)) {
      deferred_idr_ = true;
      ++suppressed_idr_count_;
      return false;
    }

    last_idr_emit_ = now;
    deferred_idr_ = false;
    return true;
  }

  void adaptive_controller_t::on_frame_fec_status(
    std::uint32_t frame_index,
    std::uint8_t block_index,
    std::uint16_t total_data_packets,
    std::uint16_t received_data_packets,
    std::uint16_t received_parity_packets,
    std::uint16_t missing_packets_before_highest,
    time_point_t now
  ) {
    if (!enabled() || total_data_packets == 0) {
      return;
    }
    std::lock_guard lock {mutex_};
    const auto key = std::make_pair(frame_index, block_index);
    if (std::find(seen_fec_blocks_.begin(), seen_fec_blocks_.end(), key) != seen_fec_blocks_.end()) {
      return;
    }
    seen_fec_blocks_.push_back(key);
    if (seen_fec_blocks_.size() > MAX_SEEN_FEC_BLOCKS) {
      seen_fec_blocks_.pop_front();
    }

    // Reject malformed reports where received data exceeds total data packets.
    if (received_data_packets > total_data_packets) {
      return;
    }
    const std::uint32_t total_received = static_cast<std::uint32_t>(received_data_packets) +
                                         static_cast<std::uint32_t>(received_parity_packets);
    const bool unrecoverable = total_received < total_data_packets;
    const bool recovered = !unrecoverable && (received_data_packets < total_data_packets || missing_packets_before_highest > 0);
    if (!unrecoverable && !recovered) {
      return;
    }

    if (unrecoverable) {
      fec_unrecoverable_times_.push_back(now);
      record_evidence_locked(true, now);
    } else {
      fec_recovered_times_.push_back(now);
      prune_windows(now);
      record_evidence_locked(fec_recovered_times_.size() >= 4, now);
    }
    evaluate_locked(now);
  }

  void adaptive_controller_t::on_loss_stats(std::int32_t loss_count, std::int32_t elapsed_ms, std::int32_t last_good_frame, time_point_t now) {
    if (!enabled() || loss_count <= 0 || elapsed_ms <= 0 || elapsed_ms > 60000) {
      return;
    }
    std::lock_guard lock {mutex_};
    // Deduplicate repeated legacy stats reports anchored to the same lastGoodFrame.
    if (has_last_loss_good_frame_ && last_good_frame == last_loss_good_frame_) {
      return;
    }
    has_last_loss_good_frame_ = true;
    last_loss_good_frame_ = last_good_frame;

    loss_samples_.push_back({now, loss_count});
    prune_windows(now);
    record_evidence_locked(sum_loss_locked() >= 2, now);
    evaluate_locked(now);
  }

  void adaptive_controller_t::on_rtt_sample(
    std::uint32_t rtt_ms,
    std::uint32_t rtt_var_ms,
    std::uint32_t ctrl_packet_loss,
    std::uint32_t ctrl_loss_epoch,
    time_point_t now
  ) {
    if (!enabled()) {
      return;
    }
    std::lock_guard lock {mutex_};
    last_rtt_var_ms_ = rtt_var_ms;

    // Only treat ENet packetLoss as new congestion evidence when its epoch advances AND loss
    // newly crosses the threshold or worsens (avoids re-dropping on decaying historical weighted averages).
    if (!has_ctrl_loss_epoch_ || ctrl_loss_epoch != last_ctrl_loss_epoch_) {
      const bool was_active = ctrl_loss_epoch_active_;
      const std::uint32_t prev_loss = last_ctrl_loss_;
      has_ctrl_loss_epoch_ = true;
      last_ctrl_loss_epoch_ = ctrl_loss_epoch;
      last_ctrl_loss_ = ctrl_packet_loss;
      ctrl_loss_epoch_active_ = (ctrl_packet_loss >= ENET_LOSS_THRESHOLD_2PCT);
      if (ctrl_loss_epoch_active_ && (!was_active || ctrl_packet_loss > prev_loss)) {
        record_evidence_locked(true, now);
      }
    }

    if (rtt_ms > 0) {
      const bool rtt_changed = (rtt_ms != last_rtt_ms_);
      last_rtt_ms_ = rtt_ms;
      const double sample = static_cast<double>(rtt_ms);
      const bool high_var = rtt_var_ms >= policy_.rtt_var_threshold_ms;
      const bool sample_spiking = baseline_rtt_ms_ > 0.0 &&
                                  sample >= baseline_rtt_ms_ * policy_.rtt_spike_ratio &&
                                  (sample - baseline_rtt_ms_) >= static_cast<double>(policy_.rtt_spike_abs_ms);
      if (baseline_rtt_ms_ <= 0.0) {
        baseline_rtt_ms_ = sample;
      } else if (sample < baseline_rtt_ms_) {
        baseline_rtt_ms_ = baseline_rtt_ms_ * 0.6 + sample * 0.4;
      } else if (rtt_changed && state_ == adaptive_state_e::steady && !high_var && !sample_spiking) {
        baseline_rtt_ms_ = baseline_rtt_ms_ * 0.95 + sample * 0.05;
      }

      if (sample_spiking && high_var) {
        // Rate-limit RTT spike counting so dense input events cannot count one cached ENet RTT three times.
        const bool new_spike_sample = (last_rtt_spike_counted_ == time_point_t {}) ||
                                      rtt_changed ||
                                      ((now - last_rtt_spike_counted_) >= 180ms);
        if (new_spike_sample && ((last_rtt_spike_counted_ == time_point_t {}) || ((now - last_rtt_spike_counted_) >= 150ms))) {
          last_rtt_spike_counted_ = now;
          ++consecutive_rtt_spikes_;
          if (consecutive_rtt_spikes_ == 3) {
            record_evidence_locked(true, now);
          } else {
            last_pressure_ = now;
            steady_since_ = {};
          }
        }
      } else {
        consecutive_rtt_spikes_ = 0;
        last_rtt_spike_counted_ = {};
      }
    }

    evaluate_locked(now);
  }

  bool adaptive_controller_t::on_idr_request(time_point_t now) {
    if (!enabled()) {
      return true;
    }
    std::lock_guard lock {mutex_};
    // Moonlight's START A sends an initial 0x0302 IDR request as part of handshake.
    // Always pass it through without counting it as packet loss or starting cooldown pressure.
    if (!startup_idr_seen_) {
      startup_idr_seen_ = true;
      last_idr_emit_ = now;
      has_emitted_idr_ = true;
      deferred_idr_ = false;
      return true;
    }

    idr_times_.push_back(now);
    prune_windows(now);
    record_evidence_locked(idr_times_.size() >= 2, now);
    evaluate_locked(now);
    return gate_idr_locked(now);
  }

  void adaptive_controller_t::on_idr_emitted(time_point_t now) {
    if (!enabled()) {
      return;
    }
    std::lock_guard lock {mutex_};
    has_emitted_idr_ = true;
    last_idr_emit_ = now;
    deferred_idr_ = false;
  }

  void adaptive_controller_t::on_encoder_reinit() {
    if (!enabled()) {
      return;
    }
    std::lock_guard lock {mutex_};
    first_recovery_grace_ = true;
    deferred_idr_ = false;
  }

  bool adaptive_controller_t::on_invalidate_ref_frames(time_point_t now, bool fallback_to_idr) {
    if (!enabled()) {
      return true;
    }
    std::lock_guard lock {mutex_};
    invalidate_times_.push_back(now);
    prune_windows(now);
    record_evidence_locked(invalidate_times_.size() >= 2, now);
    evaluate_locked(now);
    return fallback_to_idr ? gate_idr_locked(now) : true;
  }

  void adaptive_controller_t::tick(time_point_t now) {
    if (!enabled()) {
      return;
    }
    std::lock_guard lock {mutex_};
    evaluate_locked(now);
  }

  std::optional<std::chrono::milliseconds> adaptive_controller_t::next_deferred_idr_delay(time_point_t now) const {
    if (!enabled()) {
      return std::nullopt;
    }
    std::lock_guard lock {mutex_};
    if (!deferred_idr_) {
      return std::nullopt;
    }
    const auto elapsed = now - last_idr_emit_;
    if (elapsed >= policy_.idr_cooldown) {
      return 0ms;
    }
    return std::chrono::duration_cast<std::chrono::milliseconds>(policy_.idr_cooldown - elapsed + 1ms);
  }

  bool adaptive_controller_t::consume_deferred_idr(time_point_t now) {
    if (!enabled()) {
      return false;
    }
    std::lock_guard lock {mutex_};
    if (!deferred_idr_) {
      return false;
    }
    if ((now - last_idr_emit_) >= policy_.idr_cooldown) {
      deferred_idr_ = false;
      last_idr_emit_ = now;
      ++deferred_idr_flushed_count_;
      return true;
    }
    return false;
  }

  bool adaptive_controller_t::consume_change_log(adaptive_snapshot_t &out, time_point_t now) {
    if (!enabled()) {
      return false;
    }
    std::lock_guard lock {mutex_};
    if (!pending_change_log_) {
      return false;
    }
    pending_change_log_ = false;
    last_log_ = now;
    prune_windows(now);
    out = {
      .state = state_,
      .target_bitrate_kbps = target_bitrate_kbps_,
      .target_fec_pct = target_fec_pct_,
      .congested = state_ == adaptive_state_e::congested,
      .idr_events_in_window = idr_times_.size(),
      .invalidate_events_in_window = invalidate_times_.size(),
      .fec_recovered_in_window = fec_recovered_times_.size(),
      .fec_unrecoverable_in_window = fec_unrecoverable_times_.size(),
      .loss_count_in_window = sum_loss_locked(),
      .rtt_ms = last_rtt_ms_,
      .rtt_var_ms = last_rtt_var_ms_,
      .baseline_rtt_ms = baseline_rtt_ms_,
      .suppressed_idr_count = suppressed_idr_count_,
      .deferred_idr_flushed_count = deferred_idr_flushed_count_,
    };
    return true;
  }

  adaptive_rate_target_t adaptive_controller_t::current_rate_target() const noexcept {
    std::lock_guard lock {mutex_};
    return {
      .version = rate_version_,
      .bitrate_kbps = target_bitrate_kbps_,
      .base_bitrate_kbps = base_bitrate_kbps_,
      .min_bitrate_kbps = min_bitrate_kbps_,
      .congested = state_ == adaptive_state_e::congested,
    };
  }

  adaptive_snapshot_t adaptive_controller_t::snapshot() const {
    std::lock_guard lock {mutex_};
    return {
      .state = state_,
      .target_bitrate_kbps = target_bitrate_kbps_,
      .target_fec_pct = target_fec_pct_,
      .congested = state_ == adaptive_state_e::congested,
      .idr_events_in_window = idr_times_.size(),
      .invalidate_events_in_window = invalidate_times_.size(),
      .fec_recovered_in_window = fec_recovered_times_.size(),
      .fec_unrecoverable_in_window = fec_unrecoverable_times_.size(),
      .loss_count_in_window = sum_loss_locked(),
      .rtt_ms = last_rtt_ms_,
      .rtt_var_ms = last_rtt_var_ms_,
      .baseline_rtt_ms = baseline_rtt_ms_,
      .suppressed_idr_count = suppressed_idr_count_,
      .deferred_idr_flushed_count = deferred_idr_flushed_count_,
    };
  }

}  // namespace stream

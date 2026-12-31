/**
 * @file src/stream_adaptive.h
 * @brief Session-level adaptive streaming controller for weak and jittery networks.
 */
#pragma once

// standard includes
#include <atomic>
#include <chrono>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <utility>

namespace stream {

  /**
   * @brief Operating profile for host-side adaptive anti-jitter control.
   */
  enum class adaptive_mode_e : int {
    disabled = 0,  ///< Keep static negotiated bitrate, FEC percentage, and immediate IDR behavior.
    balanced = 1,  ///< Moderate bitrate pullback, adaptive FEC, and short IDR cooldown on bursts.
    weak_net = 2,  ///< Stronger burst suppression for jittery wireless and WAN links.
  };

  /**
   * @brief Current congestion classification produced by the adaptive controller.
   */
  enum class adaptive_state_e : int {
    steady = 0,  ///< Stable path with no recent loss or jitter spikes.
    jitter = 1,  ///< Elevated RTT variance or isolated recovered loss event.
    congested = 2,  ///< Active unrecoverable loss, burst IDR, or sustained RTT/loss pressure.
  };

  /**
   * @brief Static configuration passed when constructing an adaptive session controller.
   */
  struct adaptive_config_t {
    adaptive_mode_e mode = adaptive_mode_e::disabled;
    int base_bitrate_kbps = 0;  ///< Effective ceiling (min of client request and host max_bitrate).
    int min_bitrate_kbps = 4000;  ///< Floor below which adaptive pullback will not reduce bitrate.
    int base_fec_pct = 20;  ///< Configured baseline FEC percentage (0 keeps FEC disabled).
    int fec_min_pct = 10;  ///< Lower bound used during sustained steady conditions.
    int fec_max_pct = 35;  ///< Upper bound used during burst loss or jitter spikes.
    int idr_cooldown_ms = 250;  ///< Minimum gap between consecutive IDR frames while congested (0 disables).
  };

  /**
   * @brief Lock-free readable rate-control target applied on encoder startup/reinit and live updates.
   */
  struct adaptive_rate_target_t {
    std::uint64_t version = 0;  ///< Monotonic version incremented whenever target changes.
    int bitrate_kbps = 0;  ///< Current target average bitrate in kbps.
    int base_bitrate_kbps = 0;  ///< Session ceiling in kbps.
    int min_bitrate_kbps = 0;  ///< Session floor in kbps.
    bool congested = false;  ///< True when burst headroom should be tightened.
  };

  /**
   * @brief Point-in-time snapshot exported for telemetry logs and unit tests.
   */
  struct adaptive_snapshot_t {
    adaptive_state_e state = adaptive_state_e::steady;
    int target_bitrate_kbps = 0;
    int target_fec_pct = 0;
    bool congested = false;
    std::size_t idr_events_in_window = 0;
    std::size_t invalidate_events_in_window = 0;
    std::size_t fec_recovered_in_window = 0;
    std::size_t fec_unrecoverable_in_window = 0;
    std::int64_t loss_count_in_window = 0;
    std::uint32_t rtt_ms = 0;
    std::uint32_t rtt_var_ms = 0;
    double baseline_rtt_ms = 0.0;
    std::uint64_t suppressed_idr_count = 0;
    std::uint64_t deferred_idr_flushed_count = 0;
  };

  /**
   * @brief Per-session adaptive bitrate, adaptive FEC, and IDR-pacing controller.
   *
   * Works with unmodified Moonlight clients using `SS_FRAME_FEC_PTYPE` (0x5502),
   * `IDX_REQUEST_IDR_FRAME`, `IDX_INVALIDATE_REF_FRAMES`, legacy `IDX_LOSS_STATS`,
   * and ENet RTT/jitter/loss epoch samples.
   *
   * Hot-path reads (`target_bitrate_kbps()`, `target_fec_pct()`, `congested()`,
   * `current_rate_target()`) are lock-free atomics.
   */
  class adaptive_controller_t {
  public:
    using clock_t = std::chrono::steady_clock;
    using time_point_t = clock_t::time_point;

    explicit adaptive_controller_t(adaptive_config_t cfg);

    /**
     * @brief Record a native Moonlight `SS_FRAME_FEC_PTYPE` (0x5502) per-block status report.
     *
     * Deduplicates by `(frame_index, block_index)` and distinguishes FEC-recovered blocks
     * (mild loss signal before a frame drops) from unrecoverable blocks (severe loss signal).
     */
    void on_frame_fec_status(
      std::uint32_t frame_index,
      std::uint8_t block_index,
      std::uint16_t total_data_packets,
      std::uint16_t received_data_packets,
      std::uint16_t received_parity_packets,
      std::uint16_t missing_packets_before_highest,
      time_point_t now
    );

    /**
     * @brief Record a legacy client `IDX_LOSS_STATS` report.
     *
     * Ignores zero/negative counts and invalid report intervals.
     */
    void on_loss_stats(std::int32_t loss_count, std::int32_t elapsed_ms, std::int32_t last_good_frame, time_point_t now);

    /**
     * @brief Record a periodic ENet control-peer RTT, variance, and packet-loss epoch sample.
     *
     * Deduplicates `ctrl_packet_loss` by `ctrl_loss_epoch` so ENet's 10 s smoothed ratio
     * cannot repeatedly trigger multiplicative decreases on every loop iteration.
     */
    void on_rtt_sample(
      std::uint32_t rtt_ms,
      std::uint32_t rtt_var_ms,
      std::uint32_t ctrl_packet_loss,
      std::uint32_t ctrl_loss_epoch,
      time_point_t now
    );

    /**
     * @brief Record an incoming client IDR request and decide whether to emit immediately.
     *
     * Startup handshakes and the first recovery after encoder start/reinit are always allowed
     * immediately and never counted as congestion. When suppressed during active congestion,
     * a deferred IDR is guaranteed to flush once cooldown expires.
     *
     * @return True to emit the IDR frame now, false if coalesced into the cooldown window.
     */
    bool on_idr_request(time_point_t now);

    /**
     * @brief Confirm that an IDR frame was actually emitted/submitted by the encoder.
     *
     * Updates cooldown timestamps and clears any redundant pending deferred IDR.
     */
    void on_idr_emitted(time_point_t now);

    /**
     * @brief Reset startup/reinit recovery grace so the first post-reinit IDR is never throttled.
     */
    void on_encoder_reinit();

    /**
     * @brief Record an incoming `IDX_INVALIDATE_REF_FRAMES` request.
     *
     * @param fallback_to_idr True when the active encoder cannot honor native RFI and falls back to IDR.
     * @return True if the request should be forwarded immediately, false if coalesced into IDR cooldown.
     */
    bool on_invalidate_ref_frames(time_point_t now, bool fallback_to_idr = false);

    /**
     * @brief Advance sliding windows and AIMD recovery timers without introducing new loss decreases.
     */
    void tick(time_point_t now);

    /**
     * @brief Return remaining wait until a suppressed deferred IDR is ready to flush.
     */
    std::optional<std::chrono::milliseconds> next_deferred_idr_delay(time_point_t now) const;

    /**
     * @brief Check whether a previously suppressed IDR is now ready to emit.
     */
    bool consume_deferred_idr(time_point_t now);

    /**
     * @brief Consume a pending rate-control or state-change telemetry snapshot.
     */
    bool consume_change_log(adaptive_snapshot_t &out, time_point_t now);

    /**
     * @brief Read the current lock-free rate-control target for encoder startup, reinit, or live updates.
     */
    adaptive_rate_target_t current_rate_target() const noexcept;

    /**
     * @brief Read a full thread-safe snapshot for tests and diagnostics.
     */
    adaptive_snapshot_t snapshot() const;

    bool enabled() const noexcept {
      return mode_ != adaptive_mode_e::disabled;
    }

    int target_bitrate_kbps() const noexcept {
      return cached_bitrate_kbps_.load(std::memory_order_relaxed);
    }

    int target_fec_pct() const noexcept {
      return cached_fec_pct_.load(std::memory_order_relaxed);
    }

    bool congested() const noexcept {
      return cached_congested_.load(std::memory_order_relaxed);
    }

    int base_bitrate_kbps() const noexcept {
      return base_bitrate_kbps_;
    }

    int min_bitrate_kbps() const noexcept {
      return min_bitrate_kbps_;
    }

  private:
    struct loss_sample_t {
      time_point_t at;
      std::int32_t count;
    };

    struct policy_t {
      double decrease_factor;
      double recovery_step_ratio;
      int recovery_step_min_kbps;
      std::chrono::milliseconds window;
      std::chrono::milliseconds decrease_cooldown;
      std::chrono::milliseconds recovery_hold;
      std::chrono::milliseconds recovery_interval;
      std::chrono::milliseconds idr_cooldown;
      double rtt_spike_ratio;
      std::uint32_t rtt_spike_abs_ms;
      std::uint32_t rtt_var_threshold_ms;
      int fec_jitter_bump;
      int fec_min;
      int fec_max;
    };

    static policy_t make_policy(const adaptive_config_t &cfg);
    void prune_windows(time_point_t now);
    void record_evidence_locked(bool severe, time_point_t now);
    void evaluate_locked(time_point_t now);
    void publish_locked(adaptive_state_e new_state, int new_bitrate_kbps, int new_fec_pct, time_point_t now);
    int cap_fec_for_bandwidth_locked(int candidate_fec_pct, int target_bitrate_kbps) const;
    bool gate_idr_locked(time_point_t now);
    std::int64_t sum_loss_locked() const;
    bool is_rtt_spiking_locked() const;

    const adaptive_mode_e mode_;
    const int base_bitrate_kbps_;
    const int min_bitrate_kbps_;
    const int base_fec_pct_;
    const policy_t policy_;

    std::atomic<int> cached_bitrate_kbps_;
    std::atomic<int> cached_fec_pct_;
    std::atomic<bool> cached_congested_ {false};
    std::atomic<std::uint64_t> cached_rate_version_ {1};

    mutable std::mutex mutex_;
    adaptive_state_e state_ = adaptive_state_e::steady;
    int target_bitrate_kbps_;
    int target_fec_pct_;
    std::uint64_t rate_version_ = 1;

    std::deque<time_point_t> idr_times_;
    std::deque<time_point_t> invalidate_times_;
    std::deque<time_point_t> fec_recovered_times_;
    std::deque<time_point_t> fec_unrecoverable_times_;
    std::deque<loss_sample_t> loss_samples_;
    std::deque<std::pair<std::uint32_t, std::uint8_t>> seen_fec_blocks_;

    bool has_last_loss_good_frame_ = false;
    std::int32_t last_loss_good_frame_ = 0;

    std::uint32_t last_rtt_ms_ = 0;
    std::uint32_t last_rtt_var_ms_ = 0;
    std::uint32_t last_ctrl_loss_ = 0;
    std::uint32_t last_ctrl_loss_epoch_ = 0;
    bool has_ctrl_loss_epoch_ = false;
    bool ctrl_loss_epoch_active_ = false;
    std::uint32_t consecutive_rtt_spikes_ = 0;
    time_point_t last_rtt_spike_counted_ {};
    double baseline_rtt_ms_ = 0.0;

    std::uint64_t severe_evidence_seq_ = 0;
    std::uint64_t last_decrease_evidence_seq_ = 0;

    bool startup_idr_seen_ = false;
    bool first_recovery_grace_ = true;
    bool has_emitted_idr_ = false;
    bool deferred_idr_ = false;
    time_point_t last_idr_emit_ {};
    time_point_t last_pressure_ {};
    time_point_t last_decrease_ {};
    time_point_t last_bitrate_recovery_ {};
    time_point_t last_fec_recovery_ {};
    time_point_t last_log_ {};
    time_point_t steady_since_ {};
    bool pending_change_log_ = false;
    std::uint64_t suppressed_idr_count_ = 0;
    std::uint64_t deferred_idr_flushed_count_ = 0;
  };

}  // namespace stream

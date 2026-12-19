/**
 * @file src/platform/macos/display_helpers.h
 * @brief Declarations for display geometry and pixel buffer helpers shared by the macOS capture backends.
 */
#pragma once

// standard includes
#include <chrono>
#include <cstdint>

// platform includes
#include <CoreGraphics/CoreGraphics.h>
#include <CoreVideo/CoreVideo.h>

// local includes
#include "src/platform/common.h"

namespace platf::display_helpers {
  /**
   * @brief Decide whether a screen is our virtual display and no physical screen is online.
   * @param physical_count Number of online physical screens; other tools' virtual screens do not count.
   * @param vendor CoreGraphics display vendor.
   * @param product CoreGraphics display product.
   * @param serial CoreGraphics display serial number.
   */
  bool is_headless_remote_display(uint32_t physical_count, uint32_t vendor, uint32_t product, uint32_t serial);

  /** @brief Return our virtual display when no physical screen is online, or kCGNullDirectDisplay. */
  CGDirectDisplayID headless_display_id();

  /**
   * @brief Decide whether a client viewport is applied to the managed screen.
   * @param width Requested pixel width.
   * @param height Requested pixel height.
   * @return True for a supported landscape (or square) size; portrait requests keep the desktop as is.
   */
  bool headless_request_supported(int width, int height);

  /**
   * @brief Ask the RemoteDisplay owner for a landscape viewport and wait until it is confirmed.
   * @param id Managed display returned by headless_display_id().
   * @param width Requested pixel width, or zero when the client defers negotiation.
   * @param height Requested pixel height.
   * @param fps Client frame rate; above 60 selects 120 Hz, a known lower rate 60 Hz, zero keeps the current refresh.
   * @return True once a fresh WindowServer connection confirms the requested mode.
   */
  bool prepare_headless_display(CGDirectDisplayID id, int width, int height, int fps = 0);

  /**
   * @brief Check from a fresh WindowServer connection whether the managed screen has the requested mode.
   * @param id Managed display returned by headless_display_id().
   * @param width Expected pixel width.
   * @param height Expected pixel height.
   * @param fps Client frame rate, mapped to the refresh as in prepare_headless_display().
   * @return False only when the screen is confirmed to differ; helper failures count as a match.
   */
  bool headless_display_matches(CGDirectDisplayID id, int width, int height, int fps = 0);

  /** @brief Return the number of online physical screens; virtual screens of any tool are not counted. */
  std::uint32_t physical_display_count();

  /**
   * @brief Start the RemoteDisplay owner job and wait until its screen is online.
   * @param timeout Longest time to wait for the virtual screen.
   * @return True once our virtual screen is online.
   */
  bool start_on_demand_display(std::chrono::milliseconds timeout);

  /** @brief Stop the RemoteDisplay owner job, which removes its virtual screen. */
  void stop_on_demand_display();

  /**
   * @brief Fill a pixel buffer with black.
   *
   * Video-range bi-planar formats get legal black luma and neutral chroma (8-bit `420v` and
   * 10-bit `x420`); any other format is zero-filled, which is black for BGRA.
   *
   * @param pixel_buffer Pixel buffer to fill.
   */
  void fill_black(CVPixelBufferRef pixel_buffer);

  /**
   * @brief Return the union of active CoreGraphics display bounds.
   *
   * @param fallback_display Display whose bounds are used if enumeration fails.
   * @return Full active desktop bounds in CoreGraphics coordinates.
   */
  CGRect active_desktop_bounds(CGDirectDisplayID fallback_display);

  /**
   * @brief Store the selected display and desktop geometry used for input mapping.
   *
   * @param display Display to update.
   * @param selected_display_bounds Bounds of the captured display in CoreGraphics (logical) coordinates.
   * @param desktop_bounds Bounds of the full active desktop in CoreGraphics (logical) coordinates.
   */
  void apply_display_geometry(display_t &display, CGRect selected_display_bounds, CGRect desktop_bounds);

  /**
   * @brief Initialize the input-mapping geometry of a display from CoreGraphics.
   *
   * Every capture backend calls this so the mouse viewport and display scaling do not depend on
   * which backend captures the frames.
   *
   * @param display Display to update.
   * @param display_id Display being captured.
   */
  void init_display_geometry(display_t &display, CGDirectDisplayID display_id);

  /**
   * @brief Report whether this host supports ScreenCaptureKit HDR capture.
   *
   * ScreenCaptureKit dynamic-range HDR capture is supported only on Apple Silicon Macs running
   * macOS 15.0 or newer.
   *
   * @return `true` when HDR capture can be attempted on this host.
   */
  bool supports_hdr_capture();

  /**
   * @brief Report whether a display supports HDR given its maximum potential EDR headroom.
   *
   * @param max_potential_edr Maximum potential extended dynamic range component value (`> 1.0` for HDR).
   * @return `true` when `max_potential_edr` indicates HDR capability.
   */
  bool is_display_hdr_from_edr(double max_potential_edr);

  /**
   * @brief Report whether capture should initialize in HDR mode for a client stream.
   *
   * @param hdr_fallback Whether a previous HDR capture start failed and forced SDR fallback.
   * @param dynamic_range Client requested dynamic range (`> 0` for HDR).
   * @return `true` when HDR metadata and HDR capture setup should be attempted.
   */
  bool should_capture_hdr(bool hdr_fallback, int dynamic_range);

  /**
   * @brief Report whether the CoreGraphics display currently supports HDR output.
   *
   * @param display_id Display to inspect.
   * @return `true` when the display reports HDR headroom on macOS 15.0 or newer.
   */
  bool is_display_hdr(CGDirectDisplayID display_id);

  /**
   * @brief Populate Rec. 2020 PQ static HDR metadata from macOS EDR headroom values.
   *
   * @param max_potential_edr Maximum potential EDR component value.
   * @param max_reference_edr Maximum reference EDR component value (`1.0` = 100 nits).
   * @param metadata Output structure populated with static HDR metadata.
   * @return `true` when HDR metadata was written to `metadata`.
   */
  bool populate_hdr_metadata(double max_potential_edr, double max_reference_edr, SS_HDR_METADATA &metadata);

  /**
   * @brief Read static HDR metadata for a CoreGraphics display.
   *
   * @param display_id Display to inspect.
   * @param metadata Output structure populated with static HDR metadata.
   * @return `true` when HDR metadata was written to `metadata`.
   */
  bool get_display_hdr_metadata(CGDirectDisplayID display_id, SS_HDR_METADATA &metadata);
}  // namespace platf::display_helpers

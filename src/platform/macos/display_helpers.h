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
}  // namespace platf::display_helpers

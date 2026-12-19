/**
 * @file tests/unit/platform/macos/test_display_helpers.mm
 * @brief Unit tests for src/platform/macos/display_helpers.*.
 */
// Only compile these tests on macOS
#ifdef __APPLE__
  // test includes
  #include "../../../tests_common.h"

  // standard includes
  #include <algorithm>
  #include <cmath>
  #include <cstdint>
  #include <cstring>
  #include <future>
  #include <limits>
  #include <memory>

  // platform includes
  #import <CoreGraphics/CoreGraphics.h>
  #import <CoreVideo/CoreVideo.h>
  #import <VideoToolbox/VideoToolbox.h>

  // local includes
  #import "tools/mac-remote-display/remote-display-state.h"

  #include <src/display_device.h>
  #include <src/platform/macos/av_img_t.h>
  #include <src/platform/macos/display_helpers.h>

namespace {
  /**
   * @brief Minimal display used to observe the geometry helpers.
   */
  struct test_display_t: platf::display_t {
    platf::capture_e capture(const push_captured_image_cb_t &, const pull_free_image_cb_t &, const std::atomic<bool> *) override {
      return platf::capture_e::ok;
    }

    std::shared_ptr<platf::img_t> alloc_img() override {
      return nullptr;
    }

    int dummy_img(platf::img_t *) override {
      return 0;
    }
  };

  /**
   * @brief Create an IOSurface-backed pixel buffer.
   *
   * @param format Pixel format of the buffer.
   * @return Retained pixel buffer, or nullptr on failure.
   */
  CVPixelBufferRef make_pixel_buffer(OSType format) {
    NSDictionary *attrs = @{
      (NSString *) kCVPixelBufferIOSurfacePropertiesKey: @ {},
    };
    CVPixelBufferRef pixel_buffer = nullptr;
    CVPixelBufferCreate(kCFAllocatorDefault, 64, 32, format, (__bridge CFDictionaryRef) attrs, &pixel_buffer);
    return pixel_buffer;
  }

  /**
   * @brief Check that every visible sample of a plane holds the expected value.
   *
   * @tparam T Sample storage type.
   * @param pixel_buffer Locked pixel buffer.
   * @param plane Plane index.
   * @param expected Expected sample value.
   * @return `true` when every sample matches.
   */
  template<class T>
  bool plane_is(CVPixelBufferRef pixel_buffer, std::size_t plane, T expected) {
    const auto *base = static_cast<const std::uint8_t *>(CVPixelBufferGetBaseAddressOfPlane(pixel_buffer, plane));
    const auto bytes_per_row = CVPixelBufferGetBytesPerRowOfPlane(pixel_buffer, plane);
    // Chroma planes interleave Cb and Cr, so a row holds two samples per chroma pixel.
    const auto samples_per_row = CVPixelBufferGetWidthOfPlane(pixel_buffer, plane) * (plane == 0 ? 1 : 2);
    for (std::size_t y = 0; y < CVPixelBufferGetHeightOfPlane(pixel_buffer, plane); ++y) {
      const auto *row = reinterpret_cast<const T *>(base + y * bytes_per_row);
      for (std::size_t x = 0; x < samples_per_row; ++x) {
        if (row[x] != expected) {
          return false;
        }
      }
    }
    return true;
  }

  /**
   * @brief Convert a pixel buffer to BGRA and read back its first pixel.
   *
   * @param source Pixel buffer to convert.
   * @param bgra Receives the blue, green, red and alpha components.
   * @return `true` when the conversion succeeded.
   */
  bool first_pixel_as_bgra(CVPixelBufferRef source, std::uint8_t (&bgra)[4]) {
    VTPixelTransferSessionRef session = nullptr;
    if (VTPixelTransferSessionCreate(kCFAllocatorDefault, &session) != noErr) {
      return false;
    }

    CVPixelBufferRef destination = make_pixel_buffer(kCVPixelFormatType_32BGRA);
    const bool ok = destination && VTPixelTransferSessionTransferImage(session, source, destination) == noErr;
    if (ok) {
      CVPixelBufferLockBaseAddress(destination, kCVPixelBufferLock_ReadOnly);
      const auto *pixel = static_cast<const std::uint8_t *>(CVPixelBufferGetBaseAddress(destination));
      std::copy_n(pixel, 4, bgra);
      CVPixelBufferUnlockBaseAddress(destination, kCVPixelBufferLock_ReadOnly);
    }

    if (destination) {
      CVPixelBufferRelease(destination);
    }
    VTPixelTransferSessionInvalidate(session);
    CFRelease(session);
    return ok;
  }

  /**
   * @brief Fill a buffer of the given format with black and check it converts to RGB black.
   *
   * @param format Pixel format under test.
   */
  void expect_converts_to_black(OSType format) {
    CVPixelBufferRef pixel_buffer = make_pixel_buffer(format);
    ASSERT_NE(pixel_buffer, nullptr);
    platf::display_helpers::fill_black(pixel_buffer);

    std::uint8_t bgra[4] {};
    ASSERT_TRUE(first_pixel_as_bgra(pixel_buffer, bgra));
    EXPECT_LE(bgra[0], 1);
    EXPECT_LE(bgra[1], 1);
    EXPECT_LE(bgra[2], 1);

    CVPixelBufferRelease(pixel_buffer);
  }
}  // namespace

TEST(HeadlessDisplay, MatchesManagedScreenWithoutPhysicalScreens) {
  using platf::display_helpers::is_headless_remote_display;
  // The first argument counts physical screens only; other tools' virtual screens do not count.
  EXPECT_TRUE(is_headless_remote_display(0, 0xeeee, 0x5244, 0x20261007));
  EXPECT_FALSE(is_headless_remote_display(1, 0xeeee, 0x5244, 0x20261007));
  EXPECT_FALSE(is_headless_remote_display(0, 0x4352, 0x5244, 0x20261007));
  EXPECT_FALSE(is_headless_remote_display(0, 0, 0x5244, 0x20261007));
  EXPECT_FALSE(is_headless_remote_display(0, 0xeeee, 0, 0x20261007));
  EXPECT_FALSE(is_headless_remote_display(0, 0xeeee, 0x5244, 0));
}

TEST(HeadlessDisplay, CountsVirtualScreensAsNotPhysical) {
  CGDirectDisplayID ids[16] {};
  uint32_t count {};
  ASSERT_EQ(CGGetOnlineDisplayList(16, ids, &count), kCGErrorSuccess);
  std::uint32_t physical {};
  for (uint32_t i = 0; i < count; ++i) {
    if (isRemoteDisplay(ids[i])) {
      EXPECT_TRUE(isVirtualDisplay(ids[i]));
    }
    physical += isVirtualDisplay(ids[i]) ? 0 : 1;
  }
  EXPECT_EQ(platf::display_helpers::physical_display_count(), physical);
  if (const auto id = platf::display_helpers::headless_display_id()) {
    EXPECT_TRUE(isRemoteDisplay(id));
    EXPECT_EQ(physical, 0u);
  }
}

TEST(HeadlessDisplay, AppliesOnlySupportedLandscapeRequests) {
  using platf::display_helpers::headless_request_supported;
  EXPECT_TRUE(headless_request_supported(1920, 1200));
  EXPECT_TRUE(headless_request_supported(2048, 2048));
  EXPECT_FALSE(headless_request_supported(1668, 2420));
  EXPECT_FALSE(headless_request_supported(0, 0));
  EXPECT_FALSE(headless_request_supported(7681, 1080));
}

TEST(HeadlessDisplay, StreamGuardRestoresOnlyConfirmedChangesAFewTimes) {
  using display_device::headless_guard_should_correct;
  using namespace std::chrono_literals;
  // A single mismatched check may be a screen still settling.
  EXPECT_FALSE(headless_guard_should_correct(1, 0, 60s));
  EXPECT_TRUE(headless_guard_should_correct(2, 0, 60s));
  // A fresh request gets time to land before another one.
  EXPECT_FALSE(headless_guard_should_correct(2, 0, 9s));
  EXPECT_TRUE(headless_guard_should_correct(2, 2, 10s));
  // Another program that keeps changing the screen wins after three restores.
  EXPECT_FALSE(headless_guard_should_correct(5, 3, 60s));
}

TEST(HeadlessDisplay, CheckReportsMismatchWithoutSwitching) {
  if (!std::getenv("SUNSHINE_TEST_HEADLESS_DISPLAY")) {
    GTEST_SKIP() << "Requires a dedicated managed virtual display";
  }
  const auto id = platf::display_helpers::headless_display_id();
  ASSERT_NE(id, kCGNullDirectDisplay);
  const auto initial = CGDisplayCopyDisplayMode(id);
  ASSERT_NE(initial, nullptr);
  const int width = CGDisplayModeGetPixelWidth(initial);
  const int height = CGDisplayModeGetPixelHeight(initial);
  const int rate = static_cast<int>(CGDisplayModeGetRefreshRate(initial) + 0.5);
  CFRelease(initial);
  EXPECT_TRUE(platf::display_helpers::headless_display_matches(id, width, height, rate));
  EXPECT_FALSE(platf::display_helpers::headless_display_matches(id, width == 1280 ? 1600 : 1280, 720, rate));
}

TEST(HeadlessDisplay, SwitchesRealDesktopBetweenClientViewports) {
  using display_device::configure_headless_display;
  if (!std::getenv("SUNSHINE_TEST_HEADLESS_DISPLAY")) {
    GTEST_SKIP() << "Requires a dedicated managed virtual display";
  }
  const auto id = CGMainDisplayID();
  const auto initial = CGDisplayCopyDisplayMode(id);
  ASSERT_NE(initial, nullptr);
  const int width = CGDisplayModeGetPixelWidth(initial);
  const int height = CGDisplayModeGetPixelHeight(initial);
  const double rate = CGDisplayModeGetRefreshRate(initial);
  CFRelease(initial);
  // Production negotiates on a network thread while AppKit dispatches display
  // reconfiguration on the main run loop.
  auto session = std::async(std::launch::async, [&] {
    ASSERT_TRUE(configure_headless_display(0, 0));
    auto restore = util::fail_guard([&] {
      configure_headless_display(width, height);
    });
    auto verify = [&](int w, int h) {
      auto mode = CGDisplayCopyDisplayMode(id);
      ASSERT_NE(mode, nullptr);
      EXPECT_EQ(CGDisplayModeGetPixelWidth(mode), w);
      EXPECT_EQ(CGDisplayModeGetPixelHeight(mode), h);
      EXPECT_EQ(CGDisplayModeGetWidth(mode), w);
      EXPECT_EQ(CGDisplayModeGetHeight(mode), h);
      EXPECT_DOUBLE_EQ(CGDisplayModeGetRefreshRate(mode), rate);
      CFRelease(mode);
    };
    EXPECT_TRUE(configure_headless_display(1920, 1200));
    verify(1920, 1200);
    EXPECT_TRUE(configure_headless_display(1640, 2360));
    verify(1920, 1200);
    for (auto [w, h] : {std::pair {2560, 1600}, {1582, 934}, {1582, 934}, {width, height}}) {
      EXPECT_TRUE(configure_headless_display(w, h));
      verify(w, h);
    }
    // The client frame rate picks the refresh: above 60 fps uses 120 Hz, otherwise 60 Hz.
    auto verify_rate = [&](double expected) {
      auto mode = CGDisplayCopyDisplayMode(id);
      ASSERT_NE(mode, nullptr);
      EXPECT_DOUBLE_EQ(CGDisplayModeGetRefreshRate(mode), expected);
      CFRelease(mode);
    };
    EXPECT_TRUE(configure_headless_display(width, height, 120));
    verify_rate(120);
    EXPECT_TRUE(configure_headless_display(width, height, 30));
    verify_rate(60);
    EXPECT_TRUE(configure_headless_display(width, height, static_cast<int>(rate)));
    verify(width, height);
    EXPECT_TRUE(configure_headless_display(9000, 0));
    verify(width, height);
  });
  while (session.wait_for(std::chrono::milliseconds(10)) != std::future_status::ready) {
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
  }
  session.get();
}

TEST(DisplayHelpers, FillBlack8BitVideoRangeUsesLegalBlackAndNeutralChroma) {
  CVPixelBufferRef pixel_buffer = make_pixel_buffer(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
  ASSERT_NE(pixel_buffer, nullptr);
  platf::display_helpers::fill_black(pixel_buffer);

  CVPixelBufferLockBaseAddress(pixel_buffer, kCVPixelBufferLock_ReadOnly);
  EXPECT_TRUE(plane_is<std::uint8_t>(pixel_buffer, 0, 16));
  EXPECT_TRUE(plane_is<std::uint8_t>(pixel_buffer, 1, 128));
  CVPixelBufferUnlockBaseAddress(pixel_buffer, kCVPixelBufferLock_ReadOnly);

  CVPixelBufferRelease(pixel_buffer);
}

TEST(DisplayHelpers, FillBlack10BitVideoRangeUsesLegalBlackAndNeutralChroma) {
  CVPixelBufferRef pixel_buffer = make_pixel_buffer(kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange);
  ASSERT_NE(pixel_buffer, nullptr);
  platf::display_helpers::fill_black(pixel_buffer);

  CVPixelBufferLockBaseAddress(pixel_buffer, kCVPixelBufferLock_ReadOnly);
  EXPECT_TRUE(plane_is<std::uint16_t>(pixel_buffer, 0, 64 << 6));
  EXPECT_TRUE(plane_is<std::uint16_t>(pixel_buffer, 1, 512 << 6));
  CVPixelBufferUnlockBaseAddress(pixel_buffer, kCVPixelBufferLock_ReadOnly);

  CVPixelBufferRelease(pixel_buffer);
}

TEST(DisplayHelpers, FillBlackZeroFillsPackedFormats) {
  CVPixelBufferRef pixel_buffer = make_pixel_buffer(kCVPixelFormatType_32BGRA);
  ASSERT_NE(pixel_buffer, nullptr);

  CVPixelBufferLockBaseAddress(pixel_buffer, 0);
  std::memset(CVPixelBufferGetBaseAddress(pixel_buffer), 0xff, CVPixelBufferGetDataSize(pixel_buffer));
  CVPixelBufferUnlockBaseAddress(pixel_buffer, 0);

  platf::display_helpers::fill_black(pixel_buffer);

  CVPixelBufferLockBaseAddress(pixel_buffer, kCVPixelBufferLock_ReadOnly);
  const auto *base = static_cast<const std::uint8_t *>(CVPixelBufferGetBaseAddress(pixel_buffer));
  const auto bytes = CVPixelBufferGetBytesPerRow(pixel_buffer) * CVPixelBufferGetHeight(pixel_buffer);
  EXPECT_TRUE(std::all_of(base, base + bytes, [](std::uint8_t value) {
    return value == 0;
  }));
  CVPixelBufferUnlockBaseAddress(pixel_buffer, kCVPixelBufferLock_ReadOnly);

  CVPixelBufferRelease(pixel_buffer);
}

TEST(DisplayHelpers, FilledBuffersConvertToRgbBlack) {
  expect_converts_to_black(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
  expect_converts_to_black(kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange);
}

TEST(DisplayHelpers, ScaledDisplayKeepsPhysicalSizeAndUsesLogicalBounds) {
  test_display_t display;
  display.width = 3024;
  display.height = 1964;

  platf::display_helpers::apply_display_geometry(display, CGRectMake(0, 0, 1512, 982), CGRectMake(0, 0, 1512, 982));

  EXPECT_EQ(display.width, 3024);
  EXPECT_EQ(display.height, 1964);
  EXPECT_EQ(display.offset_x, 0);
  EXPECT_EQ(display.offset_y, 0);
  EXPECT_EQ(display.logical_width, 1512);
  EXPECT_EQ(display.logical_height, 982);
  EXPECT_EQ(display.env_logical_width, 1512);
  EXPECT_EQ(display.env_logical_height, 982);
  EXPECT_EQ(display.env_width, 1512);
  EXPECT_EQ(display.env_height, 982);
}

TEST(DisplayHelpers, SecondaryDisplayUsesItsOriginWithinTheDesktop) {
  test_display_t display;

  // A 1920x1080 display placed left of and slightly below a 1512x982 main display.
  const auto selected = CGRectMake(-1920, 120, 1920, 1080);
  const auto desktop = CGRectUnion(selected, CGRectMake(0, 0, 1512, 982));
  platf::display_helpers::apply_display_geometry(display, selected, desktop);

  EXPECT_EQ(display.offset_x, -1920);
  EXPECT_EQ(display.offset_y, 120);
  EXPECT_EQ(display.logical_width, 1920);
  EXPECT_EQ(display.logical_height, 1080);
  EXPECT_EQ(display.env_offset_x, -1920);
  EXPECT_EQ(display.env_offset_y, 0);
  EXPECT_EQ(display.env_logical_width, 3432);
  EXPECT_EQ(display.env_logical_height, 1200);
  EXPECT_EQ(display.env_width, 3432);
  EXPECT_EQ(display.env_height, 1200);
}

TEST(DisplayHelpers, InitDisplayGeometryMatchesCoreGraphics) {
  const auto display_id = CGMainDisplayID();
  const auto selected = CGDisplayBounds(display_id);
  const auto desktop = platf::display_helpers::active_desktop_bounds(display_id);

  // The desktop always contains the selected display (headless runners may report no displays).
  if (!CGRectIsEmpty(selected)) {
    EXPECT_TRUE(CGRectContainsRect(desktop, selected));
  }

  test_display_t display;
  platf::display_helpers::init_display_geometry(display, display_id);

  EXPECT_EQ(display.offset_x, static_cast<int>(selected.origin.x));
  EXPECT_EQ(display.offset_y, static_cast<int>(selected.origin.y));
  EXPECT_EQ(display.logical_width, static_cast<int>(selected.size.width));
  EXPECT_EQ(display.logical_height, static_cast<int>(selected.size.height));
  EXPECT_EQ(display.env_offset_x, static_cast<int>(desktop.origin.x));
  EXPECT_EQ(display.env_offset_y, static_cast<int>(desktop.origin.y));
  EXPECT_EQ(display.env_logical_width, static_cast<int>(desktop.size.width));
  EXPECT_EQ(display.env_logical_height, static_cast<int>(desktop.size.height));
}

TEST(HeadlessDisplay, MapsClientRefreshRatesToSupportedVirtualDisplayModes) {
  EXPECT_EQ(remoteDisplayTargetHz(0), 0u);
  EXPECT_EQ(remoteDisplayTargetHz(30), 60u);
  EXPECT_EQ(remoteDisplayTargetHz(60), 60u);
  EXPECT_EQ(remoteDisplayTargetHz(90), 90u);
  EXPECT_EQ(remoteDisplayTargetHz(120), 120u);
  EXPECT_EQ(remoteDisplayTargetHz(144), 144u);
  EXPECT_EQ(remoteDisplayTargetHz(165), 144u);
  EXPECT_TRUE(isSupportedRemoteDisplayHz(30));
  EXPECT_TRUE(isSupportedRemoteDisplayHz(90));
  EXPECT_TRUE(isSupportedRemoteDisplayHz(144));
  EXPECT_FALSE(isSupportedRemoteDisplayHz(75));
}

TEST(DisplayHelpers, AvPixelBufSupportsUnlockedHardwarePassthrough) {
  CVPixelBufferRef pixel_buffer = make_pixel_buffer(kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange);
  ASSERT_NE(pixel_buffer, nullptr);
  CMVideoFormatDescriptionRef format_desc = nullptr;
  ASSERT_EQ(CMVideoFormatDescriptionCreateForImageBuffer(kCFAllocatorDefault, pixel_buffer, &format_desc), noErr);
  CMSampleTimingInfo timing = {kCMTimeInvalid, kCMTimeInvalid, kCMTimeInvalid};
  CMSampleBufferRef sample_buffer = nullptr;
  ASSERT_EQ(CMSampleBufferCreateForImageBuffer(kCFAllocatorDefault, pixel_buffer, YES, nullptr, nullptr, format_desc, &timing, &sample_buffer), noErr);
  CFRelease(format_desc);

  {
    platf::av_pixel_buf_t unlocked(sample_buffer, false);
    EXPECT_FALSE(unlocked.locked);
    EXPECT_EQ(unlocked.buf, pixel_buffer);
    EXPECT_EQ(unlocked.data(), nullptr);
  }
  {
    platf::av_pixel_buf_t locked(sample_buffer, true);
    EXPECT_TRUE(locked.locked);
    EXPECT_EQ(locked.buf, pixel_buffer);
  }

  CFRelease(sample_buffer);
  CVPixelBufferRelease(pixel_buffer);
}

TEST(DisplayHelpers, HdrDetectionFromEdrHeadroom) {
  EXPECT_FALSE(platf::display_helpers::is_display_hdr_from_edr(1.0));
  EXPECT_FALSE(platf::display_helpers::is_display_hdr_from_edr(0.5));
  EXPECT_FALSE(platf::display_helpers::is_display_hdr_from_edr(std::numeric_limits<double>::quiet_NaN()));
  EXPECT_FALSE(platf::display_helpers::is_display_hdr_from_edr(std::numeric_limits<double>::infinity()));
  EXPECT_TRUE(platf::display_helpers::is_display_hdr_from_edr(1.5));
  EXPECT_TRUE(platf::display_helpers::is_display_hdr_from_edr(16.0));
}

TEST(DisplayHelpers, PopulateHdrMetadataRejectsSdrAndZeroesOutput) {
  SS_HDR_METADATA metadata;
  std::memset(&metadata, 0xff, sizeof(metadata));

  EXPECT_FALSE(platf::display_helpers::populate_hdr_metadata(1.0, 1.0, metadata));
  EXPECT_EQ(metadata.maxDisplayLuminance, 0);
  EXPECT_EQ(metadata.minDisplayLuminance, 0);
  EXPECT_EQ(metadata.displayPrimaries[0].x, 0);
  EXPECT_EQ(metadata.whitePoint.x, 0);
}

TEST(DisplayHelpers, PopulateHdrMetadataUsesRec2020PqDefaultsAndClampsReferenceLuminance) {
  SS_HDR_METADATA metadata {};
  ASSERT_TRUE(platf::display_helpers::populate_hdr_metadata(2.0, 1.0, metadata));

  EXPECT_EQ(metadata.displayPrimaries[0].x, 35400);
  EXPECT_EQ(metadata.displayPrimaries[0].y, 14600);
  EXPECT_EQ(metadata.displayPrimaries[1].x, 8500);
  EXPECT_EQ(metadata.displayPrimaries[1].y, 39850);
  EXPECT_EQ(metadata.displayPrimaries[2].x, 6550);
  EXPECT_EQ(metadata.displayPrimaries[2].y, 2300);
  EXPECT_EQ(metadata.whitePoint.x, 15635);
  EXPECT_EQ(metadata.whitePoint.y, 16450);
  EXPECT_EQ(metadata.maxDisplayLuminance, 1000);
  EXPECT_EQ(metadata.minDisplayLuminance, 50);
  EXPECT_EQ(metadata.maxFullFrameLuminance, 0);

  SS_HDR_METADATA xdr_metadata {};
  ASSERT_TRUE(platf::display_helpers::populate_hdr_metadata(16.0, 16.0, xdr_metadata));
  EXPECT_EQ(xdr_metadata.maxDisplayLuminance, 1600);
  EXPECT_EQ(xdr_metadata.minDisplayLuminance, 50);
  EXPECT_EQ(xdr_metadata.maxFullFrameLuminance, 0);

  SS_HDR_METADATA clamped_metadata {};
  ASSERT_TRUE(platf::display_helpers::populate_hdr_metadata(200.0, 200.0, clamped_metadata));
  EXPECT_EQ(clamped_metadata.maxDisplayLuminance, 10000);
}

TEST(DisplayHelpers, ShouldCaptureHdrRequiresClientHdrAndNoFallback) {
  EXPECT_FALSE(platf::display_helpers::should_capture_hdr(false, 0));
  EXPECT_FALSE(platf::display_helpers::should_capture_hdr(true, 0));
  EXPECT_FALSE(platf::display_helpers::should_capture_hdr(true, 1));
  EXPECT_TRUE(platf::display_helpers::should_capture_hdr(false, 1));
}
#endif

/**
 * @file tools/mac-remote-display/status.m
 * @brief Read macOS permissions, codec capabilities and display state for the control shell.
 */
#import <AVFoundation/AVFoundation.h>
#import <Cocoa/Cocoa.h>
#import <CoreGraphics/CoreGraphics.h>
#import <VideoToolbox/VideoToolbox.h>

extern bool CGPreflightPostEventAccess(void) __attribute__((weak_import));
extern bool CGPreflightScreenCaptureAccess(void) __attribute__((weak_import));

static NSString *permissionState(BOOL granted) {
  return granted ? @"granted" : @"denied";
}

static NSString *microphoneState(void) {
  switch ([AVCaptureDevice authorizationStatusForMediaType:AVMediaTypeAudio]) {
    case AVAuthorizationStatusAuthorized:
      return @"granted";
    case AVAuthorizationStatusNotDetermined:
      return @"not_determined";
    default:
      return @"denied";
  }
}

static NSArray *displayState(void) {
  uint32_t count = 0;
  if (CGGetOnlineDisplayList(0, NULL, &count) != kCGErrorSuccess) {
    return @[];
  }
  NSMutableArray *displays = [NSMutableArray arrayWithCapacity:count];
  if (count == 0) {
    return displays;
  }
  NSMutableData *storage = [NSMutableData dataWithLength:sizeof(CGDirectDisplayID) * count];
  CGDirectDisplayID *ids = storage.mutableBytes;
  if (CGGetOnlineDisplayList(count, ids, &count) != kCGErrorSuccess) {
    return @[];
  }
  for (uint32_t index = 0; index < count; ++index) {
    CGDirectDisplayID id = ids[index];
    CGDisplayModeRef mode = CGDisplayCopyDisplayMode(id);
    if (!mode) {
      continue;
    }
    [displays addObject:@{
      @"id": @(id),
      @"main": @(CGDisplayIsMain(id) != 0),
      @"width": @(CGDisplayModeGetPixelWidth(mode)),
      @"height": @(CGDisplayModeGetPixelHeight(mode)),
      @"refresh_hz": @(CGDisplayModeGetRefreshRate(mode)),
      @"vendor": @(CGDisplayVendorNumber(id)),
      @"product": @(CGDisplayModelNumber(id)),
      @"serial": @(CGDisplaySerialNumber(id)),
    }];
    CFRelease(mode);
  }
  return displays;
}

int main(void) {
  @autoreleasepool {
    BOOL screenRecording = CGPreflightScreenCaptureAccess == NULL || CGPreflightScreenCaptureAccess();
    BOOL input = CGPreflightPostEventAccess == NULL || CGPreflightPostEventAccess();
    NSDictionary *payload = @{
      @"permissions": @{
        @"screen_recording": permissionState(screenRecording),
        @"input": permissionState(input),
        @"microphone": microphoneState(),
      },
      @"decode": @{
        @"h264_hw": @(VTIsHardwareDecodeSupported(kCMVideoCodecType_H264)),
        @"hevc_hw": @(VTIsHardwareDecodeSupported(kCMVideoCodecType_HEVC)),
        @"av1_hw": @(VTIsHardwareDecodeSupported(kCMVideoCodecType_AV1)),
      },
      @"displays": displayState(),
    };
    NSError *error = nil;
    NSData *data = [NSJSONSerialization dataWithJSONObject:payload options:0 error:&error];
    if (!data) {
      fprintf(stderr, "Cannot serialize status: %s\n", error.localizedDescription.UTF8String);
      return 1;
    }
    fwrite(data.bytes, 1, data.length, stdout);
    fputc('\n', stdout);
  }
  return 0;
}

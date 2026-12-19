/**
 * @file tools/mac-remote-display/session-mode.m
 * @brief Negotiate a 1:1 desktop with the persistent virtual display owner.
 */
#import "remote-display-state.h"

#import <CoreGraphics/CoreGraphics.h>
#include <math.h>

/** @brief Check both the backing pixels and the size used for input coordinates. */
static BOOL matches(CGDisplayModeRef mode, NSUInteger width, NSUInteger height) {
  return mode && CGDisplayModeGetPixelWidth(mode) == width && CGDisplayModeGetPixelHeight(mode) == height &&
         CGDisplayModeGetWidth(mode) == width && CGDisplayModeGetHeight(mode) == height;
}

/**
 * @brief Report success (0), a pending switch or mismatch (1), or an unusable request (2).
 * A fresh connection to WindowServer sees the mode table published by the owner.
 *
 * --request publishes the wanted mode to the RemoteDisplay owner, the only process that
 * switches the screen. --check (and the legacy --apply) only report the current state:
 * a mode set by this short-lived helper would compete with the owner.
 */
int main(int argc, const char *argv[]) {
  @autoreleasepool {
    // Optional sixth argument: target refresh rate (30, 60, 90, 120 or 144); 0 keeps the current rate.
    if (argc != 5 && argc != 6) {
      return 2;
    }
    unsigned long wanted = argc == 6 ? strtoul(argv[5], NULL, 10) : 0;
    if (wanted != 0 && !isSupportedRemoteDisplayHz((unsigned int) wanted)) {
      return 2;
    }
    BOOL publish = strcmp(argv[1], "--request") == 0;
    if (!publish && strcmp(argv[1], "--check") != 0 && strcmp(argv[1], "--apply") != 0) {
      return 2;
    }
    // Only our virtual screen is adjusted, and only while no physical screen is online.
    CGDirectDisplayID display = headlessRemoteDisplay();
    if (!display || display != strtoul(argv[2], NULL, 10)) {
      return 2;
    }
    NSUInteger width = strtoul(argv[3], NULL, 10), height = strtoul(argv[4], NULL, 10);
    if (width < 256 || width > 7680 || height < 256 || height > 4320) {
      return 2;
    }
    CGDisplayModeRef current = CGDisplayCopyDisplayMode(display);
    if (!current) {
      return 2;
    }
    double currentHz = CGDisplayModeGetRefreshRate(current);
    double hz = wanted ? (double) wanted : currentHz;
    BOOL ready = matches(current, width, height) && fabs(currentHz - hz) < 0.01;
    CFRelease(current);
    if (ready) {
      return 0;
    }
    if (hz < 1.0 || !isSupportedRemoteDisplayHz((unsigned int) lround(hz)) || fabs(hz - (double) lround(hz)) > 0.01) {
      return 2;
    }
    if (publish) {
      NSString *path = [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Application Support/RemoteDisplay"];
      int dir = open(path.fileSystemRepresentation, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
      if (dir < 0) {
        return 2;
      }
      struct stat status;
      BOOL ok = fstat(dir, &status) == 0 && status.st_uid == getuid() && (status.st_mode & 077) == 0 &&
                writeRemoteDisplayState(dir, "mode", width, height, (unsigned int) lround(hz));
      close(dir);
      return ok ? 1 : 2;
    }
    return 1;
  }
}

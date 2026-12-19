#import "remote-display-state.h"

#import <Cocoa/Cocoa.h>
#import <CoreGraphics/CoreGraphics.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

// Private CoreGraphics API. Resolve classes and selectors before using them.
@interface CGVirtualDisplayMode: NSObject
- (instancetype)initWithWidth:(NSUInteger)width height:(NSUInteger)height refreshRate:(CGFloat)refreshRate;
@end
@interface CGVirtualDisplaySettings: NSObject
@property (nonatomic) unsigned int hiDPI;
@property (retain, nonatomic) NSArray *modes;
@end
@interface CGVirtualDisplayDescriptor: NSObject
@property (retain, nonatomic) NSString *name;
@property (nonatomic) unsigned int maxPixelsHigh;
@property (nonatomic) unsigned int maxPixelsWide;
@property (nonatomic) CGSize sizeInMillimeters;
@property (nonatomic) unsigned int serialNum;
@property (nonatomic) unsigned int productID;
@property (nonatomic) unsigned int vendorID;
@end
@interface CGVirtualDisplay: NSObject
@property (readonly, nonatomic) CGDirectDisplayID displayID;
- (instancetype)initWithDescriptor:(CGVirtualDisplayDescriptor *)descriptor;
- (BOOL)applySettings:(CGVirtualDisplaySettings *)settings;
@end

static const unsigned long kMaxWidth = 7680, kMaxHeight = 4320;
static volatile sig_atomic_t gStop = 0;
static Class gModeClass, gSettingsClass, gDescriptorClass, gDisplayClass;
static int gStateDirectory = -1;

static void stopSignal(int sig) {
  (void) sig;
  gStop = 1;
}

static void wakeMainRunLoop(void) {
  CFRunLoopRef mainLoop = CFRunLoopGetMain();
  if (mainLoop) {
    CFRunLoopStop(mainLoop);
  }
}

static void timerTick(CFRunLoopTimerRef timer, void *info) {
  (void) timer;
  (void) info;
}

static void pump(double seconds) {
  CFRunLoopRunInMode(kCFRunLoopDefaultMode, seconds, false);
}

static BOOL onlineDisplays(CGDirectDisplayID **ids, uint32_t *count) {
  *ids = NULL;
  *count = 0;
  CGError error = CGGetOnlineDisplayList(0, NULL, count);
  if (error != kCGErrorSuccess) {
    fprintf(stderr, "Cannot enumerate displays: %d\n", error);
    return NO;
  }
  if (*count == 0) {
    return YES;
  }
  *ids = calloc(*count, sizeof(**ids));
  if (!*ids) {
    fprintf(stderr, "Cannot allocate display list\n");
    return NO;
  }
  error = CGGetOnlineDisplayList(*count, *ids, count);
  if (error != kCGErrorSuccess) {
    free(*ids);
    *ids = NULL;
    fprintf(stderr, "Cannot read displays: %d\n", error);
    return NO;
  }
  return YES;
}

static BOOL isTarget(CGDirectDisplayID id) {
  return CGDisplayVendorNumber(id) == kVendor && CGDisplayModelNumber(id) == kProduct &&
         CGDisplaySerialNumber(id) == kSerial;
}

static CGDirectDisplayID targetDisplay(BOOL *ok) {
  CGDirectDisplayID *ids = NULL, target = kCGNullDirectDisplay;
  uint32_t count = 0;
  *ok = onlineDisplays(&ids, &count);
  if (*ok) {
    for (uint32_t i = 0; i < count; ++i) {
      if (isTarget(ids[i])) {
        target = ids[i];
        break;
      }
    }
  }
  free(ids);
  return target;
}

static NSString *displayUUID(CGDirectDisplayID id) {
  CFUUIDRef uuid = CGDisplayCreateUUIDFromDisplayID(id);
  if (!uuid) {
    return @"";
  }
  NSString *value = CFBridgingRelease(CFUUIDCreateString(NULL, uuid));
  CFRelease(uuid);
  return value ?: @"";
}

static int listDisplays(void) {
  CGDirectDisplayID *ids = NULL;
  uint32_t count = 0;
  if (!onlineDisplays(&ids, &count)) {
    return 2;
  }
  NSMutableArray *rows = [NSMutableArray array];
  for (uint32_t i = 0; i < count; ++i) {
    CGDirectDisplayID id = ids[i];
    CGRect bounds = CGDisplayBounds(id);
    CGDisplayModeRef mode = CGDisplayCopyDisplayMode(id);
    [rows addObject:@{@"id": @(id),
                      @"uuid": displayUUID(id),
                      @"vendor": @(CGDisplayVendorNumber(id)),
                      @"product": @(CGDisplayModelNumber(id)),
                      @"serial": @(CGDisplaySerialNumber(id)),
                      @"main": @(CGDisplayIsMain(id) != 0),
                      @"target": @(isTarget(id)),
                      @"bounds": @ {@"x": @(bounds.origin.x), @"y": @(bounds.origin.y), @"width": @(bounds.size.width), @"height": @(bounds.size.height)},
                      @"logical_width": @(mode ? CGDisplayModeGetWidth(mode) : 0),
                      @"logical_height": @(mode ? CGDisplayModeGetHeight(mode) : 0),
                      @"pixel_width": @(mode ? CGDisplayModeGetPixelWidth(mode) : 0),
                      @"pixel_height": @(mode ? CGDisplayModeGetPixelHeight(mode) : 0),
                      @"refresh_hz": @(mode ? CGDisplayModeGetRefreshRate(mode) : 0)}];
    if (mode) {
      CFRelease(mode);
    }
  }
  free(ids);
  NSError *error = nil;
  NSData *json = [NSJSONSerialization dataWithJSONObject:rows options:NSJSONWritingPrettyPrinted | NSJSONWritingSortedKeys error:&error];
  if (!json) {
    fprintf(stderr, "Cannot serialize displays: %s\n", error.localizedDescription.UTF8String);
    return 2;
  }
  fwrite(json.bytes, 1, json.length, stdout);
  fputc('\n', stdout);
  return 0;
}

static BOOL dimension(const char *text, unsigned long maximum, unsigned long *value) {
  if (!text || !*text) {
    return NO;
  }
  for (const unsigned char *p = (const unsigned char *) text; *p; ++p) {
    if (!isdigit(*p)) {
      return NO;
    }
  }
  errno = 0;
  char *end = NULL;
  unsigned long n = strtoul(text, &end, 10);
  if (errno != 0 || !end || *end || n < 256 || n > maximum) {
    return NO;
  }
  *value = n;
  return YES;
}

static BOOL requestedRefreshRate(const char *text, unsigned int *value) {
  if (!text || !*text) {
    return NO;
  }
  for (const unsigned char *p = (const unsigned char *) text; *p; ++p) {
    if (!isdigit(*p)) {
      return NO;
    }
  }
  errno = 0;
  char *end = NULL;
  unsigned long n = strtoul(text, &end, 10);
  if (errno != 0 || !end || *end || !isSupportedRemoteDisplayHz((unsigned int) n)) {
    return NO;
  }
  *value = (unsigned int) n;
  return YES;
}

static unsigned int clientRefreshRate(const char *text) {
  if (!text || !*text) {
    return 60;
  }
  for (const unsigned char *p = (const unsigned char *) text; *p; ++p) {
    if (!isdigit(*p)) {
      return 60;
    }
  }
  errno = 0;
  char *end = NULL;
  unsigned long n = strtoul(text, &end, 10);
  if (errno != 0 || !end || *end || n == 0) {
    return 60;
  }
  return remoteDisplayTargetHz(n);
}

static BOOL openStateDirectory(void) {
  if (gStateDirectory >= 0) {
    return YES;
  }
  NSString *directory = [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Application Support/RemoteDisplay"];
  NSFileManager *fm = [NSFileManager defaultManager];
  NSError *error = nil;
  if (![fm createDirectoryAtPath:directory
        withIntermediateDirectories:YES
                         attributes:@{NSFilePosixPermissions: @0700}
                              error:&error]) {
    fprintf(stderr, "Cannot create state directory: %s\n", error.localizedDescription.UTF8String);
    return NO;
  }
  int fd = open(directory.fileSystemRepresentation, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  struct stat status;
  if (fd < 0 || fstat(fd, &status) != 0 || !S_ISDIR(status.st_mode) || status.st_uid != getuid()) {
    if (fd >= 0) {
      close(fd);
    }
    fprintf(stderr, "State directory is unsafe or has another owner\n");
    return NO;
  }
  if (fchmod(fd, 0700) != 0) {
    close(fd);
    fprintf(stderr, "Cannot make state directory private\n");
    return NO;
  }
  gStateDirectory = fd;
  return YES;
}

static NSString *fileSignature(const char *name) {
  struct stat status;
  if (fstatat(gStateDirectory, name, &status, AT_SYMLINK_NOFOLLOW) != 0) {
    return nil;
  }
  if (!safeStateFile(&status)) {
    return @"invalid";
  }
  return [NSString stringWithFormat:@"%llu:%lld:%ld:%lld", (unsigned long long) status.st_ino, (long long) status.st_mtimespec.tv_sec, status.st_mtimespec.tv_nsec, (long long) status.st_size];
}

static BOOL readState(const char *name, unsigned long *width, unsigned long *height, unsigned int *hz) {
  int fd = openat(gStateDirectory, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) {
    return NO;
  }
  struct stat status;
  if (fstat(fd, &status) != 0 || !safeStateFile(&status)) {
    close(fd);
    return NO;
  }
  char buffer[129] = {0};
  ssize_t length = read(fd, buffer, sizeof(buffer));
  close(fd);
  if (length <= 0 || length > 128 || (off_t) length != status.st_size || memchr(buffer, '\0', (size_t) length)) {
    return NO;
  }
  NSString *text = [[NSString alloc] initWithBytes:buffer length:(NSUInteger) length encoding:NSUTF8StringEncoding];
  if (!text) {
    return NO;
  }
  text = [text stringByTrimmingCharactersInSet:[NSCharacterSet newlineCharacterSet]];
  if (![text hasPrefix:@"mode "]) {
    return NO;
  }
  NSArray<NSString *> *refreshParts = [[text substringFromIndex:5] componentsSeparatedByString:@"@"];
  if (refreshParts.count < 1 || refreshParts.count > 2) {
    return NO;
  }
  NSArray<NSString *> *parts = [refreshParts[0] componentsSeparatedByString:@"x"];
  unsigned int parsedHz = 60;
  if (refreshParts.count == 2 && !requestedRefreshRate(refreshParts[1].UTF8String, &parsedHz)) {
    return NO;
  }
  if (parts.count != 2 || !dimension(parts[0].UTF8String, kMaxWidth, width) || !dimension(parts[1].UTF8String, kMaxHeight, height)) {
    return NO;
  }
  *hz = parsedHz;
  return YES;
}

static BOOL refreshRateMatches(double actual, unsigned int expected) {
  double difference = actual - expected;
  return difference >= -0.01 && difference <= 0.01;
}

static BOOL currentUnscaledMode(CGDirectDisplayID displayID, unsigned long *width, unsigned long *height, unsigned int *hz) {
  CGDisplayModeRef mode = CGDisplayCopyDisplayMode(displayID);
  if (!mode) {
    return NO;
  }
  size_t w = CGDisplayModeGetWidth(mode), h = CGDisplayModeGetHeight(mode);
  double refreshRate = CGDisplayModeGetRefreshRate(mode);
  static const unsigned int supportedRates[] = {30, 60, 90, 120, 144};
  unsigned int matchedHz = 0;
  for (size_t i = 0; i < sizeof(supportedRates) / sizeof(supportedRates[0]); ++i) {
    if (refreshRateMatches(refreshRate, supportedRates[i])) {
      matchedHz = supportedRates[i];
      break;
    }
  }
  BOOL ok = w >= 256 && w <= kMaxWidth && h >= 256 && h <= kMaxHeight &&
            CGDisplayModeGetPixelWidth(mode) == w && CGDisplayModeGetPixelHeight(mode) == h &&
            matchedHz != 0;
  CFRelease(mode);
  if (ok) {
    *width = (unsigned long) w;
    *height = (unsigned long) h;
    *hz = matchedHz;
  }
  return ok;
}

static BOOL actualMode(CGDirectDisplayID id, unsigned long width, unsigned long height, unsigned int hz) {
  CGDisplayModeRef mode = CGDisplayCopyDisplayMode(id);
  BOOL matches = mode && CGDisplayModeGetWidth(mode) == width && CGDisplayModeGetHeight(mode) == height &&
                 CGDisplayModeGetPixelWidth(mode) == width && CGDisplayModeGetPixelHeight(mode) == height &&
                 refreshRateMatches(CGDisplayModeGetRefreshRate(mode), hz);
  if (mode) {
    CFRelease(mode);
  }
  return matches;
}

static int requestMode(const char *widthText, const char *heightText, unsigned int hz) {
  unsigned long width = 0, height = 0;
  if (!dimension(widthText, kMaxWidth, &width) || !dimension(heightText, kMaxHeight, &height)) {
    fprintf(stderr, "Dimensions must be decimal integers: width 256..7680, height 256..4320\n");
    return 2;
  }
  BOOL enumerated = NO;
  CGDirectDisplayID id = targetDisplay(&enumerated);
  if (!enumerated || !id) {
    fprintf(stderr, "Remote Virtual Display is not running\n");
    return 3;
  }
  if (!openStateDirectory()) {
    return 3;
  }
  if (!writeRemoteDisplayState(gStateDirectory, "mode", width, height, hz)) {
    fprintf(stderr, "Cannot write private mode request: %s\n", strerror(errno));
    return 3;
  }
  for (unsigned int attempt = 0; attempt < 400 && !gStop; ++attempt) {
    if (actualMode(id, width, height, hz)) {
      printf("confirmed display_id=%u logical=%lux%lu pixel=%lux%lu refresh=%u\n", id, width, height, width, height, hz);
      return 0;
    }
    usleep(25000);
  }
  fprintf(stderr, "Requested %lux%lu@%uHz, but CoreGraphics did not confirm it within 10 seconds\n", width, height, hz);
  return 4;
}

static BOOL selectorsAvailable(Class type, NSArray<NSString *> *selectors) {
  if (!type) {
    return NO;
  }
  for (NSString *name in selectors) {
    if (![type instancesRespondToSelector:NSSelectorFromString(name)]) {
      return NO;
    }
  }
  return YES;
}

static BOOL privateAPIAvailable(void) {
  gModeClass = NSClassFromString(@"CGVirtualDisplayMode");
  gSettingsClass = NSClassFromString(@"CGVirtualDisplaySettings");
  gDescriptorClass = NSClassFromString(@"CGVirtualDisplayDescriptor");
  gDisplayClass = NSClassFromString(@"CGVirtualDisplay");
  return selectorsAvailable(gModeClass, @[@"initWithWidth:height:refreshRate:"]) &&
         selectorsAvailable(gSettingsClass, @[@"setHiDPI:", @"setModes:"]) &&
         selectorsAvailable(gDescriptorClass, @[@"setName:", @"setMaxPixelsHigh:", @"setMaxPixelsWide:", @"setSizeInMillimeters:", @"setSerialNum:", @"setProductID:", @"setVendorID:"]) &&
         selectorsAvailable(gDisplayClass, @[@"initWithDescriptor:", @"applySettings:", @"displayID"]);
}

// Modes ("WIDTHxHEIGHT@HZ") the owner has published on its display. Asking CoreGraphics before
// the first publish would cache an empty mode table on this long-lived connection.
static NSMutableSet<NSString *> *gPublishedModes;
// Modes in the mode table settingsForMode built last.
static NSMutableSet<NSString *> *gOfferedModes;

static NSString *modeKey(unsigned long width, unsigned long height, unsigned int hz) {
  return [NSString stringWithFormat:@"%lux%lu@%u", width, height, hz];
}

static CGVirtualDisplaySettings *settingsForMode(unsigned long width, unsigned long height, unsigned int requestedHz) {
  // Keep common client modes available to UU, macOS and Sunshine. A requested custom
  // mode (and its refresh rate if 30/90/144 Hz) is also published at 1:1 logical/pixel scale.
  NSArray *pairs = @[
    @[@(width), @(height)],
    @[@1280, @720],
    @[@1600, @900],
    @[@1920, @1080],
    @[@2560, @1440],
    @[@2880, @1620],
    @[@3200, @1800],
    @[@3840, @2160],
    @[@5120, @2880],
    @[@6016, @3384],
    @[@1280, @800],
    @[@1440, @900],
    @[@1680, @1050],
    @[@1920, @1200],
    @[@2304, @1440],
    @[@2560, @1600],
    @[@2880, @1800],
    @[@3072, @1920],
    @[@3200, @2000],
    @[@3840, @2400],
    @[@2560, @1080],
    @[@3440, @1440],
    @[@3840, @1600],
    @[@5120, @1440],
    @[@5120, @2160],
    @[@2560, @1664],
    @[@2880, @1864],
    @[@3024, @1964],
    @[@3456, @2234],
    @[@2266, @1488],
    @[@2360, @1640],
    @[@2388, @1668],
    @[@2420, @1668],
    @[@2732, @2048],
    @[@2752, @2064],
    @[@2160, @1620],
    @[@2048, @1536],
    @[@1488, @2266],
    @[@1640, @2360],
    @[@1668, @2388],
    @[@1668, @2420],
    @[@2048, @2732],
    @[@2064, @2752],
    @[@1620, @2160],
    @[@1536, @2048]
  ];
  NSMutableArray *modes = [NSMutableArray array];
  NSMutableSet *seenSizes = [NSMutableSet set];
  NSMutableSet *offered = [NSMutableSet set];
  for (NSArray *pair in pairs) {
    unsigned long pairW = [pair[0] unsignedLongValue];
    unsigned long pairH = [pair[1] unsignedLongValue];
    NSString *sizeStr = [NSString stringWithFormat:@"%lux%lu", pairW, pairH];
    if ([seenSizes containsObject:sizeStr]) {
      continue;
    }
    [seenSizes addObject:sizeStr];
    for (unsigned int hz = 60; hz <= 120; hz += 60) {
      CGVirtualDisplayMode *mode = [[gModeClass alloc] initWithWidth:pairW height:pairH refreshRate:hz];
      if (!mode) {
        return nil;
      }
      [modes addObject:mode];
      [offered addObject:modeKey(pairW, pairH, hz)];
    }
  }
  NSString *requestedKey = modeKey(width, height, requestedHz);
  if (![offered containsObject:requestedKey]) {
    CGVirtualDisplayMode *extra = [[gModeClass alloc] initWithWidth:width height:height refreshRate:requestedHz];
    if (!extra) {
      return nil;
    }
    [modes addObject:extra];
    [offered addObject:requestedKey];
  }
  gOfferedModes = offered;
  CGVirtualDisplaySettings *settings = [[gSettingsClass alloc] init];
  settings.hiDPI = 0;
  settings.modes = modes;
  return settings;
}

static BOOL applyMode(CGVirtualDisplay *display, unsigned long width, unsigned long height, unsigned int hz) {
  CGDirectDisplayID displayID = display.displayID;
  // Publishing the mode table reconfigures the whole screen and interrupts every viewer.
  // A mode that is already offered is switched to directly.
  if (![gPublishedModes containsObject:modeKey(width, height, hz)]) {
    CGVirtualDisplaySettings *settings = settingsForMode(width, height, hz);
    if (!settings || ![display applySettings:settings]) {
      fprintf(stderr, "Private API rejected %lux%lu@%uHz\n", width, height, hz);
      return NO;
    }
    gPublishedModes = gOfferedModes;
  }
  for (unsigned int attempt = 0; attempt < 40 && !gStop; ++attempt) {
    NSArray *modes = CFBridgingRelease(CGDisplayCopyAllDisplayModes(displayID, (__bridge CFDictionaryRef) @{(__bridge NSString *) kCGDisplayShowDuplicateLowResolutionModes: @YES}));
    for (id entry in modes) {
      CGDisplayModeRef mode = (__bridge CGDisplayModeRef) entry;
      if (CGDisplayModeGetWidth(mode) == width && CGDisplayModeGetHeight(mode) == height && CGDisplayModeGetPixelWidth(mode) == width && CGDisplayModeGetPixelHeight(mode) == height && refreshRateMatches(CGDisplayModeGetRefreshRate(mode), hz)) {
        // CGDisplaySetDisplayMode is an app-only change: it loses to a session-wide change
        // another tool (UU) made and can be skipped when this long-lived connection holds a
        // stale current mode. Configure for the login session instead, as UU does.
        CGDisplayConfigRef config = NULL;
        CGError result = CGBeginDisplayConfiguration(&config);
        if (result == kCGErrorSuccess) {
          result = CGConfigureDisplayWithDisplayMode(config, displayID, mode, NULL);
          if (result == kCGErrorSuccess) {
            result = CGCompleteDisplayConfiguration(config, kCGConfigureForSession);
          } else {
            CGCancelDisplayConfiguration(config);
          }
        }
        // This connection can report a stale mode; Sunshine confirms from a fresh process.
        if (result == kCGErrorSuccess) {
          return YES;
        }
      }
    }
    pump(0.1);
  }
  fprintf(stderr, "Could not confirm %lux%lu@%uHz on target display %u\n", width, height, hz, displayID);
  return NO;
}

static int ownDisplay(void) {
  if (!openStateDirectory()) {
    return 3;
  }
  int lock = openat(gStateDirectory, "owner.lock", O_RDWR | O_CREAT | O_NOFOLLOW | O_CLOEXEC, 0600);
  struct stat lockStatus;
  if (lock < 0 || fstat(lock, &lockStatus) != 0 || !safeStateFile(&lockStatus)) {
    if (lock >= 0) {
      close(lock);
    }
    fprintf(stderr, "Cannot open safe owner lock\n");
    return 3;
  }
  if (flock(lock, LOCK_EX | LOCK_NB) != 0) {
    close(lock);
    fprintf(stderr, "Another Remote Virtual Display owner is already running\n");
    return 4;
  }
  BOOL enumerated = NO;
  if (targetDisplay(&enumerated)) {
    close(lock);
    fprintf(stderr, "A display with this vendor/product/serial already exists\n");
    return 4;
  }
  if (!enumerated) {
    close(lock);
    return 2;
  }
  if (!privateAPIAvailable()) {
    close(lock);
    fprintf(stderr, "Required private CoreGraphics virtual display API is unavailable\n");
    return 5;
  }
  unsigned long width = 2560, height = 1440;
  unsigned int hz = 60;
  if (fileSignature("last-mode") && !readState("last-mode", &width, &height, &hz)) {
    fprintf(stderr, "Ignoring invalid saved actual mode; using 2560x1440@60Hz\n");
    width = 2560;
    height = 1440;
    hz = 60;
  }
  // A previous request is not a verified saved mode. Restore last-mode instead.
  NSString *signature = fileSignature("mode");
  // Event-driven wakeup: directory vnode events for mode requests, CoreGraphics callback
  // for external display changes, GCD signal sources for instant shutdown, plus a 5s fallback timer.
  CFRunLoopTimerRef timer = CFRunLoopTimerCreate(NULL, CFAbsoluteTimeGetCurrent() + 5.0, 5.0, 0, 0, timerTick, NULL);
  if (!timer) {
    close(lock);
    fprintf(stderr, "Cannot create run loop timer\n");
    return 5;
  }
  CFRunLoopAddTimer(CFRunLoopGetCurrent(), timer, kCFRunLoopDefaultMode);
  dispatch_source_t dirSource = dispatch_source_create(
    DISPATCH_SOURCE_TYPE_VNODE,
    (uintptr_t) gStateDirectory,
    DISPATCH_VNODE_WRITE | DISPATCH_VNODE_RENAME | DISPATCH_VNODE_EXTEND | DISPATCH_VNODE_ATTRIB,
    dispatch_get_main_queue()
  );
  if (dirSource) {
    dispatch_source_set_event_handler(dirSource, ^{ wakeMainRunLoop(); });
    dispatch_resume(dirSource);
  }
  signal(SIGINT, SIG_IGN);
  signal(SIGTERM, SIG_IGN);
  dispatch_source_t sigIntSource = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGINT, 0, dispatch_get_main_queue());
  dispatch_source_t sigTermSource = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, dispatch_get_main_queue());
  if (sigIntSource) {
    dispatch_source_set_event_handler(sigIntSource, ^{ gStop = 1; wakeMainRunLoop(); });
    dispatch_resume(sigIntSource);
  }
  if (sigTermSource) {
    dispatch_source_set_event_handler(sigTermSource, ^{ gStop = 1; wakeMainRunLoop(); });
    dispatch_resume(sigTermSource);
  }
  int result = 0;
  @try {
    __attribute__((objc_precise_lifetime)) CGVirtualDisplayDescriptor *descriptor = [[gDescriptorClass alloc] init];
    descriptor.name = @"Remote Virtual Display";
    descriptor.maxPixelsWide = (unsigned int) kMaxWidth;
    descriptor.maxPixelsHigh = (unsigned int) kMaxHeight;
    descriptor.sizeInMillimeters = CGSizeMake(509.0, 286.0);
    descriptor.vendorID = kVendor;
    descriptor.productID = kProduct;
    descriptor.serialNum = kSerial;
    // These strong references live until the owner loop ends. Only this display's mode is changed.
    __attribute__((objc_precise_lifetime)) CGVirtualDisplay *display = [[gDisplayClass alloc] initWithDescriptor:descriptor];
    if (!display || !display.displayID) {
      fprintf(stderr, "Could not create virtual display\n");
      result = 6;
    } else if (!applyMode(display, width, height, hz)) {
      result = 7;
    } else {
      if (!writeRemoteDisplayState(gStateDirectory, "last-mode", width, height, hz)) {
        fprintf(stderr, "Could not persist initial actual mode\n");
      }
      printf("ready display_id=%u uuid=%s logical=%lux%lu pixel=%lux%lu refresh=%u hidpi=0\n", display.displayID, displayUUID(display.displayID).UTF8String, width, height, width, height, hz);
      fflush(stdout);
      while (!gStop) {
        @autoreleasepool {
          pump(5.0);
          if (gStop) {
            break;
          }
          NSString *nextSignature = fileSignature("mode");
          if (nextSignature && ![nextSignature isEqualToString:signature]) {
            unsigned long nextWidth = 0, nextHeight = 0;
            unsigned int nextHz = 60;
            // Mark this atomic request before applying it so failures do not retry indefinitely.
            signature = nextSignature;
            if (!readState("mode", &nextWidth, &nextHeight, &nextHz)) {
              fprintf(stderr, "Ignoring invalid mode request\n");
            } else if (applyMode(display, nextWidth, nextHeight, nextHz)) {
              printf("applied display_id=%u logical=%lux%lu pixel=%lux%lu refresh=%u\n", display.displayID, nextWidth, nextHeight, nextWidth, nextHeight, nextHz);
              fflush(stdout);
            } else {
              fprintf(stderr, "Mode request failed; owner remains alive\n");
            }
          }
          // Observe and save changes made by UU, Sunshine or System Settings.
          // Observation never reapplies a mode or moves any display.
          unsigned long actualWidth = 0, actualHeight = 0;
          unsigned int actualHz = 60;
          if (currentUnscaledMode(display.displayID, &actualWidth, &actualHeight, &actualHz) && (actualWidth != width || actualHeight != height || actualHz != hz)) {
            width = actualWidth;
            height = actualHeight;
            hz = actualHz;
            if (!writeRemoteDisplayState(gStateDirectory, "last-mode", width, height, hz)) {
              fprintf(stderr, "Could not persist changed actual mode\n");
            } else {
              printf("saved actual=%lux%lu@%uHz\n", width, height, hz);
              fflush(stdout);
            }
          }
        }
      }
      printf("stopping display_id=%u\n", display.displayID);
      fflush(stdout);
    }
    display = nil;
    descriptor = nil;
  } @catch (NSException *exception) {
    fprintf(stderr, "Private display API exception: %s: %s\n", exception.name.UTF8String, exception.reason.UTF8String);
    result = 8;
  }
  if (sigIntSource) {
    dispatch_source_cancel(sigIntSource);
  }
  if (sigTermSource) {
    dispatch_source_cancel(sigTermSource);
  }
  if (dirSource) {
    dispatch_source_cancel(dirSource);
  }
  CFRunLoopTimerInvalidate(timer);
  CFRelease(timer);
  close(lock);
  return result;
}

int main(int argc, const char *argv[]) {
  @autoreleasepool {
    struct sigaction action = {0};
    action.sa_handler = stopSignal;
    sigemptyset(&action.sa_mask);
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGTERM, &action, NULL);
    setvbuf(stderr, NULL, _IOLBF, 0);
    if (argc == 2 && strcmp(argv[1], "--list") == 0) {
      return listDisplays();
    }
    if (argc == 2 && strcmp(argv[1], "--check") == 0) {
      BOOL ok = NO;
      CGDirectDisplayID id = targetDisplay(&ok);
      if (id) {
        printf("%u\n", id);
      }
      return !ok ? 2 : id ? 0 :
                            1;
    }
    if (argc == 2 && strcmp(argv[1], "--client") == 0) {
      return requestMode(getenv("SUNSHINE_CLIENT_WIDTH"), getenv("SUNSHINE_CLIENT_HEIGHT"), clientRefreshRate(getenv("SUNSHINE_CLIENT_FPS")));
    }
    if ((argc == 4 || argc == 5) && strcmp(argv[1], "--set-mode") == 0) {
      unsigned int hz = 60;
      if (argc == 5 && !requestedRefreshRate(argv[4], &hz)) {
        fprintf(stderr, "Refresh rate must be 30, 60, 90, 120 or 144 Hz\n");
        return 2;
      }
      return requestMode(argv[2], argv[3], hz);
    }
    if (argc == 1) {
      return ownDisplay();
    }
    fprintf(stderr, "usage: remote-display [--list | --check | --set-mode WIDTH HEIGHT [HZ] | --client]\n");
    return 2;
  }
}

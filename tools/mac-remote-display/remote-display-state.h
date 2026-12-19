/**
 * @file tools/mac-remote-display/remote-display-state.h
 * @brief Atomic mode-file protocol shared by Sunshine and the virtual display owner.
 */
#pragma once
#import <CoreGraphics/CoreGraphics.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#import <Foundation/Foundation.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/** @brief Identity registered by the RemoteDisplay owner. */
static const uint32_t kVendor = 0xeeee, kProduct = 0x5244, kSerial = 0x20261007;

/** @brief Whether a refresh rate is supported by the RemoteDisplay virtual screen. */
static inline BOOL isSupportedRemoteDisplayHz(unsigned int hz) {
  return hz == 30 || hz == 60 || hz == 90 || hz == 120 || hz == 144;
}

/** @brief Map a requested client frame rate to the closest supported virtual display refresh rate. */
static inline unsigned int remoteDisplayTargetHz(unsigned long fps) {
  if (fps == 0) {
    return 0;
  }
  if (fps <= 60) {
    return 60;
  }
  if (fps <= 95) {
    return 90;
  }
  if (fps <= 125) {
    return 120;
  }
  return 144;
}

/** @brief Whether a screen is the RemoteDisplay owner's virtual screen. */
static inline BOOL isRemoteDisplay(CGDirectDisplayID display) {
  return CGDisplayVendorNumber(display) == kVendor && CGDisplayModelNumber(display) == kProduct && CGDisplaySerialNumber(display) == kSerial;
}

/**
 * @brief Whether a screen is virtual (ours or another tool's, such as CrossDesk or UU).
 *
 * WindowServer marks every CGVirtualDisplay screen with kCGDisplayIsVirtualDevice in the
 * CoreDisplay info dictionary; a screen without the flag is treated as physical.
 */
static inline BOOL isVirtualDisplay(CGDirectDisplayID display) {
  if (isRemoteDisplay(display)) {
    return YES;
  }
  static CFDictionaryRef (*infoDictionary)(CGDirectDisplayID) = NULL;
  static dispatch_once_t once;
  dispatch_once(&once, ^{
    void *coreDisplay = dlopen("/System/Library/Frameworks/CoreDisplay.framework/CoreDisplay", RTLD_LAZY);
    if (coreDisplay) {
      infoDictionary = (CFDictionaryRef (*)(CGDirectDisplayID)) dlsym(coreDisplay, "CoreDisplay_DisplayCreateInfoDictionary");
    }
  });
  if (!infoDictionary) {
    return NO;
  }
  CFDictionaryRef info = infoDictionary(display);
  if (!info) {
    return NO;
  }
  BOOL isVirtual = NO;
  CFTypeRef value = CFDictionaryGetValue(info, CFSTR("kCGDisplayIsVirtualDevice"));
  if (value && CFGetTypeID(value) == CFBooleanGetTypeID()) {
    isVirtual = CFBooleanGetValue((CFBooleanRef) value);
  } else if (value && CFGetTypeID(value) == CFNumberGetTypeID()) {
    int number = 0;
    isVirtual = CFNumberGetValue((CFNumberRef) value, kCFNumberIntType, &number) && number != 0;
  }
  CFRelease(info);
  return isVirtual;
}

/**
 * @brief Return our virtual screen when no physical screen is online, else kCGNullDirectDisplay.
 *
 * Other tools' virtual screens do not count as physical, so Sunshine still manages its own.
 */
static inline CGDirectDisplayID headlessRemoteDisplay(void) {
  CGDirectDisplayID ids[16];
  uint32_t count = 0;
  if (CGGetOnlineDisplayList(16, ids, &count) != kCGErrorSuccess) {
    return kCGNullDirectDisplay;
  }
  CGDirectDisplayID found = kCGNullDirectDisplay;
  for (uint32_t i = 0; i < count; ++i) {
    if (!isVirtualDisplay(ids[i])) {
      return kCGNullDirectDisplay;
    }
    if (isRemoteDisplay(ids[i])) {
      found = ids[i];
    }
  }
  return found;
}

/** @brief Check ownership, permissions and size before using a state file. */
static inline BOOL safeStateFile(const struct stat *status) {
  return S_ISREG(status->st_mode) && status->st_uid == getuid() && status->st_nlink == 1 &&
         status->st_size >= 0 && status->st_size <= 128 && (status->st_mode & 077) == 0;
}

/** @brief Publish a mode atomically in a private directory opened by the caller. */
static inline BOOL writeRemoteDisplayState(int directory, const char *name, unsigned long width, unsigned long height, unsigned int hz) {
  struct stat existing;
  if (fstatat(directory, name, &existing, AT_SYMLINK_NOFOLLOW) == 0) {
    if (!safeStateFile(&existing)) {
      fprintf(stderr, "Refusing unsafe state file: %s\n", name);
      return NO;
    }
  } else if (errno != ENOENT) {
    return NO;
  }
  char temporary[80], content[64];
  snprintf(temporary, sizeof(temporary), ".%s.%ld.%08x", name, (long) getpid(), arc4random());
  int fd = openat(directory, temporary, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (fd < 0) {
    return NO;
  }
  // The deployed 60 Hz owner accepts the original width/height format.
  int length = hz == 60 ? snprintf(content, sizeof(content), "mode %lux%lu\n", width, height) :
                          snprintf(content, sizeof(content), "mode %lux%lu@%u\n", width, height, hz);
  BOOL ok = fchmod(fd, 0600) == 0;
  size_t written = 0;
  while (ok && written < (size_t) length) {
    ssize_t n = write(fd, content + written, (size_t) length - written);
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n <= 0) {
      ok = NO;
      break;
    }
    written += (size_t) n;
  }
  if (ok) {
    ok = fsync(fd) == 0;
  }
  if (close(fd) != 0) {
    ok = NO;
  }
  if (ok) {
    ok = renameat(directory, temporary, directory, name) == 0;
  }
  if (ok) {
    (void) fsync(directory);
  } else {
    int savedError = errno;
    unlinkat(directory, temporary, 0);
    errno = savedError;
  }
  return ok;
}

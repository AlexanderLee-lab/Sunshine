// Exercise mode parsing and persistence without creating a display.
#define main remoteDisplayMain
#import "../remote-display.m"
#undef main

#include <assert.h>

int main(void) {
  @autoreleasepool {
    unsigned int hz = 0;
    unsigned long width = 0, height = 0;
    assert(clientRefreshRate(NULL) == 60);
    assert(clientRefreshRate("30") == 60);
    assert(clientRefreshRate("60") == 60);
    assert(clientRefreshRate("90") == 90);
    assert(clientRefreshRate("120") == 120);
    assert(clientRefreshRate("144") == 144);
    assert(clientRefreshRate("165") == 144);
    assert(clientRefreshRate("-120") == 60);
    assert(clientRefreshRate("9999999999999999999999") == 60);
    assert(!requestedRefreshRate("60.0", &hz));
    assert(!requestedRefreshRate("119", &hz));
    assert(requestedRefreshRate("30", &hz) && hz == 30);
    assert(requestedRefreshRate("90", &hz) && hz == 90);
    assert(requestedRefreshRate("120", &hz) && hz == 120);
    assert(requestedRefreshRate("144", &hz) && hz == 144);

    char directory[] = "/tmp/sunshine-display-modes.XXXXXX";
    assert(mkdtemp(directory));
    gStateDirectory = open(directory, O_RDONLY | O_DIRECTORY);
    assert(gStateDirectory >= 0);
    int fd = openat(gStateDirectory, "legacy", O_CREAT | O_EXCL | O_WRONLY, 0600);
    assert(fd >= 0);
    const char legacy[] = "mode 1920x1200\n";
    assert(write(fd, legacy, sizeof(legacy) - 1) == sizeof(legacy) - 1);
    close(fd);
    assert(readState("legacy", &width, &height, &hz));
    assert(width == 1920 && height == 1200 && hz == 60);
    assert(writeRemoteDisplayState(gStateDirectory, "mode", 2560, 1440, 120));
    assert(readState("mode", &width, &height, &hz));
    assert(width == 2560 && height == 1440 && hz == 120);
    assert(writeRemoteDisplayState(gStateDirectory, "mode", 1640, 2360, 60));
    assert(readState("mode", &width, &height, &hz));
    assert(width == 1640 && height == 2360 && hz == 60);
    FILE *saved = fdopen(openat(gStateDirectory, "mode", O_RDONLY), "r");
    char line[64];
    assert(saved && fgets(line, sizeof(line), saved));
    assert(strcmp(line, "mode 1640x2360\n") == 0);
    fclose(saved);
    assert(symlinkat("legacy", gStateDirectory, "link") == 0);
    assert(!writeRemoteDisplayState(gStateDirectory, "link", 800, 600, 60));
    unlinkat(gStateDirectory, "link", 0);
    unlinkat(gStateDirectory, "legacy", 0);
    unlinkat(gStateDirectory, "mode", 0);
    close(gStateDirectory);
    rmdir(directory);
  }
  return 0;
}

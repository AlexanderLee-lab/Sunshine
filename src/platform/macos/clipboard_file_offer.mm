/**
 * @file src/platform/macos/clipboard_file_offer.mm
 * @brief macOS file clipboard reader used by the host-side transfer prototype.
 */

// standard includes
#include <chrono>
#include <filesystem>
#include <limits>
#include <mutex>
#include <system_error>
#include <unordered_set>

// platform includes
#include <AppKit/AppKit.h>

// local includes
#include "clipboard_file_offer.h"

namespace platf::macos {
  namespace fs = std::filesystem;

  namespace {
    std::mutex clipboard_mutex;  ///< Serializes change-count tracking with remote writes.
    NSInteger last_change_count = -1;  ///< Last local change observed or remote change written.

    bool append_entry(
      const fs::path &root,
      const fs::path &path,
      std::vector<file_transfer::file_entry_t> &entries,
      std::vector<fs::path> &source_paths,
      std::uint64_t &total_size
    );

    std::optional<std::vector<fs::path>> read_clipboard_file_paths() {
      NSPasteboard *pasteboard = [NSPasteboard generalPasteboard];
      NSArray<NSURL *> *urls = [pasteboard readObjectsForClasses:@[[NSURL class]] options:@{NSPasteboardURLReadingFileURLsOnlyKey: @YES}];
      if (urls.count == 0) {
        return std::nullopt;
      }
      std::vector<fs::path> paths;
      paths.reserve(urls.count);
      for (NSURL *url in urls) {
        if (!url.isFileURL || !url.path) {
          return std::nullopt;
        }
        paths.emplace_back(url.path.UTF8String);
      }
      return paths;
    }

    std::optional<file_transfer::registered_offer_t> build_file_offer(const std::vector<fs::path> &paths) {
      if (paths.empty()) {
        return std::nullopt;
      }

      file_transfer::offer_t offer {
        .version = file_transfer::PROTOCOL_VERSION,
        .id = file_transfer::generate_offer_id(),
        .source = file_transfer::source_e::clipboard,
        .total_size = 0,
        .expires_at = std::chrono::system_clock::now() + file_transfer::OFFER_LIFETIME,
        .files = {},
      };
      std::vector<fs::path> source_paths;
      std::unordered_set<std::string> roots;

      for (const auto &path : paths) {
        if (!fs::exists(path) || !roots.emplace(path.string()).second) {
          return std::nullopt;
        }
        const auto root = path.parent_path();
        if (!append_entry(root, path, offer.files, source_paths, offer.total_size)) {
          return std::nullopt;
        }
      }

      return file_transfer::register_offer(std::move(offer), std::move(source_paths));
    }

    std::optional<file_transfer::registered_offer_t> read_clipboard_file_offer_impl() {
      const auto paths = read_clipboard_file_paths();
      if (!paths) {
        return std::nullopt;
      }
      return build_file_offer(*paths);
    }
  }  // namespace

  namespace {
    std::int64_t modified_time(const fs::path &path) {
      std::error_code error;
      const auto timestamp = fs::last_write_time(path, error);
      if (error) {
        return 0;
      }
      const auto system_time = std::chrono::system_clock::now() + (timestamp - fs::file_time_type::clock::now());
      return std::chrono::duration_cast<std::chrono::seconds>(system_time.time_since_epoch()).count();
    }

    bool append_entry(
      const fs::path &root,
      const fs::path &path,
      std::vector<file_transfer::file_entry_t> &entries,
      std::vector<fs::path> &source_paths,
      std::uint64_t &total_size
    ) {
      if (entries.size() >= file_transfer::MAX_OFFER_ENTRIES) {
        return false;
      }

      std::error_code error;
      const auto status = fs::symlink_status(path, error);
      if (error || fs::is_symlink(status)) {
        return false;
      }

      const auto relative = path.lexically_relative(root).generic_string();
      if (!file_transfer::is_safe_relative_path(relative)) {
        return false;
      }

      if (fs::is_directory(status)) {
        entries.push_back({relative, 0, true, modified_time(path)});
        for (fs::directory_iterator child {path, fs::directory_options::skip_permission_denied, error}; !error && child != fs::directory_iterator {}; child.increment(error)) {
          std::error_code child_error;
          if (fs::is_symlink(fs::symlink_status(child->path(), child_error))) {
            continue;
          }
          if (!append_entry(root, child->path(), entries, source_paths, total_size)) {
            return false;
          }
        }
        return !error;
      }

      if (!fs::is_regular_file(status)) {
        return false;
      }
      const auto size = fs::file_size(path, error);
      if (error || std::numeric_limits<std::uint64_t>::max() - total_size < size) {
        return false;
      }
      total_size += size;
      entries.push_back({relative, size, false, modified_time(path)});
      source_paths.push_back(path);
      return true;
    }
  }  // namespace

  std::optional<file_transfer::registered_offer_t> read_clipboard_file_offer() {
    @autoreleasepool {
      return read_clipboard_file_offer_impl();
    }
  }

  std::optional<file_transfer::registered_offer_t> read_clipboard_file_offer_if_changed() {
    std::optional<std::vector<fs::path>> paths;
    @autoreleasepool {
      std::lock_guard lock {clipboard_mutex};
      NSPasteboard *pasteboard = [NSPasteboard generalPasteboard];
      const NSInteger change_count = pasteboard.changeCount;
      if (change_count == last_change_count) {
        return std::nullopt;
      }
      last_change_count = change_count;
      paths = read_clipboard_file_paths();
    }
    if (!paths) {
      return std::nullopt;
    }
    return build_file_offer(*paths);
  }

  bool write_clipboard_file_offer(const std::vector<fs::path> &paths) {
    if (paths.empty()) {
      return false;
    }

    @autoreleasepool {
      NSMutableArray<NSURL *> *urls = [NSMutableArray arrayWithCapacity:paths.size()];
      for (const auto &path : paths) {
        NSURL *url = [NSURL fileURLWithPath:[NSString stringWithUTF8String:path.c_str()]];
        if (url == nil) {
          return false;
        }
        [urls addObject:url];
      }

      std::lock_guard lock {clipboard_mutex};
      NSPasteboard *pasteboard = [NSPasteboard generalPasteboard];
      [pasteboard clearContents];
      const bool result = [pasteboard writeObjects:urls] == YES;
      if (result) {
        last_change_count = pasteboard.changeCount;
      }
      return result;
    }
  }

}  // namespace platf::macos

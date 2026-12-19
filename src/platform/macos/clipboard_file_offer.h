/**
 * @file src/platform/macos/clipboard_file_offer.h
 * @brief macOS file clipboard reader used by the host-side transfer prototype.
 */
#pragma once

// standard includes
#include <optional>
#include <filesystem>
#include <vector>

// local includes
#include "src/file_transfer.h"

namespace platf::macos {

  /**
   * @brief Read file URLs currently present on the macOS general pasteboard.
   *
   * @return A clipboard offer when the pasteboard contains files, or no value for text and other data.
   */
  std::optional<file_transfer::registered_offer_t> read_clipboard_file_offer();

  /**
   * @brief Read a file offer only when the native pasteboard changed.
   */
  std::optional<file_transfer::registered_offer_t> read_clipboard_file_offer_if_changed();

  /**
   * @brief Put local files or folders on the native file clipboard.
   */
  bool write_clipboard_file_offer(const std::vector<std::filesystem::path> &paths);

}  // namespace platf::macos

/**
 * @file src/file_transfer.h
 * @brief Host-side file offer model for bidirectional clipboard transfer.
 */
#pragma once

// standard includes
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// lib includes
#include <nlohmann/json.hpp>

namespace file_transfer {

  /**
   * @brief Current file offer protocol version.
   */
  constexpr std::uint32_t PROTOCOL_VERSION = 2;

  /**
   * @brief Maximum number of retained offers per host process.
   */
  constexpr std::size_t MAX_RETAINED_OFFERS = 8;

  /**
   * @brief Default lifetime of a file offer.
   */
  constexpr auto OFFER_LIFETIME = std::chrono::hours {1};

  /**
   * @brief Maximum chunk size used by the host-side range reader.
   */
  constexpr std::size_t MAX_CHUNK_SIZE = 4 * 1024 * 1024;

  /**
   * @brief Clipboard wire format version used inside the encrypted control packet.
   */
  constexpr std::uint8_t CLIPBOARD_WIRE_VERSION = 1;

  /**
   * @brief Clipboard frame kind carrying a file offer.
   */
  constexpr std::uint8_t CLIPBOARD_KIND_FILE_OFFER = 4;

  /**
   * @brief Clipboard frame kind requesting a file chunk from the client.
   */
  constexpr std::uint8_t CLIPBOARD_KIND_FILE_PULL = 5;

  /**
   * @brief Maximum JSON payload carried inline by one encrypted control packet.
   */
  constexpr std::size_t MAX_CLIPBOARD_PAYLOAD = 60000;

  /**
   * @brief Maximum number of files and directories in one offer.
   */
  constexpr std::size_t MAX_OFFER_ENTRIES = 10000;

  /**
   * @brief Source of a file offer.
   */
  enum class source_e {
    clipboard,  ///< Files copied in the host file manager.
    send,  ///< Files explicitly sent by a host-side command.
  };

  /**
   * @brief One file or directory advertised by an offer.
   */
  struct file_entry_t {
    std::string path;  ///< Relative POSIX path visible to the client.
    std::uint64_t size = 0;  ///< File size in bytes, or zero for directories.
    bool directory = false;  ///< Whether this entry is a directory.
    std::int64_t modified_time = 0;  ///< Modification time in Unix seconds.

    bool operator==(const file_entry_t &) const = default;
  };

  /**
   * @brief File metadata exchanged through the clipboard protocol.
   */
  struct offer_t {
    std::uint32_t version = PROTOCOL_VERSION;  ///< Protocol version.
    std::string id;  ///< Random offer identifier.
    source_e source = source_e::clipboard;  ///< Origin of this offer.
    std::uint64_t total_size = 0;  ///< Sum of all regular file sizes.
    std::chrono::system_clock::time_point expires_at;  ///< Absolute expiration time.
    std::vector<file_entry_t> files;  ///< Relative file and directory entries.

    bool operator==(const offer_t &) const = default;
  };

  /**
   * @brief One retained offer together with its host-local source files.
   */
  struct registered_offer_t {
    offer_t offer;  ///< Public metadata sent to the client.
    std::vector<std::filesystem::path> source_paths;  ///< One host path for each non-directory entry.
  };

  /**
   * @brief Check whether a protocol path is safe and relative.
   *
   * @param path POSIX-style relative path from an offer.
   * @return True when the path cannot escape the offer root.
   */
  bool is_safe_relative_path(std::string_view path);

  /**
   * @brief Generate a 32-byte random lowercase hexadecimal offer identifier.
   *
   * @return 64-character lowercase hexadecimal identifier.
   */
  std::string generate_offer_id();

  /**
   * @brief Serialize an offer using the versioned clipboard format.
   *
   * @param offer Offer metadata to serialize.
   * @return JSON object suitable for a clipboard offer packet.
   */
  nlohmann::json to_json(const offer_t &offer);

  /**
   * @brief Parse and validate an offer received from a client.
   *
   * @param value JSON object received from a paired client.
   * @return Validated offer, or no value when a required field is invalid.
   */
  std::optional<offer_t> from_json(const nlohmann::json &value);

  /**
   * @brief Build a host-side offer from already validated metadata and paths.
   *
   * @param offer Public offer metadata.
   * @param source_paths Host paths corresponding to non-directory entries.
   * @return Registered offer, or no value when the counts do not match.
   */
  std::optional<registered_offer_t> register_offer(offer_t offer, std::vector<std::filesystem::path> source_paths);

  /**
   * @brief Thread-safe store for short-lived host-side offers.
   */
  class host_store_t {
  public:
    /**
     * @brief Construct an empty bounded offer store.
     *
     * @param max_offers Maximum number of active offers retained.
     */
    explicit host_store_t(std::size_t max_offers = MAX_RETAINED_OFFERS);

    /**
     * @brief Retain a host-side offer.
     *
     * @param registered_offer Offer and host paths to retain.
     * @param now Current time used for expiration cleanup.
     * @return True when the offer was retained.
     */
    bool add(registered_offer_t registered_offer, std::chrono::system_clock::time_point now = std::chrono::system_clock::now());

    /**
     * @brief Look up an active offer by identifier.
     *
     * @param id Offer identifier.
     * @param now Current time used for expiration cleanup.
     * @return A copy of the offer, or no value when missing or expired.
     */
    std::optional<registered_offer_t> get(std::string_view id, std::chrono::system_clock::time_point now = std::chrono::system_clock::now());

    /**
     * @brief Read a bounded byte range from one regular file in an offer.
     *
     * @param id Offer identifier.
     * @param index Zero-based index within the offer's regular files.
     * @param offset Byte offset within the file.
     * @param length Maximum number of bytes to read.
     * @param now Current time used for expiration cleanup.
     * @return Bytes read, or no value when the request is invalid.
     */
    std::optional<std::vector<std::uint8_t>> read_range(
      std::string_view id,
      std::size_t index,
      std::uint64_t offset,
      std::size_t length,
      std::chrono::system_clock::time_point now = std::chrono::system_clock::now()
    );

    /**
     * @brief Remove expired offers.
     *
     * @param now Current time used for expiration comparison.
     * @return Number of removed offers.
     */
    std::size_t purge_expired(std::chrono::system_clock::time_point now = std::chrono::system_clock::now());

    /**
     * @brief Return the number of currently retained offers.
     *
     * @return Number of active offers.
     */
    std::size_t size() const;

    /**
     * @brief Return the validated source path for a regular entry.
     *
     * @param id Offer identifier.
     * @param index Zero-based index within the offer's regular files.
     * @param expected_size Size advertised in the offer.
     * @return The source path when it still refers to a regular file of the advertised size.
     */
    std::optional<std::filesystem::path> source_path(std::string_view id, std::size_t index, std::uint64_t expected_size);

  private:
    std::size_t max_offers_;  ///< Bounded store capacity.
    mutable std::mutex mutex_;  ///< Protects the offer map.
    std::vector<registered_offer_t> offers_;  ///< Newest offers are at the end.
  };

  /**
   * @brief Access the process-wide offer store used by paired HTTPS routes.
   */
  host_store_t &global_store();

  /**
   * @brief Request one file chunk from a client that copied files to the host.
   */
  struct pull_request_t {
    std::uint32_t session_id = 0;
    std::string client_cert;
    std::string ticket;
    std::string offer_id;
    std::size_t index = 0;
    std::uint64_t offset = 0;
    std::size_t length = 0;
  };

  /**
   * @brief Wait for a client chunk delivered through the paired HTTPS endpoint.
   */
  std::optional<std::vector<std::uint8_t>> request_remote_chunk(const pull_request_t &request);

  /**
   * @brief Complete a pending client chunk request.
   *
   * @param ticket One-time request identifier.
   * @param client_cert Certificate accepted for the HTTPS request.
   * @param body Chunk bytes received from the client.
   * @param error Optional client-side error word.
   * @return True when a matching pending request was completed.
   */
  bool complete_remote_chunk(std::string_view ticket, std::string_view client_cert, std::string_view body, std::string_view error = {});

  /**
   * @brief Decode a clipboard frame received from a client.
   *
   * File offers are staged into a private temporary directory and exposed through
   * the host's native file clipboard on platforms that provide the integration.
   */
  void handle_clipboard_payload(std::uint32_t session_id, std::string_view client_cert, std::string_view payload);

  /**
   * @brief Stop and clear pending file-transfer requests.
   */
  void clear_remote_transfers();

}  // namespace file_transfer

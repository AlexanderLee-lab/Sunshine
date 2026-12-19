/**
 * @file src/file_transfer.cpp
 * @brief Host-side file offer model for bidirectional clipboard transfer.
 */

// standard includes
#include <algorithm>
#include <condition_variable>
#include <deque>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <ranges>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>

// local includes
#include "crypto.h"
#include "file_transfer.h"
#include "stream.h"
#include "utility.h"

#ifdef __APPLE__
  #include "platform/macos/clipboard_file_offer.h"
#endif

namespace file_transfer {
  namespace fs = std::filesystem;

  namespace {
    constexpr std::string_view SOURCE_CLIPBOARD = "clipboard";
    constexpr std::string_view SOURCE_SEND = "send";

    std::optional<std::int64_t> parse_integer(const nlohmann::json &value, const char *key) {
      if (!value.contains(key) || !value.at(key).is_number_integer()) {
        return std::nullopt;
      }
      const auto parsed = value.at(key).get<std::int64_t>();
      return parsed < 0 ? std::nullopt : std::optional {parsed};
    }

    std::optional<std::uint64_t> parse_unsigned(const nlohmann::json &value, const char *key) {
      if (!value.contains(key) || !value.at(key).is_number_unsigned()) {
        return std::nullopt;
      }
      return value.at(key).get<std::uint64_t>();
    }

    std::optional<std::string> parse_string(const nlohmann::json &value, const char *key) {
      if (!value.contains(key) || !value.at(key).is_string()) {
        return std::nullopt;
      }
      return value.at(key).get<std::string>();
    }

    bool is_expired(const offer_t &offer, std::chrono::system_clock::time_point now) {
      return offer.expires_at <= now;
    }

    std::string source_to_string(source_e source) {
      return source == source_e::clipboard ? std::string {SOURCE_CLIPBOARD} : std::string {SOURCE_SEND};
    }

    std::optional<source_e> source_from_string(std::string_view source) {
      if (source == SOURCE_CLIPBOARD) {
        return source_e::clipboard;
      }
      if (source == SOURCE_SEND) {
        return source_e::send;
      }
      return std::nullopt;
    }

    bool is_lower_hex(std::string_view value) {
      return value.size() == 64 && std::ranges::all_of(value, [](const char character) {
               return (character >= '0' && character <= '9') || (character >= 'a' && character <= 'f');
             });
    }

    std::optional<std::filesystem::path> regular_file_path(const std::filesystem::path &path) {
      std::error_code error;
      const auto status = fs::symlink_status(path, error);
      if (error || fs::is_symlink(status) || !fs::is_regular_file(status)) {
        return std::nullopt;
      }
      return path;
    }

    bool valid_offer_metadata(const offer_t &offer) {
      if (offer.version != PROTOCOL_VERSION || !is_lower_hex(offer.id) || offer.files.empty()) {
        return false;
      }

      if (offer.files.size() > MAX_OFFER_ENTRIES) {
        return false;
      }

      std::unordered_set<std::string> paths;
      std::uint64_t calculated_total = 0;
      for (const auto &file : offer.files) {
        if (!is_safe_relative_path(file.path) || !paths.emplace(file.path).second || (file.directory && file.size != 0)) {
          return false;
        }
        if (!file.directory) {
          if (std::numeric_limits<std::uint64_t>::max() - calculated_total < file.size) {
            return false;
          }
          calculated_total += file.size;
        }
      }
      return calculated_total == offer.total_size;
    }

    struct pending_chunk_t {
      std::uint32_t session_id = 0;
      std::string client_cert;
      std::size_t expected_length = 0;
      std::chrono::steady_clock::time_point deadline;
      std::mutex mutex;
      std::condition_variable condition;
      std::vector<std::uint8_t> bytes;
      std::string error;
      bool completed = false;
    };

    struct pending_chunk_handle_t {
      std::string ticket;
      std::shared_ptr<pending_chunk_t> pending;
    };

    struct staged_offer_job_t {
      std::uint32_t session_id = 0;
      std::string client_cert;
      offer_t offer;
    };

    std::mutex remote_mutex;
    std::unordered_map<std::string, std::shared_ptr<pending_chunk_t>> pending_chunks;
    std::mutex staged_mutex;
    std::vector<fs::path> staged_roots;
    std::mutex worker_mutex;
    std::condition_variable worker_cv;
    std::optional<staged_offer_job_t> pending_offer_job;
    std::thread staging_worker;
    bool worker_stopping = false;
    bool temp_root_initialized = false;

    constexpr auto REMOTE_CHUNK_TIMEOUT = std::chrono::seconds {30};
    constexpr std::size_t MAX_PENDING_CHUNKS = 32;
    constexpr std::size_t PIPELINE_WINDOW = 4;

    fs::path transfer_temp_root() {
      return fs::temp_directory_path() / "sunshine-file-transfer";
    }

    void cleanup_transfer_temp_root() {
      std::lock_guard lock {staged_mutex};
      staged_roots.clear();
      std::error_code error;
      fs::remove_all(transfer_temp_root(), error);
    }

    std::string random_identifier(std::size_t size);

    std::optional<pending_chunk_handle_t> start_remote_chunk(const pull_request_t &request) {
      if (request.session_id == 0 || request.offer_id.empty() || request.length == 0 || request.length > MAX_CHUNK_SIZE) {
        return std::nullopt;
      }

      auto pending = std::make_shared<pending_chunk_t>();
      pending->session_id = request.session_id;
      pending->client_cert = request.client_cert;
      pending->expected_length = request.length;
      pending->deadline = std::chrono::steady_clock::now() + REMOTE_CHUNK_TIMEOUT;
      const auto ticket = random_identifier(16);
      {
        std::lock_guard lock {remote_mutex};
        if (pending_chunks.size() >= MAX_PENDING_CHUNKS) {
          return std::nullopt;
        }
        pending_chunks.emplace(ticket, pending);
      }

      const auto send_request = stream::send_file_pull({
        .session_id = request.session_id,
        .client_cert = request.client_cert,
        .ticket = ticket,
        .offer_id = request.offer_id,
        .index = request.index,
        .offset = request.offset,
        .length = request.length,
      });
      if (!send_request) {
        std::lock_guard lock {remote_mutex};
        pending_chunks.erase(ticket);
        return std::nullopt;
      }
      return pending_chunk_handle_t {ticket, std::move(pending)};
    }

    void cancel_pending_chunk_handle(const pending_chunk_handle_t &handle) {
      std::lock_guard lock {remote_mutex};
      pending_chunks.erase(handle.ticket);
    }

    std::optional<std::vector<std::uint8_t>> wait_remote_chunk(const pending_chunk_handle_t &handle) {
      std::unique_lock lock {handle.pending->mutex};
      if (!handle.pending->condition.wait_until(lock, handle.pending->deadline, [&handle]() {
            return handle.pending->completed;
          })) {
        lock.unlock();
        cancel_pending_chunk_handle(handle);
        return std::nullopt;
      }
      if (!handle.pending->error.empty()) {
        return std::nullopt;
      }
      return handle.pending->bytes;
    }

    /**
     * @brief Encode random bytes as a lowercase hexadecimal wire identifier.
     */
    std::string random_identifier(std::size_t size) {
      constexpr std::string_view digits = "0123456789abcdef";
      std::string id;
      id.reserve(size * 2);
      for (const unsigned char byte : crypto::rand(size)) {
        id.push_back(digits[byte >> 4]);
        id.push_back(digits[byte & 0xf]);
      }
      return id;
    }

    bool decode_clipboard_frame(std::string_view payload, std::uint8_t &kind, std::string_view &body) {
      if (payload.size() < 10 || static_cast<std::uint8_t>(payload[0]) != CLIPBOARD_WIRE_VERSION) {
        return false;
      }
      const auto length = static_cast<std::uint32_t>(static_cast<std::uint8_t>(payload[6])) |
                          (static_cast<std::uint32_t>(static_cast<std::uint8_t>(payload[7])) << 8) |
                          (static_cast<std::uint32_t>(static_cast<std::uint8_t>(payload[8])) << 16) |
                          (static_cast<std::uint32_t>(static_cast<std::uint8_t>(payload[9])) << 24);
      if (length != payload.size() - 10 || length > MAX_CLIPBOARD_PAYLOAD) {
        return false;
      }
      kind = static_cast<std::uint8_t>(payload[1]);
      body = payload.substr(10);
      return true;
    }

    std::optional<fs::path> staged_path(const fs::path &root, std::string_view relative) {
      if (!is_safe_relative_path(relative)) {
        return std::nullopt;
      }
      const auto target = root / fs::path {std::string {relative}};
      std::error_code error;
      const auto normalized_root = fs::weakly_canonical(root, error);
      if (error) {
        return std::nullopt;
      }
      const auto normalized_parent = fs::weakly_canonical(target.parent_path(), error);
      if (error) {
        return std::nullopt;
      }
      const auto normalized_target = normalized_parent / target.filename();
      const auto relative_target = normalized_target.lexically_relative(normalized_root);
      if (relative_target.empty() || relative_target.is_absolute() || relative_target.has_root_name() || relative_target.has_root_directory()) {
        return std::nullopt;
      }
      for (const auto &component : relative_target) {
        if (component == "..") {
          return std::nullopt;
        }
      }
      return target;
    }

    bool stage_remote_offer(std::uint32_t session_id, std::string client_cert, offer_t offer) {
#ifdef __APPLE__
      {
        std::lock_guard lock {staged_mutex};
        if (!temp_root_initialized) {
          temp_root_initialized = true;
          std::error_code cleanup_error;
          fs::remove_all(transfer_temp_root(), cleanup_error);
        }
      }
      const auto root = transfer_temp_root() / offer.id;
      std::error_code error;
      fs::remove_all(root, error);
      fs::create_directories(root, error);
      if (error) {
        return false;
      }

      std::vector<fs::path> regular_files;
      std::vector<fs::path> clipboard_paths;
      std::unordered_set<std::string> top_level;
      for (const auto &entry : offer.files) {
        const auto target = staged_path(root, entry.path);
        if (!target) {
          return false;
        }
        if (entry.directory) {
          fs::create_directories(*target, error);
          if (error) {
            return false;
          }
        } else {
          fs::create_directories(target->parent_path(), error);
          if (error) {
            return false;
          }
          std::ofstream output(*target, std::ios::binary | std::ios::trunc);
          if (!output) {
            return false;
          }

          struct inflight_chunk_t {
            std::size_t requested_length = 0;
            pending_chunk_handle_t handle;
          };

          std::deque<inflight_chunk_t> inflight;
          auto cancel_inflight = [&inflight]() {
            for (const auto &item : inflight) {
              cancel_pending_chunk_handle(item.handle);
            }
            inflight.clear();
          };
          std::uint64_t next_offset = 0;
          std::uint64_t written_offset = 0;
          auto enqueue_chunks = [&]() -> bool {
            while (next_offset < entry.size && inflight.size() < PIPELINE_WINDOW) {
              const auto length = static_cast<std::size_t>(std::min<std::uint64_t>(MAX_CHUNK_SIZE, entry.size - next_offset));
              auto handle = start_remote_chunk({
                .session_id = session_id,
                .client_cert = client_cert,
                .ticket = {},
                .offer_id = offer.id,
                .index = regular_files.size(),
                .offset = next_offset,
                .length = length,
              });
              if (!handle) {
                return false;
              }
              inflight.push_back({length, std::move(*handle)});
              next_offset += length;
            }
            return true;
          };

          if (!enqueue_chunks()) {
            cancel_inflight();
            return false;
          }
          while (!inflight.empty()) {
            const auto current = std::move(inflight.front());
            inflight.pop_front();
            const auto bytes = wait_remote_chunk(current.handle);
            if (!bytes || bytes->empty() || bytes->size() > current.requested_length) {
              cancel_inflight();
              return false;
            }
            output.write(reinterpret_cast<const char *>(bytes->data()), static_cast<std::streamsize>(bytes->size()));
            if (!output) {
              cancel_inflight();
              return false;
            }
            written_offset += bytes->size();
            if (bytes->size() < current.requested_length) {
              // Short read: cancel speculatively queued later chunks and resume from actual offset.
              cancel_inflight();
              next_offset = written_offset;
            }
            if (!enqueue_chunks()) {
              cancel_inflight();
              return false;
            }
          }
          if (written_offset != entry.size) {
            return false;
          }
          regular_files.push_back(*target);
        }

        const auto separator = entry.path.find('/');
        const auto top = separator == std::string::npos ? entry.path : entry.path.substr(0, separator);
        if (top_level.emplace(top).second) {
          const auto top_path = root / fs::path {top};
          clipboard_paths.push_back(top_path);
        }
      }

      if (!platf::macos::write_clipboard_file_offer(clipboard_paths)) {
        return false;
      }
      {
        std::lock_guard lock {staged_mutex};
        staged_roots.push_back(root);
        while (staged_roots.size() > MAX_RETAINED_OFFERS) {
          const auto old = staged_roots.front();
          staged_roots.erase(staged_roots.begin());
          std::error_code cleanup_error;
          fs::remove_all(old, cleanup_error);
        }
      }
      BOOST_LOG(info) << "Staged "sv << offer.files.size() << " client file entries on the host clipboard"sv;
      return true;
#else
      (void) session_id;
      (void) client_cert;
      (void) offer;
      return false;
#endif
    }
  }  // namespace

  bool is_safe_relative_path(std::string_view path) {
    if (path.empty() || path.front() == '/' || path.find('\\') != std::string_view::npos || path.find('\0') != std::string_view::npos) {
      return false;
    }

    fs::path candidate {std::string {path}};
    if (candidate.is_absolute() || candidate.has_root_name() || candidate.has_root_directory()) {
      return false;
    }

    for (const auto &component : candidate) {
      if (component == "." || component == ".." || component.empty()) {
        return false;
      }
    }
    return true;
  }

  std::string generate_offer_id() {
    return random_identifier(32);
  }

  nlohmann::json to_json(const offer_t &offer) {
    nlohmann::json files = nlohmann::json::array();
    for (const auto &file : offer.files) {
      files.push_back({
        {"path", file.path},
        {"size", file.size},
        {"dir", file.directory},
        {"mtime", file.modified_time},
      });
    }

    const auto expires_in = std::chrono::duration_cast<std::chrono::seconds>(offer.expires_at - std::chrono::system_clock::now()).count();
    return {
      {"version", offer.version},
      {"id", offer.id},
      {"type", "files"},
      {"source", source_to_string(offer.source)},
      {"total_size", offer.total_size},
      {"expires_in", std::max<std::int64_t>(0, expires_in)},
      {"files", std::move(files)},
    };
  }

  std::optional<offer_t> from_json(const nlohmann::json &value) {
    if (!value.is_object() || !value.contains("version") || value.at("version") != PROTOCOL_VERSION) {
      return std::nullopt;
    }

    const auto id = parse_string(value, "id");
    const auto source_string = parse_string(value, "source");
    const auto total_size = parse_unsigned(value, "total_size");
    const auto expires_in = parse_integer(value, "expires_in");
    if (!id || !source_string || !total_size || !expires_in || !is_lower_hex(*id)) {
      return std::nullopt;
    }

    const auto source = source_from_string(*source_string);
    if (!source || !value.contains("files") || !value.at("files").is_array() || value.at("files").empty()) {
      return std::nullopt;
    }

    offer_t offer {
      .version = PROTOCOL_VERSION,
      .id = *id,
      .source = *source,
      .total_size = *total_size,
      .expires_at = std::chrono::system_clock::now() + std::chrono::seconds {*expires_in},
      .files = {},
    };

    for (const auto &file_value : value.at("files")) {
      if (!file_value.is_object()) {
        return std::nullopt;
      }

      const auto path = parse_string(file_value, "path");
      const auto size = parse_unsigned(file_value, "size");
      const auto modified_time = parse_integer(file_value, "mtime");
      if (!path || !size || !modified_time || !file_value.contains("dir") || !file_value.at("dir").is_boolean() || !is_safe_relative_path(*path)) {
        return std::nullopt;
      }

      const bool directory = file_value.at("dir").get<bool>();
      offer.files.push_back({*path, *size, directory, *modified_time});
    }

    if (!valid_offer_metadata(offer)) {
      return std::nullopt;
    }
    return offer;
  }

  std::optional<registered_offer_t> register_offer(offer_t offer, std::vector<fs::path> source_paths) {
    if (!valid_offer_metadata(offer)) {
      return std::nullopt;
    }

    const auto regular_files = std::ranges::count_if(offer.files, [](const auto &file) {
      return !file.directory;
    });
    if (regular_files != source_paths.size()) {
      return std::nullopt;
    }

    return registered_offer_t {std::move(offer), std::move(source_paths)};
  }

  host_store_t::host_store_t(std::size_t max_offers):
      max_offers_(std::max<std::size_t>(1, max_offers)) {
  }

  bool host_store_t::add(registered_offer_t registered_offer, std::chrono::system_clock::time_point now) {
    if (registered_offer.offer.id.empty() || registered_offer.offer.files.empty() || is_expired(registered_offer.offer, now)) {
      return false;
    }

    std::lock_guard lock {mutex_};
    offers_.erase(std::remove_if(offers_.begin(), offers_.end(), [&](const auto &entry) {
                    return is_expired(entry.offer, now) || entry.offer.id == registered_offer.offer.id;
                  }),
                  offers_.end());
    if (offers_.size() >= max_offers_) {
      offers_.erase(offers_.begin());
    }
    offers_.push_back(std::move(registered_offer));
    return true;
  }

  std::optional<registered_offer_t> host_store_t::get(std::string_view id, std::chrono::system_clock::time_point now) {
    std::lock_guard lock {mutex_};
    offers_.erase(std::remove_if(offers_.begin(), offers_.end(), [&](const auto &entry) {
                    return is_expired(entry.offer, now);
                  }),
                  offers_.end());
    const auto it = std::ranges::find(offers_, id, [](const auto &entry) {
      return entry.offer.id;
    });
    return it == offers_.end() ? std::nullopt : std::optional {*it};
  }

  std::optional<std::vector<std::uint8_t>> host_store_t::read_range(
    std::string_view id,
    std::size_t index,
    std::uint64_t offset,
    std::size_t length,
    std::chrono::system_clock::time_point now
  ) {
    if (length == 0 || length > MAX_CHUNK_SIZE) {
      return std::nullopt;
    }

    const auto registered = get(id, now);
    if (!registered) {
      return std::nullopt;
    }

    std::size_t source_index = 0;
    for (const auto &entry : registered->offer.files) {
      if (entry.directory) {
        continue;
      }
      if (source_index == index) {
        if (source_index >= registered->source_paths.size()) {
          return std::nullopt;
        }
        const auto source = regular_file_path(registered->source_paths[source_index]);
        if (!source) {
          return std::nullopt;
        }
        std::ifstream input(*source, std::ios::binary);
        if (!input) {
          return std::nullopt;
        }
        input.seekg(0, std::ios::end);
        const auto actual_size = input.tellg();
        if (actual_size < 0 || static_cast<std::uint64_t>(actual_size) != entry.size || offset >= entry.size) {
          return std::nullopt;
        }
        const auto remaining = entry.size - offset;
        const auto read_size = static_cast<std::size_t>(std::min<std::uint64_t>(remaining, length));
        input.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
        std::vector<std::uint8_t> result(read_size);
        input.read(reinterpret_cast<char *>(result.data()), static_cast<std::streamsize>(read_size));
        if (input.gcount() != static_cast<std::streamsize>(read_size)) {
          return std::nullopt;
        }
        return result;
      }
      ++source_index;
    }
    return std::nullopt;
  }

  std::size_t host_store_t::purge_expired(std::chrono::system_clock::time_point now) {
    std::lock_guard lock {mutex_};
    const auto before = offers_.size();
    offers_.erase(std::remove_if(offers_.begin(), offers_.end(), [&](const auto &entry) {
                    return is_expired(entry.offer, now);
                  }),
                  offers_.end());
    return before - offers_.size();
  }

  std::size_t host_store_t::size() const {
    std::lock_guard lock {mutex_};
    return offers_.size();
  }

  std::optional<fs::path> host_store_t::source_path(std::string_view id, std::size_t index, std::uint64_t expected_size) {
    const auto registered = get(id);
    if (!registered) {
      return std::nullopt;
    }
    std::size_t source_index = 0;
    for (const auto &entry : registered->offer.files) {
      if (entry.directory) {
        continue;
      }
      if (source_index == index) {
        if (source_index >= registered->source_paths.size() || entry.size != expected_size) {
          return std::nullopt;
        }
        const auto source = regular_file_path(registered->source_paths[source_index]);
        if (!source) {
          return std::nullopt;
        }
        std::error_code error;
        if (fs::file_size(*source, error) != expected_size || error) {
          return std::nullopt;
        }
        return source;
      }
      ++source_index;
    }
    return std::nullopt;
  }

  host_store_t &global_store() {
    static host_store_t store;
    return store;
  }

  std::optional<std::vector<std::uint8_t>> request_remote_chunk(const pull_request_t &request) {
    const auto handle = start_remote_chunk(request);
    if (!handle) {
      return std::nullopt;
    }
    return wait_remote_chunk(*handle);
  }

  bool complete_remote_chunk(std::string_view ticket, std::string_view client_cert, std::string_view body, std::string_view error) {
    std::shared_ptr<pending_chunk_t> pending;
    {
      std::lock_guard lock {remote_mutex};
      const auto it = pending_chunks.find(std::string {ticket});
      if (it == pending_chunks.end()) {
        return false;
      }
      pending = it->second;
    }

    {
      std::lock_guard lock {pending->mutex};
      if (!pending->client_cert.empty() && pending->client_cert != client_cert) {
        return false;
      }
      if (body.size() > pending->expected_length) {
        pending->error = "too_long";
      } else if (!error.empty()) {
        pending->error = std::string {error.substr(0, 32)};
      } else {
        pending->bytes.assign(body.begin(), body.end());
      }
      pending->completed = true;
    }
    {
      std::lock_guard lock {remote_mutex};
      pending_chunks.erase(std::string {ticket});
    }
    pending->condition.notify_one();
    return true;
  }

  void handle_clipboard_payload(std::uint32_t session_id, std::string_view client_cert, std::string_view payload) {
    std::uint8_t kind = 0;
    std::string_view body;
    if (!decode_clipboard_frame(payload, kind, body) || kind != CLIPBOARD_KIND_FILE_OFFER) {
      return;
    }
    try {
      const auto json = nlohmann::json::parse(body);
      const auto offer = from_json(json);
      if (!offer) {
        BOOST_LOG(warning) << "Ignoring malformed client file offer"sv;
        return;
      }
      std::lock_guard lock {worker_mutex};
      pending_offer_job = staged_offer_job_t {
        .session_id = session_id,
        .client_cert = std::string {client_cert},
        .offer = *offer,
      };
      if (!staging_worker.joinable()) {
        worker_stopping = false;
        staging_worker = std::thread([]() {
          for (;;) {
            staged_offer_job_t job;
            {
              std::unique_lock lock {worker_mutex};
              worker_cv.wait(lock, []() {
                return worker_stopping || pending_offer_job.has_value();
              });
              if (worker_stopping) {
                return;
              }
              job = std::move(*pending_offer_job);
              pending_offer_job.reset();
            }
            if (!stage_remote_offer(job.session_id, std::move(job.client_cert), std::move(job.offer))) {
              BOOST_LOG(warning) << "Client file offer could not be staged on the host clipboard"sv;
            }
          }
        });
      }
      worker_cv.notify_one();
    } catch (const nlohmann::json::exception &) {
      BOOST_LOG(warning) << "Ignoring malformed client file offer JSON"sv;
    }
  }

  void clear_remote_transfers() {
    {
      std::lock_guard lock {worker_mutex};
      worker_stopping = true;
      pending_offer_job.reset();
    }
    worker_cv.notify_all();

    std::vector<std::shared_ptr<pending_chunk_t>> pending;
    {
      std::lock_guard lock {remote_mutex};
      for (auto &[ticket, request] : pending_chunks) {
        pending.push_back(request);
      }
      pending_chunks.clear();
    }
    for (const auto &request : pending) {
      {
        std::lock_guard lock {request->mutex};
        request->error = "cancelled";
        request->completed = true;
      }
      request->condition.notify_one();
    }

    std::thread worker_to_join;
    {
      std::lock_guard lock {worker_mutex};
      if (staging_worker.joinable()) {
        worker_to_join = std::move(staging_worker);
      }
    }
    if (worker_to_join.joinable()) {
      worker_to_join.join();
    }
    cleanup_transfer_temp_root();
  }

}  // namespace file_transfer

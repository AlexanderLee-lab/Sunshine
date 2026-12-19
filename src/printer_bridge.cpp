/**
 * @file src/printer_bridge.cpp
 * @brief Versioned protocol model for the host-side IPP printer bridge.
 */

// standard includes
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <limits>
#include <ranges>
#include <sstream>
#include <system_error>
#include <unordered_map>
#include <unordered_set>

#if defined(__APPLE__)
  #include <sys/wait.h>
  #include <unistd.h>
#endif

// local includes
#include "crypto.h"
#include "printer_bridge.h"
#include "utility.h"

namespace printer_bridge {
  namespace {
    constexpr std::string_view TYPE_PRINTERS = "printers";
    constexpr std::string_view TYPE_PRINT_JOB = "print_job";
    constexpr std::string_view TRANSPORT_IPP = "ipp";
    constexpr std::string_view STATE_IDLE = "idle";
    constexpr std::string_view STATE_PRINTING = "printing";
    constexpr std::string_view STATE_STOPPED = "stopped";
    constexpr std::string_view STATE_UNKNOWN = "unknown";
    constexpr std::string_view PDF_FORMAT = "application/pdf";

    std::string job_state_to_string(job_state_e state) {
      switch (state) {
        case job_state_e::receiving:
          return "receiving";
        case job_state_e::printing:
          return "printing";
        case job_state_e::completed:
          return "completed";
        case job_state_e::failed:
          return "failed";
        case job_state_e::cancelled:
          return "cancelled";
        case job_state_e::expired:
          return "expired";
      }
      return "failed";
    }

    std::uint16_t read_u16(std::string_view bytes, std::size_t offset) {
      return static_cast<std::uint16_t>(static_cast<std::uint8_t>(bytes[offset])) |
             static_cast<std::uint16_t>(static_cast<std::uint8_t>(bytes[offset + 1])) << 8;
    }

    std::uint32_t read_u32(std::string_view bytes, std::size_t offset) {
      return static_cast<std::uint32_t>(static_cast<std::uint8_t>(bytes[offset])) |
             static_cast<std::uint32_t>(static_cast<std::uint8_t>(bytes[offset + 1])) << 8 |
             static_cast<std::uint32_t>(static_cast<std::uint8_t>(bytes[offset + 2])) << 16 |
             static_cast<std::uint32_t>(static_cast<std::uint8_t>(bytes[offset + 3])) << 24;
    }

    std::uint64_t read_u64(std::string_view bytes, std::size_t offset) {
      std::uint64_t value = 0;
      for (std::size_t index = 0; index < sizeof(value); ++index) {
        value |= static_cast<std::uint64_t>(static_cast<std::uint8_t>(bytes[offset + index])) << (index * 8);
      }
      return value;
    }

    void append_u16(std::string &bytes, std::uint16_t value) {
      bytes.push_back(static_cast<char>(value & 0xff));
      bytes.push_back(static_cast<char>((value >> 8) & 0xff));
    }

    void append_u32(std::string &bytes, std::uint32_t value) {
      for (std::size_t index = 0; index < sizeof(value); ++index) {
        bytes.push_back(static_cast<char>((value >> (index * 8)) & 0xff));
      }
    }

    void append_u64(std::string &bytes, std::uint64_t value) {
      for (std::size_t index = 0; index < sizeof(value); ++index) {
        bytes.push_back(static_cast<char>((value >> (index * 8)) & 0xff));
      }
    }

#if !defined(__APPLE__)
    printer_list_t unavailable_provider() {
      return {};
    }

    std::optional<std::string> unavailable_submitter(const printer_t &, const job_t &, const std::filesystem::path &) {
      return "No local IPP print backend is available";
    }
#endif

#if defined(__APPLE__)
    namespace platform {
      printer_list_t macos_printer_provider() {
        printer_list_t result;
        std::unordered_map<std::string, std::string> device_uris;
        if (auto *pipe = ::popen("LANG=C /usr/bin/lpstat -v", "r")) {
          char buffer[1024];
          while (std::fgets(buffer, sizeof(buffer), pipe)) {
            std::string line {buffer};
            std::size_t queue_begin = 0;
            std::size_t separator = std::string::npos;
            if (line.starts_with("device for ")) {
              queue_begin = 11;
              separator = line.find(':', queue_begin);
            } else if (line.starts_with("用于")) {
              queue_begin = 6;
              const auto queue_end = line.find("的设备", queue_begin);
              separator = queue_end == std::string::npos ? std::string::npos : line.find_first_of(":：", queue_end + std::string_view {"的设备"}.size());
              if (separator != std::string::npos) {
                auto queue = line.substr(queue_begin, line.find("的设备", queue_begin) - queue_begin);
                const auto fullwidth_colon = line.compare(separator, std::string_view {"："}.size(), "：") == 0;
                auto uri = line.substr(separator + (fullwidth_colon ? 3 : 1));
                while (!uri.empty() && (uri.back() == '\n' || uri.back() == '\r' || uri.back() == ' ')) {
                  uri.pop_back();
                }
                if (is_safe_token(queue) && !uri.empty()) {
                  device_uris.emplace(std::move(queue), std::move(uri));
                }
              }
              continue;
            }
            if (separator == std::string::npos) {
              continue;
            }
            auto queue = line.substr(queue_begin, separator - queue_begin);
            auto uri = line.substr(separator + 1);
            while (!uri.empty() && (uri.back() == '\n' || uri.back() == '\r' || uri.back() == ' ')) {
              uri.pop_back();
            }
            if (is_safe_token(queue) && !uri.empty()) {
              device_uris.emplace(std::move(queue), std::move(uri));
            }
          }
          ::pclose(pipe);
        }

        std::unordered_map<std::string, state_e> states;
        if (auto *pipe = ::popen("LANG=C /usr/bin/lpstat -p", "r")) {
          char buffer[1024];
          while (std::fgets(buffer, sizeof(buffer), pipe)) {
            std::istringstream line {buffer};
            std::string printer_word;
            std::string queue;
            std::string state_word;
            line >> printer_word >> queue >> state_word;
            if (printer_word == "printer" && is_safe_token(queue)) {
              const bool stopped = state_word == "disabled";
              const bool printing = state_word == "is" && line.str().find("printing") != std::string::npos;
              states[queue] = stopped ? state_e::stopped : printing ? state_e::printing :
                                                                      state_e::idle;
              continue;
            }
            if (line.str().starts_with("打印机")) {
              const auto queue_begin = std::string {"打印机"}.size();
              const auto text = line.str();
              const auto idle_begin = text.find("闲置", queue_begin);
              const auto stopped_begin = text.find("停用", queue_begin);
              const auto printing_begin = text.find("正在打印", queue_begin);
              const auto state_begin = std::min({idle_begin, stopped_begin, printing_begin});
              if (state_begin != std::string::npos) {
                queue = line.str().substr(queue_begin, state_begin - queue_begin);
                const auto description = line.str().substr(state_begin);
                const bool stopped = description.find("停") != std::string::npos;
                const bool printing = description.find("打印") != std::string::npos;
                if (is_safe_token(queue)) {
                  states[queue] = stopped ? state_e::stopped : printing ? state_e::printing :
                                                                          state_e::idle;
                }
              }
            }
          }
          ::pclose(pipe);
        }

        for (const auto &[queue, uri] : device_uris) {
          const auto state = states.contains(queue) ? states.at(queue) : state_e::unknown;
          result.printers.push_back({
            .id = make_printer_id(queue, uri),
            .name = queue,
            .transport = transport_e::ipp,
            .state = state,
            .accepting_jobs = state != state_e::stopped && state != state_e::unknown,
            .formats = {"application/pdf"},
          });
        }
        return result;
      }

      std::optional<std::string> macos_job_submitter(const printer_t &printer, const job_t &job, const std::filesystem::path &temporary_file) {
        const auto printers = macos_printer_provider();
        const auto queue = std::ranges::find_if(printers.printers, [&printer](const auto &item) {
          return item.id == printer.id;
        });
        if (queue == printers.printers.end()) {
          return "Printer queue is no longer available";
        }
        const auto queue_name = queue->name;
        const auto child = ::fork();
        if (child < 0) {
          return "Cannot start local print command";
        }
        if (child == 0) {
          ::execl("/usr/bin/lp", "lp", "-d", queue_name.c_str(), "-t", job.document_name.c_str(), "-o", "document-format=application/pdf", temporary_file.c_str(), static_cast<char *>(nullptr));
          _exit(127);
        }
        int status = 0;
        if (::waitpid(child, &status, 0) < 0 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
          return "Local print command failed";
        }
        return std::nullopt;
      }
    }  // namespace platform
#endif

    printer_provider_t default_provider() {
#if defined(__APPLE__)
      return platform::macos_printer_provider;
#else
      return unavailable_provider;
#endif
    }

    job_submitter_t default_submitter() {
#if defined(__APPLE__)
      return platform::macos_job_submitter;
#else
      return unavailable_submitter;
#endif
    }

    std::filesystem::path default_temporary_root() {
      std::error_code ec;
      auto root = std::filesystem::temp_directory_path(ec);
      return ec ? std::filesystem::path {} : root / "sunshine-printer-bridge";
    }

    std::optional<std::string> string_value(const nlohmann::json &value, const char *key, std::size_t maximum = 0) {
      if (!value.contains(key) || !value.at(key).is_string()) {
        return std::nullopt;
      }
      auto result = value.at(key).get<std::string>();
      if (maximum != 0 && result.size() > maximum) {
        return std::nullopt;
      }
      return result;
    }

    std::optional<std::uint64_t> unsigned_value(const nlohmann::json &value, const char *key) {
      if (!value.contains(key) || !value.at(key).is_number_unsigned()) {
        return std::nullopt;
      }
      return value.at(key).get<std::uint64_t>();
    }

    std::string state_to_string(state_e state) {
      switch (state) {
        case state_e::idle:
          return std::string {STATE_IDLE};
        case state_e::printing:
          return std::string {STATE_PRINTING};
        case state_e::stopped:
          return std::string {STATE_STOPPED};
        case state_e::unknown:
          return std::string {STATE_UNKNOWN};
      }
      return std::string {STATE_UNKNOWN};
    }

    std::optional<state_e> state_from_string(std::string_view state) {
      if (state == STATE_IDLE) {
        return state_e::idle;
      }
      if (state == STATE_PRINTING) {
        return state_e::printing;
      }
      if (state == STATE_STOPPED) {
        return state_e::stopped;
      }
      if (state == STATE_UNKNOWN) {
        return state_e::unknown;
      }
      return std::nullopt;
    }

    bool valid_format(std::string_view format) {
      return format == PDF_FORMAT;
    }

    bool valid_document_name(std::string_view name) {
      return !name.empty() && name.size() <= 255 && name.find('/') == std::string_view::npos && name.find('\\') == std::string_view::npos && std::ranges::all_of(name, [](const char character) {
        return static_cast<unsigned char>(character) >= 0x20 && character != 0x7f;
      });
    }

    bool valid_printer(const printer_t &printer) {
      if (!is_safe_token(printer.id) || printer.name.empty() || printer.name.size() > 255 || printer.transport != transport_e::ipp || printer.formats.empty() || printer.formats.size() > 16) {
        return false;
      }
      return std::ranges::all_of(printer.formats, [](const auto &format) {
        return valid_format(format);
      });
    }

    bool valid_job(const job_t &job) {
      return job.version == PROTOCOL_VERSION && is_safe_token(job.id) && is_safe_token(job.printer_id) && valid_document_name(job.document_name) && valid_format(job.format) && job.total_size > 0 && job.total_size <= MAX_JOB_SIZE;
    }
  }  // namespace

  bool is_safe_token(std::string_view value, std::size_t maximum) {
    if (value.empty() || value.size() > maximum) {
      return false;
    }
    return std::ranges::all_of(value, [](const char character) {
      return (character >= 'a' && character <= 'z') || (character >= 'A' && character <= 'Z') ||
             (character >= '0' && character <= '9') || character == '.' || character == '_' || character == '-';
    });
  }

  std::string make_printer_id(std::string_view queue_name, std::string_view device_uri) {
    const auto digest = crypto::hash(std::string {queue_name} + '\n' + std::string {device_uri});
    return "printer-" + util::hex(digest).to_string();
  }

  nlohmann::json to_json(const printer_list_t &list) {
    nlohmann::json printers = nlohmann::json::array();
    for (const auto &printer : list.printers) {
      nlohmann::json formats = nlohmann::json::array();
      for (const auto &format : printer.formats) {
        formats.push_back(format);
      }
      printers.push_back({
        {"id", printer.id},
        {"name", printer.name},
        {"transport", TRANSPORT_IPP},
        {"state", state_to_string(printer.state)},
        {"accepting_jobs", printer.accepting_jobs},
        {"formats", std::move(formats)},
      });
    }
    return {
      {"version", list.version},
      {"type", TYPE_PRINTERS},
      {"transport", TRANSPORT_IPP},
      {"printers", std::move(printers)},
    };
  }

  std::optional<printer_list_t> printer_list_from_json(const nlohmann::json &value) {
    if (!value.is_object() || !value.contains("version") || value.at("version") != PROTOCOL_VERSION || value.value("type", "") != TYPE_PRINTERS || value.value("transport", "") != TRANSPORT_IPP || !value.contains("printers") || !value.at("printers").is_array() || value.at("printers").size() > MAX_PRINTERS) {
      return std::nullopt;
    }

    printer_list_t list;
    for (const auto &item : value.at("printers")) {
      if (!item.is_object() || !item.contains("accepting_jobs") || !item.at("accepting_jobs").is_boolean() || !item.contains("formats") || !item.at("formats").is_array()) {
        return std::nullopt;
      }
      const auto id = string_value(item, "id");
      const auto name = string_value(item, "name", 255);
      const auto transport = string_value(item, "transport");
      const auto state = string_value(item, "state");
      if (!id || !name || !transport || !state || *transport != TRANSPORT_IPP || item.at("formats").empty() || item.at("formats").size() > 16) {
        return std::nullopt;
      }
      const auto parsed_state = state_from_string(*state);
      if (!parsed_state) {
        return std::nullopt;
      }

      printer_t printer {
        .id = *id,
        .name = *name,
        .transport = transport_e::ipp,
        .state = *parsed_state,
        .accepting_jobs = item.at("accepting_jobs").get<bool>(),
        .formats = {},
      };
      for (const auto &format : item.at("formats")) {
        if (!format.is_string()) {
          return std::nullopt;
        }
        printer.formats.push_back(format.get<std::string>());
      }
      if (!valid_printer(printer)) {
        return std::nullopt;
      }
      list.printers.push_back(std::move(printer));
    }

    std::unordered_set<std::string> ids;
    if (!std::ranges::all_of(list.printers, [&ids](const auto &printer) {
          return ids.emplace(printer.id).second;
        })) {
      return std::nullopt;
    }
    return list;
  }

  nlohmann::json to_json(const job_t &job) {
    return {
      {"version", job.version},
      {"type", TYPE_PRINT_JOB},
      {"transport", TRANSPORT_IPP},
      {"id", job.id},
      {"printer_id", job.printer_id},
      {"document_name", job.document_name},
      {"format", job.format},
      {"total_size", job.total_size},
    };
  }

  std::optional<job_t> job_from_json(const nlohmann::json &value) {
    if (!value.is_object() || !value.contains("version") || value.at("version") != PROTOCOL_VERSION || value.value("type", "") != TYPE_PRINT_JOB || value.value("transport", "") != TRANSPORT_IPP) {
      return std::nullopt;
    }
    const auto id = string_value(value, "id");
    const auto printer_id = string_value(value, "printer_id");
    const auto document_name = string_value(value, "document_name", 255);
    const auto format = string_value(value, "format");
    const auto total_size = unsigned_value(value, "total_size");
    if (!id || !printer_id || !document_name || !format || !total_size) {
      return std::nullopt;
    }
    job_t job {
      .version = PROTOCOL_VERSION,
      .id = *id,
      .printer_id = *printer_id,
      .document_name = *document_name,
      .format = *format,
      .total_size = *total_size,
    };
    return valid_job(job) ? std::optional {std::move(job)} : std::nullopt;
  }

  bool is_valid_chunk(const job_t &job, std::uint64_t offset, std::size_t length, bool last) {
    if (!valid_job(job) || length == 0 || length > MAX_CHUNK_SIZE || offset >= job.total_size || length > job.total_size - offset) {
      return false;
    }
    const bool reaches_end = offset + length == job.total_size;
    return last == reaches_end;
  }

  std::optional<data_frame_t> data_frame_from_bytes(std::string_view bytes) {
    constexpr std::size_t header_size = 4 + 2 + 8 + 1 + 4;
    if (bytes.size() < header_size || bytes.substr(0, DATA_FRAME_MAGIC.size()) != DATA_FRAME_MAGIC) {
      return std::nullopt;
    }
    const auto job_id_size = read_u16(bytes, 4);
    const auto offset = read_u64(bytes, 6);
    const auto flags = static_cast<std::uint8_t>(bytes[14]);
    const auto data_size = read_u32(bytes, 15);
    if (flags & 0xfe || job_id_size == 0 || job_id_size > 128 || data_size == 0 || data_size > MAX_CHUNK_SIZE || header_size + job_id_size + data_size != bytes.size()) {
      return std::nullopt;
    }
    const std::string job_id {bytes.substr(header_size, job_id_size)};
    if (!is_safe_token(job_id)) {
      return std::nullopt;
    }
    return data_frame_t {
      .job_id = job_id,
      .offset = offset,
      .last = (flags & 1) != 0,
      .data = std::string {bytes.substr(header_size + job_id_size)},
    };
  }

  std::optional<std::string> data_frame_to_bytes(const data_frame_t &frame) {
    if (!is_safe_token(frame.job_id) || frame.job_id.size() > std::numeric_limits<std::uint16_t>::max() || frame.data.empty() || frame.data.size() > MAX_CHUNK_SIZE || frame.offset > std::numeric_limits<std::uint64_t>::max() - frame.data.size()) {
      return std::nullopt;
    }
    std::string bytes;
    bytes.reserve(4 + 2 + 8 + 1 + 4 + frame.job_id.size() + frame.data.size());
    bytes.append(DATA_FRAME_MAGIC);
    append_u16(bytes, static_cast<std::uint16_t>(frame.job_id.size()));
    append_u64(bytes, frame.offset);
    bytes.push_back(static_cast<char>(frame.last ? 1 : 0));
    append_u32(bytes, static_cast<std::uint32_t>(frame.data.size()));
    bytes.append(frame.job_id);
    bytes.append(frame.data);
    return bytes;
  }

  nlohmann::json to_json(const job_status_t &status) {
    return {
      {"version", status.job.version},
      {"type", "print_job_status"},
      {"transport", TRANSPORT_IPP},
      {"job", to_json(status.job)},
      {"state", job_state_to_string(status.state)},
      {"received_size", status.received_size},
      {"message", status.message},
    };
  }

  host_service_t::host_service_t(printer_provider_t provider, job_submitter_t submitter, std::filesystem::path temporary_root, std::chrono::seconds job_timeout, std::size_t maximum_jobs):
      provider_ {provider ? std::move(provider) : default_provider()},
      submitter_ {submitter ? std::move(submitter) : default_submitter()},
      temporary_root_ {temporary_root.empty() ? default_temporary_root() : std::move(temporary_root)},
      job_timeout_ {job_timeout},
      maximum_jobs_ {maximum_jobs} {}

  void host_service_t::purge_expired_locked(std::chrono::steady_clock::time_point now) {
    for (auto &[id, job] : jobs_) {
      if (job.status.state == job_state_e::expired || now < job.expires_at) {
        continue;
      }
      job.status.state = job_state_e::expired;
      job.status.message = "Print job timed out";
      std::error_code ec;
      std::filesystem::remove(job.temporary_file, ec);
    }
  }

  operation_result_t host_service_t::lookup_locked(std::string_view client_identity, std::string_view job_id, active_job_t *&job) {
    if (client_identity.empty() || !is_safe_token(job_id)) {
      return {.ok = false, .message = "Invalid client or job identity"};
    }
    auto found = jobs_.find(std::string {job_id});
    if (found == jobs_.end()) {
      return {.ok = false, .message = "Print job was not found"};
    }
    job = &found->second;
    if (job->client_identity != client_identity) {
      return {.ok = false, .message = "Print job belongs to another paired client"};
    }
    return {.ok = true, .status = job->status};
  }

  printer_list_t host_service_t::list() {
    auto result = provider_();
    if (result.version != PROTOCOL_VERSION || result.transport != transport_e::ipp || result.printers.size() > MAX_PRINTERS) {
      return {};
    }
    return result;
  }

  operation_result_t host_service_t::begin(std::string_view client_identity, const job_t &job) {
    if (client_identity.empty() || !valid_job(job)) {
      return {.ok = false, .message = "Invalid client or print job"};
    }

    std::lock_guard lock {mutex_};
    const auto now = std::chrono::steady_clock::now();
    purge_expired_locked(now);
    if (jobs_.contains(job.id)) {
      return {.ok = false, .message = "Print job identifier is already in use"};
    }
    if (jobs_.size() >= maximum_jobs_) {
      return {.ok = false, .message = "Too many active print jobs"};
    }
    const auto printers = provider_();
    const auto printer = std::ranges::find_if(printers.printers, [&job](const auto &item) {
      return item.id == job.printer_id;
    });
    if (printer == printers.printers.end() || !printer->accepting_jobs) {
      return {.ok = false, .message = "Printer is unavailable"};
    }
    std::error_code ec;
    std::filesystem::create_directories(temporary_root_, ec);
    if (ec) {
      return {.ok = false, .message = "Cannot create printer bridge temporary directory"};
    }
    std::filesystem::permissions(temporary_root_, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace, ec);
    if (ec) {
      return {.ok = false, .message = "Cannot secure printer bridge temporary directory"};
    }
    const auto temporary_file = temporary_root_ / (job.id + ".pdf");
    const auto existing_file = std::filesystem::symlink_status(temporary_file, ec);
    if (ec && ec != std::errc::no_such_file_or_directory) {
      return {.ok = false, .message = "Cannot inspect print job temporary file"};
    }
    if (!ec && existing_file.type() != std::filesystem::file_type::not_found) {
      return {.ok = false, .message = "Print job temporary file already exists"};
    }
    ec.clear();
    std::ofstream file {temporary_file, std::ios::binary | std::ios::trunc};
    if (!file) {
      return {.ok = false, .message = "Cannot create print job temporary file"};
    }
    file.close();
    active_job_t active {
      .status = {.job = job, .state = job_state_e::receiving, .received_size = 0, .message = "Ready for print data"},
      .client_identity = std::string {client_identity},
      .temporary_file = temporary_file,
      .expires_at = now + job_timeout_,
    };
    auto [iterator, inserted] = jobs_.emplace(job.id, std::move(active));
    if (!inserted) {
      std::filesystem::remove(temporary_file, ec);
      return {.ok = false, .message = "Print job identifier is already in use"};
    }
    return {.ok = true, .message = "Print job accepted", .status = iterator->second.status};
  }

  operation_result_t host_service_t::append(std::string_view client_identity, std::string_view job_id, std::uint64_t offset, std::string_view data, bool last) {
    std::unique_lock lock {mutex_};
    purge_expired_locked(std::chrono::steady_clock::now());
    active_job_t *job = nullptr;
    auto result = lookup_locked(client_identity, job_id, job);
    if (!result.ok) {
      return result;
    }
    if (job->status.state != job_state_e::receiving || offset != job->status.received_size || !is_valid_chunk(job->status.job, offset, data.size(), last)) {
      return {.ok = false, .message = "Invalid or out-of-order print data chunk", .status = job->status};
    }
    std::ofstream file {job->temporary_file, std::ios::binary | std::ios::app};
    if (!file) {
      job->status.state = job_state_e::failed;
      job->status.message = "Cannot open print job temporary file";
      return {.ok = false, .message = job->status.message, .status = job->status};
    }
    file.write(data.data(), static_cast<std::streamsize>(data.size()));
    file.close();
    if (!file) {
      job->status.state = job_state_e::failed;
      job->status.message = "Cannot write print job temporary file";
      return {.ok = false, .message = job->status.message, .status = job->status};
    }
    job->status.received_size += data.size();
    job->expires_at = std::chrono::steady_clock::now() + job_timeout_;
    if (!last) {
      return {.ok = true, .message = "Print data chunk accepted", .status = job->status};
    }

    job->status.state = job_state_e::printing;
    job->status.message = "Submitting to local print system";
    const auto job_id_copy = job->status.job.id;
    const auto printer_id = job->status.job.printer_id;
    const auto temporary_file = job->temporary_file;
    const auto printers = provider_();
    const auto printer = std::ranges::find_if(printers.printers, [&printer_id](const auto &item) {
      return item.id == printer_id;
    });
    if (printer == printers.printers.end()) {
      job->status.state = job_state_e::failed;
      job->status.message = "Printer disappeared before submission";
      return {.ok = false, .message = job->status.message, .status = job->status};
    }
    const auto submitter = submitter_;
    const auto job_metadata = job->status.job;
    lock.unlock();
    const auto submit_error = submitter(*printer, job_metadata, temporary_file);
    lock.lock();
    auto found = jobs_.find(job_id_copy);
    if (found == jobs_.end()) {
      return {.ok = false, .message = "Print job disappeared during submission"};
    }
    if (submit_error) {
      found->second.status.state = job_state_e::failed;
      found->second.status.message = *submit_error;
      return {.ok = false, .message = *submit_error, .status = found->second.status};
    }
    found->second.status.state = job_state_e::completed;
    found->second.status.message = "Print job submitted";
    std::error_code ec;
    std::filesystem::remove(found->second.temporary_file, ec);
    return {.ok = true, .message = "Print job submitted", .status = found->second.status};
  }

  operation_result_t host_service_t::status(std::string_view client_identity, std::string_view job_id) {
    std::lock_guard lock {mutex_};
    purge_expired_locked(std::chrono::steady_clock::now());
    active_job_t *job = nullptr;
    return lookup_locked(client_identity, job_id, job);
  }

  operation_result_t host_service_t::cancel(std::string_view client_identity, std::string_view job_id) {
    std::lock_guard lock {mutex_};
    purge_expired_locked(std::chrono::steady_clock::now());
    active_job_t *job = nullptr;
    auto result = lookup_locked(client_identity, job_id, job);
    if (!result.ok) {
      return result;
    }
    if (job->status.state == job_state_e::printing || job->status.state == job_state_e::completed) {
      return {.ok = false, .message = "Print job can no longer be cancelled", .status = job->status};
    }
    job->status.state = job_state_e::cancelled;
    job->status.message = "Print job cancelled";
    std::error_code ec;
    std::filesystem::remove(job->temporary_file, ec);
    return {.ok = true, .message = "Print job cancelled", .status = job->status};
  }

  host_service_t &host_service() {
    static host_service_t service;
    return service;
  }

}  // namespace printer_bridge

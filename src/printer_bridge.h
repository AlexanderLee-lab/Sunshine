/**
 * @file src/printer_bridge.h
 * @brief Versioned protocol model for the host-side IPP printer bridge.
 */
#pragma once

// standard includes
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

// lib includes
#include <nlohmann/json.hpp>

namespace printer_bridge {

  /**
   * @brief Current printer bridge protocol version.
   */
  constexpr std::uint32_t PROTOCOL_VERSION = 1;

  /**
   * @brief Maximum number of printers advertised by one host.
   */
  constexpr std::size_t MAX_PRINTERS = 64;

  /**
   * @brief Maximum PDF job size accepted by the first bridge implementation.
   */
  constexpr std::uint64_t MAX_JOB_SIZE = 64 * 1024 * 1024;

  /**
   * @brief Maximum size of a single print-data chunk.
   */
  constexpr std::size_t MAX_CHUNK_SIZE = 4 * 1024 * 1024;

  /**
   * @brief Custom encrypted control packet types reserved for printer bridge messages.
   */
  constexpr std::uint16_t CONTROL_PRINTER_REQUEST = 0x5505;
  constexpr std::uint16_t CONTROL_PRINTER_DATA = 0x5506;
  constexpr std::uint16_t CONTROL_PRINTER_RESPONSE = 0x5507;

  constexpr std::string_view DATA_FRAME_MAGIC = "SPB1";

  /**
   * @brief Transport used between a paired control client and the host.
   */
  enum class transport_e {
    ipp,  ///< The host submits a job through its local CUPS/IPP print system.
  };

  /**
   * @brief State reported by the local print system.
   */
  enum class state_e {
    idle,  ///< The queue is enabled and has no active job.
    printing,  ///< The queue has an active job.
    stopped,  ///< The queue is disabled or stopped.
    unknown,  ///< The local print system did not provide a recognized state.
  };

  /**
   * @brief One local printer queue exposed to a paired control client.
   */
  struct printer_t {
    std::string id;  ///< Stable opaque identifier derived from the local queue identity.
    std::string name;  ///< Display name of the local CUPS queue.
    transport_e transport = transport_e::ipp;  ///< Host-side transport for submitted jobs.
    state_e state = state_e::unknown;  ///< Current queue state.
    bool accepting_jobs = false;  ///< Whether the queue currently accepts new jobs.
    std::vector<std::string> formats;  ///< MIME types accepted by the bridge.

    bool operator==(const printer_t &) const = default;
  };

  /**
   * @brief Printer list message sent from the host to a control client.
   */
  struct printer_list_t {
    std::uint32_t version = PROTOCOL_VERSION;  ///< Protocol version.
    transport_e transport = transport_e::ipp;  ///< Transport supported by this message.
    std::vector<printer_t> printers;  ///< Advertised local queues.

    bool operator==(const printer_list_t &) const = default;
  };

  /**
   * @brief Metadata for one PDF print job.
   */
  struct job_t {
    std::uint32_t version = PROTOCOL_VERSION;  ///< Protocol version.
    std::string id;  ///< Opaque job identifier chosen by the control client.
    std::string printer_id;  ///< Printer identifier from a printer list message.
    std::string document_name;  ///< User-visible document title.
    std::string format = "application/pdf";  ///< MIME type of the submitted document.
    std::uint64_t total_size = 0;  ///< Total PDF size in bytes.

    bool operator==(const job_t &) const = default;
  };

  enum class job_state_e {
    receiving,
    printing,
    completed,
    failed,
    cancelled,
    expired,
  };

  struct job_status_t {
    job_t job;
    job_state_e state = job_state_e::receiving;
    std::uint64_t received_size = 0;
    std::string message;

    bool operator==(const job_status_t &) const = default;
  };

  struct operation_result_t {
    bool ok = false;
    std::string message;
    std::optional<job_status_t> status;
  };

  struct data_frame_t {
    std::string job_id;
    std::uint64_t offset = 0;
    bool last = false;
    std::string data;

    bool operator==(const data_frame_t &) const = default;
  };

  using printer_provider_t = std::function<printer_list_t()>;
  using job_submitter_t = std::function<std::optional<std::string>(const printer_t &, const job_t &, const std::filesystem::path &)>;

  /**
   * @brief Validate and decode one binary data frame sent over the encrypted control channel.
   */
  std::optional<data_frame_t> data_frame_from_bytes(std::string_view bytes);

  /**
   * @brief Encode one binary data frame for the encrypted control channel.
   */
  std::optional<std::string> data_frame_to_bytes(const data_frame_t &frame);

  nlohmann::json to_json(const job_status_t &status);

  /**
   * @brief Host-side bounded print-job service shared by control and HTTPS transports.
   */
  class host_service_t {
  public:
    explicit host_service_t(
      printer_provider_t provider = {},
      job_submitter_t submitter = {},
      std::filesystem::path temporary_root = {},
      std::chrono::seconds job_timeout = std::chrono::minutes {5},
      std::size_t maximum_jobs = 8
    );

    printer_list_t list();
    operation_result_t begin(std::string_view client_identity, const job_t &job);
    operation_result_t append(std::string_view client_identity, std::string_view job_id, std::uint64_t offset, std::string_view data, bool last);
    operation_result_t status(std::string_view client_identity, std::string_view job_id);
    operation_result_t cancel(std::string_view client_identity, std::string_view job_id);

  private:
    struct active_job_t {
      job_status_t status;
      std::string client_identity;
      std::filesystem::path temporary_file;
      std::chrono::steady_clock::time_point expires_at;
    };

    void purge_expired_locked(std::chrono::steady_clock::time_point now);
    operation_result_t lookup_locked(std::string_view client_identity, std::string_view job_id, active_job_t *&job);

    printer_provider_t provider_;
    job_submitter_t submitter_;
    std::filesystem::path temporary_root_;
    std::chrono::seconds job_timeout_;
    std::size_t maximum_jobs_;
    std::mutex mutex_;
    std::unordered_map<std::string, active_job_t> jobs_;
  };

  /**
   * @brief Process-wide service used by Sunshine control and HTTPS handlers.
   */
  host_service_t &host_service();

  /**
   * @brief Check whether a protocol identifier contains only safe token characters.
   *
   * @param value Identifier to validate.
   * @param maximum Maximum accepted length.
   * @return True when the value is a non-empty ASCII token.
   */
  bool is_safe_token(std::string_view value, std::size_t maximum = 128);

  /**
   * @brief Make a stable opaque identifier for a local queue.
   *
   * @param queue_name Local CUPS queue name.
   * @param device_uri Local device identity used to disambiguate queues.
   * @return Stable identifier suitable for the protocol.
   */
  std::string make_printer_id(std::string_view queue_name, std::string_view device_uri);

  /**
   * @brief Serialize a printer list message.
   *
   * @param list Printer list to serialize.
   * @return JSON message for the control channel.
   */
  nlohmann::json to_json(const printer_list_t &list);

  /**
   * @brief Parse and validate a printer list message.
   *
   * @param value JSON message received from a host or control client.
   * @return Validated printer list, or no value when malformed.
   */
  std::optional<printer_list_t> printer_list_from_json(const nlohmann::json &value);

  /**
   * @brief Serialize a print job request.
   *
   * @param job Job metadata to serialize.
   * @return JSON message for the control channel.
   */
  nlohmann::json to_json(const job_t &job);

  /**
   * @brief Parse and validate a print job request.
   *
   * @param value JSON message received from a control client.
   * @return Validated job, or no value when malformed.
   */
  std::optional<job_t> job_from_json(const nlohmann::json &value);

  /**
   * @brief Validate one range of print data for a job.
   *
   * @param job Job whose total size bounds the range.
   * @param offset Byte offset of the range.
   * @param length Number of bytes in the range.
   * @param last Whether this range is declared as the final range.
   * @return True when the range is non-empty, bounded and consistently marked.
   */
  bool is_valid_chunk(const job_t &job, std::uint64_t offset, std::size_t length, bool last);

}  // namespace printer_bridge

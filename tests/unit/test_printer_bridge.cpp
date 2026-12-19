/**
 * @file tests/unit/test_printer_bridge.cpp
 * @brief Tests for the IPP printer bridge protocol model.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <chrono>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

// local includes
#include <src/printer_bridge.h>

namespace {
  printer_bridge::printer_list_t sample_printers() {
    return {
      .version = printer_bridge::PROTOCOL_VERSION,
      .transport = printer_bridge::transport_e::ipp,
      .printers = {{
        .id = printer_bridge::make_printer_id("Office", "usb://Example/Printer"),
        .name = "Office",
        .transport = printer_bridge::transport_e::ipp,
        .state = printer_bridge::state_e::idle,
        .accepting_jobs = true,
        .formats = {"application/pdf"},
      }},
    };
  }

  printer_bridge::job_t sample_job() {
    return {
      .version = printer_bridge::PROTOCOL_VERSION,
      .id = "job-01",
      .printer_id = sample_printers().printers.front().id,
      .document_name = "report.pdf",
      .format = "application/pdf",
      .total_size = 10,
    };
  }
}  // namespace

TEST(PrinterBridge, MakesStableOpaquePrinterId) {
  const auto id = printer_bridge::make_printer_id("Office", "usb://Example/Printer");
  EXPECT_EQ(id, printer_bridge::make_printer_id("Office", "usb://Example/Printer"));
  EXPECT_NE(id, printer_bridge::make_printer_id("Office", "ipp://printer.local/ipp"));
  EXPECT_TRUE(printer_bridge::is_safe_token(id));
}

TEST(PrinterBridge, SerializesAndParsesPrinterList) {
  const auto list = sample_printers();
  const auto parsed = printer_bridge::printer_list_from_json(printer_bridge::to_json(list));

  ASSERT_TRUE(parsed.has_value());
  ASSERT_EQ(parsed->printers.size(), 1);
  EXPECT_EQ(parsed->printers.front(), list.printers.front());
}

TEST(PrinterBridge, RejectsDuplicateOrUnknownPrinterFields) {
  auto json = printer_bridge::to_json(sample_printers());
  json["printers"].push_back(json["printers"].front());
  EXPECT_FALSE(printer_bridge::printer_list_from_json(json).has_value());

  json = printer_bridge::to_json(sample_printers());
  json["printers"][0]["formats"] = {"application/postscript"};
  EXPECT_FALSE(printer_bridge::printer_list_from_json(json).has_value());
}

TEST(PrinterBridge, SerializesAndValidatesPdfJob) {
  const auto job = sample_job();
  const auto parsed = printer_bridge::job_from_json(printer_bridge::to_json(job));

  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(*parsed, job);
  EXPECT_TRUE(printer_bridge::is_valid_chunk(job, 0, 4, false));
  EXPECT_TRUE(printer_bridge::is_valid_chunk(job, 4, 6, true));
  EXPECT_FALSE(printer_bridge::is_valid_chunk(job, 0, 0, false));
  EXPECT_FALSE(printer_bridge::is_valid_chunk(job, 0, 11, true));
}

TEST(PrinterBridge, RejectsOversizedOrUnsafeJob) {
  auto json = printer_bridge::to_json(sample_job());
  json["total_size"] = printer_bridge::MAX_JOB_SIZE + 1;
  EXPECT_FALSE(printer_bridge::job_from_json(json).has_value());

  json = printer_bridge::to_json(sample_job());
  json["document_name"] = "../report.pdf";
  EXPECT_FALSE(printer_bridge::job_from_json(json).has_value());
  json = printer_bridge::to_json(sample_job());
  json["id"] = "job id";
  EXPECT_FALSE(printer_bridge::job_from_json(json).has_value());
}

TEST(PrinterBridge, EncodesAndDecodesDataFrame) {
  const printer_bridge::data_frame_t frame {
    .job_id = "job-01",
    .offset = 42,
    .last = true,
    .data = "pdf-bytes",
  };
  const auto encoded = printer_bridge::data_frame_to_bytes(frame);
  ASSERT_TRUE(encoded.has_value());
  const auto decoded = printer_bridge::data_frame_from_bytes(*encoded);
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(*decoded, frame);

  auto malformed = *encoded;
  malformed[14] = 2;
  EXPECT_FALSE(printer_bridge::data_frame_from_bytes(malformed).has_value());
}

TEST(PrinterBridge, AcceptsOrderedChunksAndSubmitsOnce) {
  const auto temporary_root = std::filesystem::temp_directory_path() / "sunshine-printer-bridge-test-submit";
  std::filesystem::remove_all(temporary_root);
  bool submitted = false;
  printer_bridge::host_service_t service {
    [] {
      return sample_printers();
    },
    [&submitted](const auto &, const auto &job, const auto &path) -> std::optional<std::string> {
      std::ifstream input {path, std::ios::binary};
      const std::string bytes {(std::istreambuf_iterator<char> {input}), std::istreambuf_iterator<char> {}};
      submitted = bytes == "1234567890" && job.id == "job-01";
      return submitted ? std::nullopt : std::optional<std::string> {"unexpected print payload"};
    },
    temporary_root,
  };

  ASSERT_TRUE(service.begin("paired-client", sample_job()).ok);
  EXPECT_FALSE(service.append("paired-client", "job-01", 4, "5678", false).ok);
  EXPECT_TRUE(service.append("paired-client", "job-01", 0, "1234", false).ok);
  const auto finish = service.append("paired-client", "job-01", 4, "567890", true);
  EXPECT_TRUE(finish.ok);
  ASSERT_TRUE(finish.status.has_value());
  EXPECT_EQ(finish.status->state, printer_bridge::job_state_e::completed);
  EXPECT_TRUE(submitted);
  EXPECT_FALSE(service.cancel("paired-client", "job-01").ok);
  std::filesystem::remove_all(temporary_root);
}

TEST(PrinterBridge, BindsJobsToClientAndExpiresIncompleteJobs) {
  const auto temporary_root = std::filesystem::temp_directory_path() / "sunshine-printer-bridge-test-timeout";
  std::filesystem::remove_all(temporary_root);
  printer_bridge::host_service_t service {
    [] {
      return sample_printers();
    },
    [](const auto &, const auto &, const auto &) -> std::optional<std::string> {
      return std::nullopt;
    },
    temporary_root,
    std::chrono::seconds {1},
  };

  ASSERT_TRUE(service.begin("paired-client", sample_job()).ok);
  EXPECT_FALSE(service.status("another-client", "job-01").ok);
  std::this_thread::sleep_for(std::chrono::milliseconds {1100});
  const auto expired = service.status("paired-client", "job-01");
  ASSERT_TRUE(expired.ok);
  ASSERT_TRUE(expired.status.has_value());
  EXPECT_EQ(expired.status->state, printer_bridge::job_state_e::expired);
  EXPECT_FALSE(service.append("paired-client", "job-01", 0, "1234", false).ok);
  std::filesystem::remove_all(temporary_root);
}

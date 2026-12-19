/**
 * @file tests/unit/test_file_transfer.cpp
 * @brief Tests for the file clipboard offer model.
 */

// test includes
#include "../tests_common.h"

// standard includes
#include <chrono>
#include <filesystem>
#include <fstream>

// local includes
#include <src/file_transfer.h>

namespace {
  using namespace std::literals;

  file_transfer::offer_t sample_offer(const std::filesystem::path &path, std::chrono::system_clock::time_point now) {
    return {
      .version = file_transfer::PROTOCOL_VERSION,
      .id = std::string(64, 'a'),
      .source = file_transfer::source_e::clipboard,
      .total_size = 11,
      .expires_at = now + 1h,
      .files = {{path.filename().generic_string(), 11, false, 1700000000}},
    };
  }
}  // namespace

TEST(FileTransfer, ValidatesRelativePaths) {
  EXPECT_TRUE(file_transfer::is_safe_relative_path("folder/file.txt"));
  EXPECT_FALSE(file_transfer::is_safe_relative_path("../file.txt"));
  EXPECT_FALSE(file_transfer::is_safe_relative_path("/tmp/file.txt"));
  EXPECT_FALSE(file_transfer::is_safe_relative_path("folder\\file.txt"));
  EXPECT_FALSE(file_transfer::is_safe_relative_path(""));
}

TEST(FileTransfer, SerializesAndParsesOffer) {
  const auto now = std::chrono::system_clock::now();
  const auto offer = sample_offer("hello.txt", now);
  const auto json = file_transfer::to_json(offer);
  const auto parsed = file_transfer::from_json(json);

  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(parsed->version, file_transfer::PROTOCOL_VERSION);
  EXPECT_EQ(parsed->id, offer.id);
  EXPECT_EQ(parsed->total_size, offer.total_size);
  ASSERT_EQ(parsed->files.size(), 1);
  EXPECT_EQ(parsed->files.front().path, "hello.txt");
}

TEST(FileTransfer, GeneratesOfferIdsAcceptedByTheWireProtocol) {
  auto offer = sample_offer("hello.txt", std::chrono::system_clock::now());
  offer.id = file_transfer::generate_offer_id();

  EXPECT_EQ(offer.id.size(), 64);
  EXPECT_EQ(offer.id.find_first_not_of("0123456789abcdef"), std::string::npos);
  EXPECT_TRUE(file_transfer::from_json(file_transfer::to_json(offer)).has_value());
}

TEST(FileTransfer, RejectsMismatchedTotalSize) {
  const auto now = std::chrono::system_clock::now();
  auto json = file_transfer::to_json(sample_offer("hello.txt", now));
  json["total_size"] = 10;
  EXPECT_FALSE(file_transfer::from_json(json).has_value());
}

TEST(FileTransfer, StoresAndReadsBoundedRanges) {
  const auto temp_dir = std::filesystem::temp_directory_path() / "sunshine-file-transfer-test";
  std::filesystem::create_directories(temp_dir);
  const auto file = temp_dir / "hello.txt";
  {
    std::ofstream output(file, std::ios::binary);
    output << "hello world";
  }

  const auto now = std::chrono::system_clock::now();
  auto offer = sample_offer(file, now);
  auto registered = file_transfer::register_offer(offer, {file});
  ASSERT_TRUE(registered.has_value());

  file_transfer::host_store_t store;
  ASSERT_TRUE(store.add(std::move(*registered), now));
  const auto bytes = store.read_range(offer.id, 0, 6, 5, now);
  ASSERT_TRUE(bytes.has_value());
  EXPECT_EQ(std::string(bytes->begin(), bytes->end()), "world");
  const auto source = store.source_path(offer.id, 0, 11);
  ASSERT_TRUE(source.has_value());
  EXPECT_EQ(*source, file);
  EXPECT_FALSE(store.source_path(offer.id, 0, 10).has_value());
  EXPECT_FALSE(store.read_range(offer.id, 0, 0, file_transfer::MAX_CHUNK_SIZE + 1, now).has_value());

  std::error_code error;
  std::filesystem::remove_all(temp_dir, error);
}

TEST(FileTransfer, RejectsExpiredOffers) {
  const auto now = std::chrono::system_clock::now();
  auto offer = sample_offer("hello.txt", now - 2h);
  auto registered = file_transfer::register_offer(offer, {"hello.txt"});
  ASSERT_TRUE(registered.has_value());

  file_transfer::host_store_t store;
  EXPECT_FALSE(store.add(std::move(*registered), now));
  EXPECT_EQ(store.size(), 0);
}

TEST(FileTransfer, ClearRemoteTransfersCleansTempRootAndHandlesUnknownTicket) {
  const auto temp_root = std::filesystem::temp_directory_path() / "sunshine-file-transfer" / "stale-offer";
  std::filesystem::create_directories(temp_root);
  ASSERT_TRUE(std::filesystem::exists(temp_root));

  EXPECT_FALSE(file_transfer::complete_remote_chunk("0123456789abcdef0123456789abcdef", "cert", "data", {}));
  file_transfer::clear_remote_transfers();
  EXPECT_FALSE(std::filesystem::exists(temp_root));
}

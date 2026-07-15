#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace ucu {

constexpr std::size_t kHeaderSize = 36;
constexpr std::size_t kDatagramSize = 1200;
constexpr std::size_t kMaxMessage = 16 * 1024 * 1024;
constexpr std::uint8_t kRequest = 1;
constexpr std::uint8_t kResponse = 2;

using RequestId = std::array<std::uint8_t, 16>;

struct Packet {
  std::uint8_t kind{};
  RequestId request_id{};
  std::uint16_t sequence{};
  std::uint16_t fragment_count{};
  std::vector<std::uint8_t> payload;
};

class ProtocolError : public std::runtime_error {
 public:
  using std::runtime_error::runtime_error;
};

std::uint32_t crc32(std::span<const std::uint8_t> data);
Packet parse_packet(std::span<const std::uint8_t> data);
std::vector<std::vector<std::uint8_t>> fragment(
    std::uint8_t kind, const RequestId& request_id,
    std::span<const std::uint8_t> payload,
    std::size_t datagram_size = kDatagramSize);
std::string id_key(const RequestId& id);

class Writer {
 public:
  void u8(std::uint8_t value);
  void u16(std::uint16_t value);
  void u32(std::uint32_t value);
  void u64(std::uint64_t value);
  void i32(std::int32_t value);
  void raw(std::span<const std::uint8_t> value);
  void text16(const std::string& value);
  const std::vector<std::uint8_t>& data() const { return data_; }

 private:
  std::vector<std::uint8_t> data_;
};

class Reader {
 public:
  explicit Reader(std::span<const std::uint8_t> data) : data_(data) {}
  std::uint8_t u8();
  std::uint16_t u16();
  std::uint32_t u32();
  std::uint64_t u64();
  std::int32_t i32();
  std::span<const std::uint8_t> raw(std::size_t size);
  std::string text16();
  std::string text32();
  bool empty() const { return offset_ == data_.size(); }

 private:
  std::span<const std::uint8_t> data_;
  std::size_t offset_{};
};

}  // namespace ucu

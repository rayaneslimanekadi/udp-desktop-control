#include "protocol.hpp"

#include <algorithm>
#include <limits>

namespace ucu {
namespace {

std::uint16_t read16(const std::uint8_t* p) {
  return static_cast<std::uint16_t>((p[0] << 8) | p[1]);
}

std::uint32_t read32(const std::uint8_t* p) {
  return (static_cast<std::uint32_t>(p[0]) << 24) |
         (static_cast<std::uint32_t>(p[1]) << 16) |
         (static_cast<std::uint32_t>(p[2]) << 8) | p[3];
}

void append16(std::vector<std::uint8_t>& out, std::uint16_t value) {
  out.push_back(static_cast<std::uint8_t>(value >> 8));
  out.push_back(static_cast<std::uint8_t>(value));
}

void append32(std::vector<std::uint8_t>& out, std::uint32_t value) {
  out.push_back(static_cast<std::uint8_t>(value >> 24));
  out.push_back(static_cast<std::uint8_t>(value >> 16));
  out.push_back(static_cast<std::uint8_t>(value >> 8));
  out.push_back(static_cast<std::uint8_t>(value));
}

}  // namespace

std::uint32_t crc32(std::span<const std::uint8_t> data) {
  std::uint32_t crc = 0xFFFFFFFFu;
  for (const auto byte : data) {
    crc ^= byte;
    for (int bit = 0; bit < 8; ++bit) {
      crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
    }
  }
  return ~crc;
}

Packet parse_packet(std::span<const std::uint8_t> data) {
  if (data.size() < kHeaderSize) throw ProtocolError("truncated header");
  if (data[0] != 'U' || data[1] != 'C' || data[2] != 'U' || data[3] != '1' ||
      data[4] != 1 || read16(data.data() + 6) != kHeaderSize) {
    throw ProtocolError("unsupported packet header");
  }
  Packet packet;
  packet.kind = data[5];
  std::copy_n(data.begin() + 8, 16, packet.request_id.begin());
  packet.sequence = read16(data.data() + 24);
  packet.fragment_count = read16(data.data() + 26);
  const auto length = read32(data.data() + 28);
  const auto checksum = read32(data.data() + 32);
  if ((packet.kind != kRequest && packet.kind != kResponse) ||
      packet.fragment_count == 0 || packet.sequence >= packet.fragment_count ||
      packet.fragment_count > 16384 || length != data.size() - kHeaderSize) {
    throw ProtocolError("invalid fragment metadata");
  }
  packet.payload.assign(data.begin() + kHeaderSize, data.end());
  if (crc32(packet.payload) != checksum) throw ProtocolError("checksum mismatch");
  return packet;
}

std::vector<std::vector<std::uint8_t>> fragment(
    std::uint8_t kind, const RequestId& request_id,
    std::span<const std::uint8_t> payload, std::size_t datagram_size) {
  if (kind != kRequest && kind != kResponse) throw ProtocolError("invalid packet kind");
  if (payload.size() > kMaxMessage) throw ProtocolError("message exceeds 16 MiB");
  if (datagram_size <= kHeaderSize) throw ProtocolError("datagram size is too small");
  const auto chunk_size = datagram_size - kHeaderSize;
  const auto count_size = std::max<std::size_t>(1, (payload.size() + chunk_size - 1) / chunk_size);
  if (count_size > 16384 || count_size > std::numeric_limits<std::uint16_t>::max()) {
    throw ProtocolError("too many fragments");
  }
  const auto count = static_cast<std::uint16_t>(count_size);
  std::vector<std::vector<std::uint8_t>> result;
  result.reserve(count);
  for (std::uint16_t sequence = 0; sequence < count; ++sequence) {
    const auto start = static_cast<std::size_t>(sequence) * chunk_size;
    const auto length = std::min(chunk_size, payload.size() - std::min(start, payload.size()));
    const auto piece = payload.subspan(std::min(start, payload.size()), length);
    std::vector<std::uint8_t> out;
    out.reserve(kHeaderSize + length);
    out.insert(out.end(), {'U', 'C', 'U', '1', 1, kind});
    append16(out, static_cast<std::uint16_t>(kHeaderSize));
    out.insert(out.end(), request_id.begin(), request_id.end());
    append16(out, sequence);
    append16(out, count);
    append32(out, static_cast<std::uint32_t>(length));
    append32(out, crc32(piece));
    out.insert(out.end(), piece.begin(), piece.end());
    result.push_back(std::move(out));
  }
  return result;
}

std::string id_key(const RequestId& id) {
  return std::string(reinterpret_cast<const char*>(id.data()), id.size());
}

void Writer::u8(std::uint8_t value) { data_.push_back(value); }
void Writer::u16(std::uint16_t value) { append16(data_, value); }
void Writer::u32(std::uint32_t value) { append32(data_, value); }
void Writer::u64(std::uint64_t value) {
  u32(static_cast<std::uint32_t>(value >> 32));
  u32(static_cast<std::uint32_t>(value));
}
void Writer::i32(std::int32_t value) { u32(static_cast<std::uint32_t>(value)); }
void Writer::raw(std::span<const std::uint8_t> value) { data_.insert(data_.end(), value.begin(), value.end()); }
void Writer::text16(const std::string& value) {
  if (value.size() > 65535) throw ProtocolError("string is too long");
  u16(static_cast<std::uint16_t>(value.size()));
  data_.insert(data_.end(), value.begin(), value.end());
}

std::span<const std::uint8_t> Reader::raw(std::size_t size) {
  if (size > data_.size() - std::min(offset_, data_.size())) throw ProtocolError("truncated message");
  auto value = data_.subspan(offset_, size);
  offset_ += size;
  return value;
}
std::uint8_t Reader::u8() { return raw(1)[0]; }
std::uint16_t Reader::u16() { const auto p = raw(2); return read16(p.data()); }
std::uint32_t Reader::u32() { const auto p = raw(4); return read32(p.data()); }
std::uint64_t Reader::u64() { return (static_cast<std::uint64_t>(u32()) << 32) | u32(); }
std::int32_t Reader::i32() { return static_cast<std::int32_t>(u32()); }
std::string Reader::text16() { const auto p = raw(u16()); return {reinterpret_cast<const char*>(p.data()), p.size()}; }
std::string Reader::text32() { const auto p = raw(u32()); return {reinterpret_cast<const char*>(p.data()), p.size()}; }

}  // namespace ucu

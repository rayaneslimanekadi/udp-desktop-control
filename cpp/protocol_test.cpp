#include "protocol.hpp"

#include <algorithm>
#include <cassert>
#include <iostream>

int main() {
  ucu::RequestId id{};
  for (std::size_t i = 0; i < id.size(); ++i) id[i] = static_cast<std::uint8_t>(i);
  std::vector<std::uint8_t> input(10000);
  for (std::size_t i = 0; i < input.size(); ++i) input[i] = static_cast<std::uint8_t>(i * 17);
  const auto datagrams = ucu::fragment(ucu::kResponse, id, input);
  assert(datagrams.size() > 1);
  std::vector<std::vector<std::uint8_t>> pieces(datagrams.size());
  for (auto it = datagrams.rbegin(); it != datagrams.rend(); ++it) {
    const auto packet = ucu::parse_packet(*it);
    assert(packet.request_id == id);
    pieces[packet.sequence] = packet.payload;
  }
  std::vector<std::uint8_t> output;
  for (const auto& piece : pieces) output.insert(output.end(), piece.begin(), piece.end());
  assert(output == input);
  const std::vector<std::uint8_t> crc_sample{'1','2','3','4','5','6','7','8','9'};
  assert(ucu::crc32(crc_sample) == 0xCBF43926u);
  auto corrupt = datagrams.front();
  corrupt.back() ^= 1;
  bool rejected = false;
  try { (void)ucu::parse_packet(corrupt); } catch (const ucu::ProtocolError&) { rejected = true; }
  assert(rejected);

  ucu::Writer writer;
  writer.u8(7); writer.u16(500); writer.i32(-42); writer.text16("hello");
  ucu::Reader reader(writer.data());
  assert(reader.u8() == 7 && reader.u16() == 500 && reader.i32() == -42 && reader.text16() == "hello" && reader.empty());
  std::cout << "protocol tests passed\n";
}

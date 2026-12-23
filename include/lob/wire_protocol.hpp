#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "lob/types.hpp"

namespace lob {

// Fixed-size 48-byte binary wire message for zero-parse-overhead replay.
struct alignas(8) WireMessage {
  std::uint64_t seq_num   = 0;
  Timestamp     timestamp = 0;
  OrderId       order_id  = 0;
  Price         price     = 0;
  Qty           qty       = 0;
  std::uint8_t  action    = 0;  // ActionType
  std::uint8_t  side      = 0;  // Side
  std::uint8_t  type      = 0;  // OrderType
  std::uint8_t  flags     = 0;  // Bit 0: EOS sentinel; Bits 1-2: StpMode
  TraderId      trader_id = kNoTraderId;
};

static_assert(sizeof(WireMessage) == 48, "WireMessage size must remain fixed at 48 bytes");
static_assert(std::is_trivially_copyable_v<WireMessage>, "WireMessage must be trivially copyable");

inline constexpr std::uint8_t kFlagEndOfStream = 0x01;

struct TapeHeader {
  std::array<char, 8> magic     = {'L', 'O', 'B', 'T', 'A', 'P', 'E', '1'};
  std::uint32_t       version   = 1;
  std::uint32_t       reserved  = 0;
  Price               min_price = 0;
  Price               max_price = 65535;
  std::uint64_t       num_msgs  = 0;
};

static_assert(sizeof(TapeHeader) == 40, "TapeHeader must be 40 bytes");

[[nodiscard]] inline WireMessage encode_wire(const OrderRequest& req, SeqNum seq) noexcept {
  WireMessage m{};
  m.seq_num = seq;
  m.timestamp = req.timestamp;
  m.order_id = req.order_id;
  m.price = req.price;
  m.qty = req.qty;
  m.action = static_cast<std::uint8_t>(req.action);
  m.side = static_cast<std::uint8_t>(req.side);
  m.type = static_cast<std::uint8_t>(req.type);
  m.flags = static_cast<std::uint8_t>((static_cast<std::uint8_t>(req.stp_mode) & 0x03U) << 1U);
  m.trader_id = req.trader_id;
  return m;
}

[[nodiscard]] inline OrderRequest decode_wire(const WireMessage& m) noexcept {
  OrderRequest req{};
  req.timestamp = m.timestamp;
  req.order_id = m.order_id;
  req.price = m.price;
  req.qty = m.qty;
  req.action = static_cast<ActionType>(m.action);
  req.side = static_cast<Side>(m.side);
  req.type = static_cast<OrderType>(m.type);
  req.stp_mode = static_cast<StpMode>((m.flags >> 1U) & 0x03U);
  req.trader_id = m.trader_id;
  return req;
}

inline void write_tape(const std::string& path, Price min_price, Price max_price,
                       const std::vector<OrderRequest>& requests) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  if (!out) {
    throw std::runtime_error("Failed to open tape for writing: " + path);
  }
  TapeHeader hdr{};
  hdr.min_price = min_price;
  hdr.max_price = max_price;
  hdr.num_msgs = requests.size();
  out.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));

  std::vector<WireMessage> buf;
  buf.reserve(4096);
  for (std::size_t i = 0; i < requests.size(); ++i) {
    buf.push_back(encode_wire(requests[i], static_cast<SeqNum>(i + 1)));
    if (buf.size() == 4096) {
      out.write(reinterpret_cast<const char*>(buf.data()),
                static_cast<std::streamsize>(buf.size() * sizeof(WireMessage)));
      buf.clear();
    }
  }
  if (!buf.empty()) {
    out.write(reinterpret_cast<const char*>(buf.data()),
              static_cast<std::streamsize>(buf.size() * sizeof(WireMessage)));
  }
  if (!out.good()) {
    throw std::runtime_error("Error while writing tape: " + path);
  }
}

struct LoadedTape {
  TapeHeader               header;
  std::vector<WireMessage> messages;
};

[[nodiscard]] inline LoadedTape read_tape(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    throw std::runtime_error("Failed to open tape for reading: " + path);
  }
  LoadedTape tape{};
  in.read(reinterpret_cast<char*>(&tape.header), sizeof(TapeHeader));
  if (!in.good()) {
    throw std::runtime_error("Truncated tape header: " + path);
  }
  const std::array<char, 8> expected_magic = {'L', 'O', 'B', 'T', 'A', 'P', 'E', '1'};
  if (tape.header.magic != expected_magic || tape.header.version != 1) {
    throw std::runtime_error("Invalid tape magic/version: " + path);
  }
  tape.messages.resize(tape.header.num_msgs);
  if (tape.header.num_msgs > 0) {
    in.read(reinterpret_cast<char*>(tape.messages.data()),
            static_cast<std::streamsize>(tape.header.num_msgs * sizeof(WireMessage)));
    if (!in.good()) {
      throw std::runtime_error("Truncated tape payload: " + path);
    }
  }
  return tape;
}

}  // namespace lob

// Socket-free codec for fixed-size little-endian MarketEvent datagrams.
// Encoding trusts in-process events; decoding validates all external fields.
#pragma once

#include <cstddef>
#include <cstdint>

#include "limit_order_book.hpp"
#include "market_event.hpp"

// Non-zero tags keep an all-zero datagram invalid.
enum class WireMsgType : std::uint8_t { Data = 0x01, Eos = 0x02 };

// Wire layout, little-endian at fixed offsets (widest-first, mirroring the
// struct's declaration order):
//   [0]      type tag (Data)
//   [1,9)    seq        u64
//   [9,17)   order_id   u64
//   [17,25)  send_tick  u64
//   [25,29)  qty        u32 (two's-complement image of the int32)
//   [29,31)  price_idx  u16
//   [31]     op         u8
//   [32]     side       u8
inline constexpr std::size_t WIRE_DATA_SIZE = 33;
// EOS is a one-byte control datagram.
inline constexpr std::size_t WIRE_EOS_SIZE = 1;

enum class WireDecodeStatus : std::uint8_t { Data, Eos, Malformed };

struct WireDecodeResult {
    WireDecodeStatus status;
    MarketEvent      event;  // meaningful only when status == Data
};

namespace wire_detail {

// Byte-wise helpers keep the format independent of host endianness.
inline void store_le(std::uint8_t* p, std::uint64_t v, std::size_t nbytes) {
    for (std::size_t i = 0; i < nbytes; ++i)
        p[i] = static_cast<std::uint8_t>(v >> (8 * i));
}

inline std::uint64_t load_le(const std::uint8_t* p, std::size_t nbytes) {
    std::uint64_t v = 0;
    for (std::size_t i = 0; i < nbytes; ++i)
        v |= static_cast<std::uint64_t>(p[i]) << (8 * i);
    return v;
}

}  // namespace wire_detail

// Serialize one trusted in-process event.
inline std::size_t encode_event(const MarketEvent& ev,
                                std::uint8_t (&out)[WIRE_DATA_SIZE]) {
    using wire_detail::store_le;
    out[0] = static_cast<std::uint8_t>(WireMsgType::Data);
    store_le(out + 1, ev.seq, 8);
    store_le(out + 9, ev.order_id, 8);
    store_le(out + 17, ev.send_tick, 8);
    store_le(out + 25, static_cast<std::uint32_t>(ev.qty), 4);
    store_le(out + 29, ev.price_idx, 2);
    out[31] = static_cast<std::uint8_t>(ev.op);
    out[32] = static_cast<std::uint8_t>(ev.side);
    return WIRE_DATA_SIZE;
}

// Serialize the end-of-stream control datagram.
inline std::size_t encode_eos(std::uint8_t (&out)[WIRE_EOS_SIZE]) {
    out[0] = static_cast<std::uint8_t>(WireMsgType::Eos);
    return WIRE_EOS_SIZE;
}

// Exact-size decode; malformed tags, lengths, and fields are rejected.
// `len` must be the true datagram length. A UDP
// receiver reading into a buffer of exactly WIRE_DATA_SIZE bytes cannot
// satisfy this — the kernel silently truncates a longer datagram and reports
// the truncated length, so a forged oversized packet would decode as Data.
// The receiver must recv into a buffer strictly larger than
// WIRE_DATA_SIZE (or use MSG_TRUNC) for the oversize rejection to hold.
inline WireDecodeResult decode_datagram(const std::uint8_t* buf,
                                        std::size_t len) {
    using wire_detail::load_le;
    WireDecodeResult r{WireDecodeStatus::Malformed, MarketEvent{}};

    if (len == WIRE_EOS_SIZE &&
        buf[0] == static_cast<std::uint8_t>(WireMsgType::Eos)) {
        r.status = WireDecodeStatus::Eos;
        return r;
    }
    if (len != WIRE_DATA_SIZE ||
        buf[0] != static_cast<std::uint8_t>(WireMsgType::Data))
        return r;

    // Keep enum validation synchronized with the wire contract.
    static_assert(static_cast<std::uint8_t>(MarketOp::Cancel) == 1 &&
                      static_cast<std::uint8_t>(Side::Ask) == 1,
                  "wire enum validation bounds are stale — revise the wire "
                  "contract (type tag / layout) before widening the enums");
    const std::uint64_t qty_u     = load_le(buf + 25, 4);
    const std::uint64_t price_idx = load_le(buf + 29, 2);
    const std::uint8_t  op_b      = buf[31];
    const std::uint8_t  side_b    = buf[32];
    if (qty_u < 1 ||
        qty_u > static_cast<std::uint64_t>(LimitOrderBook::QTY_MAX))
        return r;
    if (price_idx >= static_cast<std::uint64_t>(LimitOrderBook::MAX_LEVELS))
        return r;
    if (op_b > static_cast<std::uint8_t>(MarketOp::Cancel)) return r;
    if (side_b > static_cast<std::uint8_t>(Side::Ask)) return r;

    r.event = MarketEvent{
        /*seq=*/load_le(buf + 1, 8),
        /*order_id=*/load_le(buf + 9, 8),
        /*send_tick=*/load_le(buf + 17, 8),
        /*qty=*/static_cast<std::int32_t>(qty_u),
        /*price_idx=*/static_cast<std::uint16_t>(price_idx),
        /*op=*/static_cast<MarketOp>(op_b),
        /*side=*/static_cast<Side>(side_b),
    };
    r.status = WireDecodeStatus::Data;
    return r;
}

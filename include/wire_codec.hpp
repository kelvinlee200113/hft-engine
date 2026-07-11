// hft-engine-mvp — wire codec (T39): MarketEvent <-> fixed-size datagram.
//
// The one new seam of the UDP-ingress milestone (T38 spec): a pure, socket-free
// encode/decode between MarketEvent and a little-endian datagram payload, plus
// the end-of-stream control datagram. The wire format is an explicit contract
// (field-wise serialization at fixed offsets), NOT a memcpy of struct layout —
// so it survives padding, endianness, and compiler differences by construction.
//
// Trust boundary: encode trusts its caller (the in-process simulator only
// produces valid events); decode treats the wire as HOSTILE. Every range the
// book asserts (price_idx, qty, the enum bytes) is validated against the
// book's own public constants, and a violation is an observable Malformed
// result — reject, never clamp, no assert on the reject path. This is what
// keeps untrusted bytes from ever reaching add_order's asserted preconditions.
#pragma once

#include <cstddef>
#include <cstdint>

#include "limit_order_book.hpp"  // MAX_LEVELS, QTY_MAX: the validation bounds
#include "market_event.hpp"

// Leading type tag of every datagram. Deliberately non-zero values: an
// all-zeros datagram (a classic corruption/misconfig artifact) can never
// decode as anything.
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
// EOS is the bare type tag. Its size differs from data on purpose: even a
// receiver that ignored the tag could not mistake one for the other.
inline constexpr std::size_t WIRE_EOS_SIZE = 1;

enum class WireDecodeStatus : std::uint8_t { Data, Eos, Malformed };

struct WireDecodeResult {
    WireDecodeStatus status;
    MarketEvent      event;  // meaningful only when status == Data
};

namespace wire_detail {

// Byte-wise LE store/load: portable regardless of host endianness. Once
// inlined with the constant nbytes below, GCC/Clang typically recognize the
// byte-assembly idiom and emit a single load/store on little-endian targets.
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

// Serialize one event into a data datagram. No validation here (see the trust
// boundary above). Returns the payload length to hand straight to sendto().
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

// Decode one received datagram. Exact-size only: a data datagram is exactly
// WIRE_DATA_SIZE bytes, EOS exactly WIRE_EOS_SIZE — anything else (truncated,
// oversized, empty, unknown tag, out-of-range field) is Malformed.
//
// PRECONDITION on the caller: `len` must be the TRUE datagram length. A UDP
// receiver reading into a buffer of exactly WIRE_DATA_SIZE bytes cannot
// satisfy this — the kernel silently truncates a longer datagram and reports
// the truncated length, so a forged oversized packet would decode as Data.
// The receiver (T41) must recv into a buffer strictly larger than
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

    // Validate BEFORE constructing the event: bounds are the book's public
    // constants, checked in the unsigned wire domain so a negative qty's huge
    // two's-complement image fails the same [1, QTY_MAX] test.
    //
    // The enum bounds below assume Cancel and Ask are the LAST enumerators
    // with these exact values; the assert makes growing either enum a
    // compile error here, forcing a deliberate wire-contract revision
    // instead of a silent encode/decode asymmetry.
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

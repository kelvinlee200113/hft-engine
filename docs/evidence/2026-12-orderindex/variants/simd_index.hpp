// EXPERIMENT (not production): 16-wide group probing, no tombstones.
// Each group has 16 one-byte tags compared at once, 16 entries, and a count of
// keys that probed past it. Erase clears one tag and walks the counts back, so
// entries never move. Same splitmix64 and slot count as OrderIndex.
#pragma once
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include "order_index.hpp"
#if defined(__aarch64__)
#include <arm_neon.h>
#else
#include <emmintrin.h>
#endif

template <std::size_t Capacity>
class SimdIndex {
    static constexpr std::size_t G = Capacity / 16, GMASK = G - 1;
    static_assert((G & GMASK) == 0 && G > 0);
    struct alignas(16) Tags { std::uint8_t b[16]; };
    struct Entry { OrderId id; OrderHandle handle; };

public:
    SimdIndex() : tags_(new Tags[G]()), over_(new std::uint16_t[G]()), e_(new Entry[Capacity]()) {}

    [[gnu::always_inline]] std::optional<OrderHandle> find(OrderId id) const {
        const std::size_t s = locate(id);
        if (s == Capacity) return std::nullopt;
        return e_[s].handle;
    }
    [[gnu::always_inline]] bool insert(OrderId id, OrderHandle h) {
        const std::uint64_t x = mix(id);
        if (locate_hashed(id, x) != Capacity) return false;
        std::size_t g = x & GMASK;
        for (std::size_t n = 0; n < G; ++n, g = (g + 1) & GMASK) {
            const std::uint64_t m = match(g, 0);
            if (m != 0) {
                const std::size_t s = g * 16 + first(m);
                tags_[g].b[s & 15] = tag(x);
                e_[s] = {id, h};
                ++count_;
                return true;
            }
            ++over_[g];
        }
        return false;  // unreachable below capacity
    }
    [[gnu::always_inline]] bool erase(OrderId id) { return take(id) != nullptr; }
    [[gnu::always_inline]] OrderHandle take(OrderId id) {
        const std::uint64_t x = mix(id);
        const std::size_t   s = locate_hashed(id, x);
        if (s == Capacity) return nullptr;
        tags_[s / 16].b[s & 15] = 0;
        for (std::size_t g = x & GMASK; g != s / 16; g = (g + 1) & GMASK) --over_[g];
        --count_;
        return e_[s].handle;
    }
    std::size_t active_count() const { return count_; }
    std::size_t max_probe_length() const { return 0; }
    std::size_t probe_length(OrderId) const { return 0; }
    template <class Fn> bool for_each_live(Fn&& fn) const {
        for (std::size_t i = 0; i < Capacity; ++i)
            if (tags_[i / 16].b[i & 15] != 0 && !fn(e_[i].id, e_[i].handle)) return false;
        return true;
    }

private:
    static constexpr std::uint64_t mix(std::uint64_t x) {
        x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9ULL;
        x = (x ^ (x >> 27)) * 0x94d049bb133111ebULL;
        return x ^ (x >> 31);
    }
    static constexpr std::uint8_t tag(std::uint64_t x) { return static_cast<std::uint8_t>(0x80U | (x >> 57)); }
#if defined(__aarch64__)
    std::uint64_t match(std::size_t g, std::uint8_t t) const {  // 4 bits per lane
        const uint8x16_t eq = vceqq_u8(vld1q_u8(tags_[g].b), vdupq_n_u8(t));
        return vget_lane_u64(vreinterpret_u64_u8(vshrn_n_u16(vreinterpretq_u16_u8(eq), 4)), 0) & 0x1111111111111111ULL;
    }
    static std::size_t first(std::uint64_t m) { return static_cast<std::size_t>(std::countr_zero(m)) >> 2; }
#else
    std::uint64_t match(std::size_t g, std::uint8_t t) const {
        const __m128i v = _mm_load_si128(reinterpret_cast<const __m128i*>(tags_[g].b));
        return static_cast<std::uint64_t>(static_cast<unsigned>(_mm_movemask_epi8(_mm_cmpeq_epi8(v, _mm_set1_epi8(static_cast<char>(t))))));
    }
    static std::size_t first(std::uint64_t m) { return static_cast<std::size_t>(std::countr_zero(m)); }
#endif
    std::size_t locate(OrderId id) const { return locate_hashed(id, mix(id)); }
    [[gnu::always_inline]] std::size_t locate_hashed(OrderId id, std::uint64_t x) const {
        std::size_t g = x & GMASK;
        for (std::size_t n = 0; n < G; ++n, g = (g + 1) & GMASK) {
            for (std::uint64_t m = match(g, tag(x)); m != 0; m &= m - 1) {
                const std::size_t s = g * 16 + first(m);
                if (e_[s].id == id) return s;
            }
            if (over_[g] == 0) return Capacity;
        }
        return Capacity;
    }
    std::unique_ptr<Tags[]>          tags_;
    std::unique_ptr<std::uint16_t[]> over_;
    std::unique_ptr<Entry[]>         e_;
    std::size_t                      count_ = 0;
};

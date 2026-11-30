// Copyright 2026 Slick Quant
// SPDX-License-Identifier: MIT

#pragma once

#include <slick/stacker/config.hpp>

#include <bit>
#include <cstdint>
#include <limits>

SLICK_STACKER_NAMESPACE_BEGIN
namespace detail {

/// Division by a positive runtime constant `d`, for numerators that are
/// multiples of it: a shift and a multiply instead of a 64-bit `idiv`. A `d`
/// that is not positive asserts in validating builds and divides by 1
/// otherwise, so no shift is ever out of range.
///
/// `d` is `odd << shift`. A multiple of `d` shifted right by `shift` is a
/// multiple of `odd`, and multiplying that by `odd`'s inverse modulo 2^64
/// gives the quotient exactly, negative ones included. Every int64 multiple of
/// `odd` maps that way onto `[-M, M]`, `M = INT64_MAX / odd`, and the map is a
/// bijection, so a number that is not a multiple lands outside it. That is
/// what lets `within` check divisibility and a bound on the quotient with one
/// range check, once the bound is clamped to `M`.
class exact_divider {
public:
    /// Divide by `d`; `within` accepts quotients up to `limit` in magnitude.
    constexpr exact_divider(std::int64_t d, std::uint32_t limit) noexcept
        : inverse_(inverse_of(odd_part(positive(d)))),
          limit_(clamp_limit(odd_part(positive(d)), limit)),
          shift_(static_cast<std::uint32_t>(std::countr_zero(positive(d)))) {
        SLICK_STACKER_ASSERT(d > 0);
    }

    /// `n / d` for an `n` that is a multiple of `d`. Anything else gives a
    /// meaningless result.
    [[nodiscard]] constexpr std::int64_t exact(std::int64_t n) const noexcept {
        return static_cast<std::int64_t>(static_cast<std::uint64_t>(n >> shift_) * inverse_);
    }

    /// True when `n` is a multiple of `d` and `q = exact(n)` is at most the
    /// limit in magnitude.
    [[nodiscard]] constexpr bool within(std::int64_t n, std::int64_t q) const noexcept {
        const auto u = static_cast<std::uint64_t>(n);
        return ((u >> shift_) << shift_) == u &&
               static_cast<std::uint64_t>(q) + limit_ <= 2 * std::uint64_t{limit_};
    }

    [[nodiscard]] constexpr std::uint32_t limit() const noexcept { return limit_; }

private:
    static constexpr std::uint64_t positive(std::int64_t d) noexcept {
        return d > 0 ? static_cast<std::uint64_t>(d) : 1;
    }

    static constexpr std::uint64_t odd_part(std::uint64_t u) noexcept {
        return u >> std::countr_zero(u);
    }

    /// Inverse of an odd number modulo 2^64. `odd` is its own inverse to 3
    /// bits, and each Newton step doubles that: 6, 12, 24, 48, 96.
    static constexpr std::uint64_t inverse_of(std::uint64_t odd) noexcept {
        std::uint64_t x = odd;
        for (int i = 0; i < 5; ++i) {
            x *= 2 - odd * x;
        }
        return x;
    }

    static constexpr std::uint32_t clamp_limit(std::uint64_t odd, std::uint32_t limit) noexcept {
        const std::uint64_t m =
            static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) / odd;
        return m < limit ? static_cast<std::uint32_t>(m) : limit;
    }

    std::uint64_t inverse_;
    std::uint32_t limit_;
    std::uint32_t shift_;
};
static_assert(sizeof(exact_divider) == 16, "exact_divider must stay 16 bytes");

}  // namespace detail
SLICK_STACKER_NAMESPACE_END

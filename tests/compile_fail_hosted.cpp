// Copyright 2026 Slick Quant
// SPDX-License-Identifier: MIT

// Must not compile. Both hosting calls take the identifier by non-const
// reference, so the executor does not satisfy `HasHostedOrders`, and the
// stacker has to say so rather than quietly keep a pool. Defining
// `SLICK_STACKER_COMPILE_CONTROL` makes the identifier const, which is the only
// change needed for it to build.

#include "mock_executor.hpp"

namespace {

using namespace slick::stacker;

struct executor : testing_support::mock_executor {
#if defined(SLICK_STACKER_COMPILE_CONTROL)
    using id_ref = const order_id_t&;
#else
    using id_ref = order_id_t&;
#endif
    static constexpr price_t unacked_price = k_null_price;
    hosted_ref hosted(id_ref);
    void release_hosted(id_ref);
};

static_assert(sizeof(stacker<executor, side_t::buy>) > 0);

}  // namespace

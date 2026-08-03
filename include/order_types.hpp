#pragma once

#include <cstdint>
#include <vector>

namespace lob {

// Integer types everywhere. Real matching engines never use floating point for
// prices: 0.1 is not representable in binary, so float arithmetic would make
// "same price" comparisons unreliable. Prices are integer *ticks*.
using OrderId  = std::uint64_t;
using Price    = std::int32_t;
using Quantity = std::uint32_t;

enum class Side : std::uint8_t { Buy, Sell };

// One execution. Produced when an incoming (taker) order crosses a resting
// (maker) order.
struct Trade {
    OrderId  taker_id;
    OrderId  maker_id;
    Price    price;     // always the *maker's* price: the resting order set the
                        // terms, the taker accepted them.
    Quantity quantity;
};

// A single resting order.
//
// This struct is shared by v1 and v2 on purpose. Both versions store the exact
// same 24 bytes of data; the only thing that differs is *where those bytes come
// from* (heap in v1, pool in v2). Keeping the layout identical is what makes
// the benchmark a fair test of the allocator and nothing else.
struct Order {
    OrderId  id;
    Price    price;
    Quantity quantity;
    Side     side;
};

} // namespace lob

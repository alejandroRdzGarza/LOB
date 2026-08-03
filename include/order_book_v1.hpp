#pragma once

#include "order_types.hpp"

#include <cstddef>
#include <deque>
#include <map>
#include <memory>
#include <unordered_map>

namespace lob {

// v1 -- the naive baseline.
//
// This is written the way you would write it first: std::map for sorted price
// levels, std::deque of orders inside each level for FIFO time priority, and
// every single order individually heap-allocated with make_unique.
//
// It is correct and readable. It is also the thing v2 is measured against.
class OrderBookV1 {
public:
    // Submit a limit order. It matches against the opposite side as far as the
    // limit price allows, and whatever is left rests in the book.
    // Any executions are available afterwards via last_trades().
    void add_order(OrderId id, Side side, Price price, Quantity quantity);

    // Remove a resting order. Returns false if the id is unknown (already
    // filled, already cancelled, or never existed).
    bool cancel_order(OrderId id);

    // Trades produced by the most recent add_order call.
    const std::vector<Trade>& last_trades() const { return trades_; }

    std::size_t open_order_count() const { return index_.size(); }
    bool best_bid(Price& out) const;
    bool best_ask(Price& out) const;

private:
    // THE NAIVE PART: one heap allocation per order, freed one at a time.
    using OrderPtr = std::unique_ptr<Order>;

    // std::deque gives O(1) push_back (new order joins the back of the queue)
    // and O(1) pop_front (oldest order fills first). That is exactly FIFO time
    // priority within a price level.
    using Level = std::deque<OrderPtr>;

    // Both sides use the *same* map type, sorted ascending by price. Bids just
    // read the best level from the back instead of the front. Using one type
    // for both sides means the matching loop below can be a single function
    // rather than two near-identical copies or a template.
    using Book = std::map<Price, Level>;

    // Where a resting order lives, so cancel_order can find it without
    // scanning the whole book.
    struct Location {
        Side  side;
        Price price;
    };

    // Consume liquidity from `opposite` while the taker still has quantity and
    // the best opposite level is priced acceptably. Returns the unfilled
    // remainder.
    Quantity match(Book& opposite, bool opposite_is_asks, OrderId taker_id,
                   Price limit, Quantity quantity);

    Book bids_;   // best bid  = std::prev(bids_.end())  (highest price)
    Book asks_;   // best ask  = asks_.begin()           (lowest price)

    std::unordered_map<OrderId, Location> index_;

    // Reused across calls. clear() keeps the capacity, so after the first few
    // orders this vector stops allocating -- otherwise the benchmark would be
    // measuring vector growth instead of the book.
    std::vector<Trade> trades_;
};

} // namespace lob

#pragma once

#include "order_types.hpp"
#include "pool_allocator.hpp"

#include <cstddef>
#include <deque>
#include <map>
#include <unordered_map>

namespace lob {

// v2 -- same book, no heap allocation in the hot path.
//
// Read this side by side with v1. Everything is deliberately identical except
// for one thing: where Order objects come from.
//
//   v1: std::deque<std::unique_ptr<Order>>  -> one malloc per order, one free
//                                              per fill/cancel
//   v2: std::deque<Order*> + PoolAllocator  -> pointers into one pre-allocated
//                                              block, handed out by a free list
//
// The std::map price levels, the std::deque FIFO queues, the unordered_map id
// index and the matching logic are all unchanged. That is the point: if the
// benchmark shows a difference, the allocator is the only thing that could
// have caused it.
class OrderBookV2 {
public:
    // Capacity is fixed up front. Sizing the pool at startup for your worst
    // case, and never allocating again, is the whole trade being made here.
    explicit OrderBookV2(std::size_t pool_capacity);

    void add_order(OrderId id, Side side, Price price, Quantity quantity);
    bool cancel_order(OrderId id);

    const std::vector<Trade>& last_trades() const { return trades_; }

    std::size_t open_order_count() const { return index_.size(); }
    std::size_t pool_in_use() const { return pool_.in_use(); }
    bool best_bid(Price& out) const;
    bool best_ask(Price& out) const;

private:
    // OPTIMIZATION POINT 1: a raw Order* instead of std::unique_ptr<Order>.
    //
    // The pointer is the same 8 bytes either way, but unique_ptr owns what it
    // points at, so every erase from the deque runs a destructor that calls
    // operator delete. A raw pointer erase is just a memmove of pointers. The
    // ownership now lives in the pool, and we free explicitly.
    using Level = std::deque<Order*>;
    using Book  = std::map<Price, Level>;

    struct Location {
        Side  side;
        Price price;
    };

    Quantity match(Book& opposite, bool opposite_is_asks, OrderId taker_id,
                   Price limit, Quantity quantity);

    // OPTIMIZATION POINT 2: the pool itself. One allocation in the constructor
    // covers every order this book will ever hold. After that, getting an Order
    // is a pointer chase off a free list instead of a trip through malloc.
    PoolAllocator<Order> pool_;

    Book bids_;
    Book asks_;

    std::unordered_map<OrderId, Location> index_;
    std::vector<Trade>                    trades_;
};

} // namespace lob

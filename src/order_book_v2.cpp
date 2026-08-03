#include "order_book_v2.hpp"

#include <algorithm>
#include <iterator>

namespace lob {

OrderBookV2::OrderBookV2(std::size_t pool_capacity) : pool_(pool_capacity) {
    // Note what is deliberately NOT here: index_.reserve() and trades_.reserve().
    // Both would be easy wins, but v1 does not do them either. The rule for this
    // benchmark is that Order allocation is the *only* difference between the
    // two versions, so any measured gap has exactly one possible cause. Those
    // reserves are listed in the README as the next step, not taken here.
}

void OrderBookV2::add_order(OrderId id, Side side, Price price, Quantity quantity) {
    trades_.clear();
    if (quantity == 0) {
        return;
    }

    const Quantity remaining =
        (side == Side::Buy) ? match(asks_, /*opposite_is_asks=*/true,  id, price, quantity)
                            : match(bids_, /*opposite_is_asks=*/false, id, price, quantity);

    if (remaining == 0) {
        return;
    }

    // OPTIMIZATION POINT 3: this replaces v1's make_unique.
    //
    // v1 called operator new -> malloc: pick a size class, walk the free bins,
    // take a lock, maybe fall through to a syscall, return an address somewhere
    // random in the heap.
    //
    // v2 pops the head of a free list and placement-news into it. That is a
    // null check, two pointer moves, and the field stores. It is also branch
    // predictable and allocation-failure is a plain nullptr we can test, not an
    // exception thrown from deep inside the C library.
    Order* order = pool_.construct(Order{id, price, remaining, side});
    if (order == nullptr) {
        return; // pool exhausted -- in a real system this is a hard alert
    }

    Book& book = (side == Side::Buy) ? bids_ : asks_;
    book[price].push_back(order);
    index_.emplace(id, Location{side, price});
}

Quantity OrderBookV2::match(Book& opposite, bool opposite_is_asks, OrderId taker_id,
                            Price limit, Quantity quantity) {
    // Byte-for-byte the same algorithm as v1. Only the two lines that free an
    // Order differ, and they are marked below.
    while (quantity > 0 && !opposite.empty()) {
        Book::iterator level_it =
            opposite_is_asks ? opposite.begin() : std::prev(opposite.end());

        const Price level_price = level_it->first;

        const bool crosses = opposite_is_asks ? (level_price <= limit)
                                              : (level_price >= limit);
        if (!crosses) {
            break;
        }

        Level& level = level_it->second;

        while (quantity > 0 && !level.empty()) {
            Order* maker = level.front();
            const Quantity executed = std::min(quantity, maker->quantity);

            trades_.push_back(Trade{taker_id, maker->id, level_price, executed});

            quantity        -= executed;
            maker->quantity -= executed;

            if (maker->quantity == 0) {
                index_.erase(maker->id);
                level.pop_front();

                // OPTIMIZATION POINT 4: this replaces v1's implicit free().
                //
                // The slot is pushed onto the front of the free list, so the
                // very next add_order gets this exact address back -- and it is
                // still hot in L1 cache because we were just writing to it.
                // malloc gives no such guarantee.
                pool_.destroy(maker);
            }
        }

        if (level.empty()) {
            opposite.erase(level_it);
        }
    }
    return quantity;
}

bool OrderBookV2::cancel_order(OrderId id) {
    auto index_it = index_.find(id);
    if (index_it == index_.end()) {
        return false;
    }

    const Location location = index_it->second;
    Book& book = (location.side == Side::Buy) ? bids_ : asks_;

    Book::iterator level_it = book.find(location.price);
    if (level_it != book.end()) {
        Level& level = level_it->second;

        // Same linear scan as v1, kept identical so the comparison stays honest.
        for (auto it = level.begin(); it != level.end(); ++it) {
            if ((*it)->id == id) {
                Order* order = *it;
                level.erase(it);
                pool_.destroy(order); // free-list push instead of free()
                break;
            }
        }
        if (level.empty()) {
            book.erase(level_it);
        }
    }

    index_.erase(index_it);
    return true;
}

bool OrderBookV2::best_bid(Price& out) const {
    if (bids_.empty()) {
        return false;
    }
    out = std::prev(bids_.end())->first;
    return true;
}

bool OrderBookV2::best_ask(Price& out) const {
    if (asks_.empty()) {
        return false;
    }
    out = asks_.begin()->first;
    return true;
}

} // namespace lob

#include "order_book_v1.hpp"

#include <algorithm>
#include <iterator>

namespace lob {

void OrderBookV1::add_order(OrderId id, Side side, Price price, Quantity quantity) {
    trades_.clear();
    if (quantity == 0) {
        return;
    }

    // A buy takes liquidity from the asks, a sell takes it from the bids.
    const Quantity remaining =
        (side == Side::Buy) ? match(asks_, /*opposite_is_asks=*/true,  id, price, quantity)
                            : match(bids_, /*opposite_is_asks=*/false, id, price, quantity);

    if (remaining == 0) {
        return; // fully filled on arrival; nothing rests in the book
    }

    Book& book = (side == Side::Buy) ? bids_ : asks_;

    // NAIVE ALLOCATION: make_unique calls operator new, which calls malloc.
    // This single line is what v2 replaces.
    book[price].push_back(std::make_unique<Order>(Order{id, price, remaining, side}));
    index_.emplace(id, Location{side, price});
}

Quantity OrderBookV1::match(Book& opposite, bool opposite_is_asks, OrderId taker_id,
                            Price limit, Quantity quantity) {
    while (quantity > 0 && !opposite.empty()) {
        // Price priority: the best level is the cheapest ask or the dearest bid.
        // The map keeps prices sorted, so "best" is just one end of it.
        Book::iterator level_it =
            opposite_is_asks ? opposite.begin() : std::prev(opposite.end());

        const Price level_price = level_it->first;

        // The crossing test. A buy will pay up to its limit, so it takes asks
        // priced at or below it. A sell will accept down to its limit, so it
        // takes bids priced at or above it.
        const bool crosses = opposite_is_asks ? (level_price <= limit)
                                              : (level_price >= limit);
        if (!crosses) {
            break; // best price is no longer acceptable, so no worse one will be
        }

        Level& level = level_it->second;

        // Time priority: always fill the front of the queue first.
        while (quantity > 0 && !level.empty()) {
            Order& maker = *level.front();
            const Quantity executed = std::min(quantity, maker.quantity);

            // Trade prints at the maker's price -- the resting order set the
            // terms and the taker accepted them.
            trades_.push_back(Trade{taker_id, maker.id, level_price, executed});

            quantity       -= executed;
            maker.quantity -= executed;

            if (maker.quantity == 0) {
                index_.erase(maker.id);  // read maker.id while it is still alive
                level.pop_front();       // unique_ptr destructor -> operator delete -> free()
            }
            // If maker.quantity is still > 0 then the taker ran out first, the
            // inner loop exits on `quantity > 0`, and the maker stays resting
            // at the front of the queue as a partial fill.
        }

        if (level.empty()) {
            opposite.erase(level_it); // drop the now-empty price level
        }
    }
    return quantity;
}

bool OrderBookV1::cancel_order(OrderId id) {
    auto index_it = index_.find(id);
    if (index_it == index_.end()) {
        return false;
    }

    const Location location = index_it->second;
    Book& book = (location.side == Side::Buy) ? bids_ : asks_;

    Book::iterator level_it = book.find(location.price);
    if (level_it != book.end()) {
        Level& level = level_it->second;

        // Linear scan of the price level. This is O(number of orders at that
        // price) and is one of the naive parts of this design -- but v2 keeps
        // it identical on purpose, so it cancels out of the comparison.
        for (auto it = level.begin(); it != level.end(); ++it) {
            if ((*it)->id == id) {
                level.erase(it); // unique_ptr destructor -> free()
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

bool OrderBookV1::best_bid(Price& out) const {
    if (bids_.empty()) {
        return false;
    }
    out = std::prev(bids_.end())->first; // highest bid
    return true;
}

bool OrderBookV1::best_ask(Price& out) const {
    if (asks_.empty()) {
        return false;
    }
    out = asks_.begin()->first; // lowest ask
    return true;
}

} // namespace lob

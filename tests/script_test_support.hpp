#pragma once

// What the script strategy tests share: events as a broker would send them, and a reader of what a
// strategy put on the order request queue.

#include <slick-trader/core/broker_status.hpp>
#include <slick-trader/events/order_event.hpp>
#include <slick-trader/events/quote_event.hpp>
#include <slick/queue.hpp>

#include <string>
#include <vector>

namespace slick::trader::test {

constexpr const char* kInstrument = "BTC-USD";

// Coinbase takes orders, as the engine's connector would make it.
inline void enable_coinbase_orders() {
    auto& reg = BrokerStatusRegistry::instance();
    reg.set_name(BrokerId::COINBASE, "Coinbase");
    reg.set_order_enabled(BrokerId::COINBASE, true);
    reg.set_order_connected(BrokerId::COINBASE, true);
}

// The bridge's structs and the events are packed, so a field can sit at any address, and EXPECT_EQ binds
// what it compares to a reference. Wrap a field in this to compare a copy.
template <typename T>
inline T copy_of(T value) {
    return value;
}

struct Sent {
    EventType type;
    std::string client_id;
    std::string order_id;
    TimeInForce tif;
    qty_t quantity;
};

// What was put on `queue` since `cursor`, which moves past it.
inline std::vector<Sent> read_sent(slick::queue<uint8_t>& queue, uint64_t& cursor) {
    std::vector<Sent> out;
    while (true) {
        auto [data, size] = queue.read(cursor);
        if (data == nullptr) {
            break;
        }
        const auto* event = reinterpret_cast<const Event*>(data);
        Sent s{event->type, {}, {}, TimeInForce::GTC, 0};
        switch (event->type) {
            case EventType::NEW_ORDER: {
                const auto* e = reinterpret_cast<const NewOrderEvent*>(data);
                s.client_id = e->client_order_id;
                s.tif = e->time_in_force;
                s.quantity = e->quantity;
                break;
            }
            case EventType::CANCEL_ORDER: {
                const auto* e = reinterpret_cast<const CancelOrderEvent*>(data);
                s.client_id = e->client_order_id;
                s.order_id = e->order_id;
                break;
            }
            default:
                break;
        }
        out.push_back(std::move(s));
    }
    return out;
}

inline OrderAckEvent make_ack(const std::string& client_id, const std::string& order_id, qty_t qty = to_qty_t(0.01),
                              price_t price = to_price_t(100.0)) {
    OrderAckEvent ev;
    ev.timestamp_ns = 1;
    ev.broker_id = BrokerId::COINBASE;
    ev.set_instrument(kInstrument);
    ev.set_client_order_id(client_id);
    ev.set_order_id(order_id);
    ev.side = Side::BUY;
    ev.order_type = OrderType::LIMIT;
    ev.time_in_force = TimeInForce::GTC;
    ev.price = price;
    ev.quantity = qty;
    ev.status = OrderStatus::ACKNOWLEDGED;
    return ev;
}

inline OrderFillEvent make_fill(const std::string& client_id, const std::string& order_id, qty_t qty, price_t price,
                                qty_t remaining) {
    OrderFillEvent ev;
    ev.timestamp_ns = 2;
    ev.broker_id = BrokerId::COINBASE;
    ev.set_instrument(kInstrument);
    ev.set_client_order_id(client_id);
    ev.set_order_id(order_id);
    ev.side = Side::BUY;
    ev.fill_price = price;
    ev.fill_quantity = qty;
    ev.cumulative_filled = qty;
    ev.remaining_quantity = remaining;
    return ev;
}

inline QuoteEvent make_quote(price_t bid, price_t ask, const char* instrument = kInstrument) {
    QuoteEvent q;
    q.set_instrument(instrument);
    q.broker_id = BrokerId::COINBASE;
    q.bid_price = bid;
    q.bid_quantity = to_qty_t(1.0);
    q.ask_price = ask;
    q.ask_quantity = to_qty_t(2.0);
    return q;
}

} // namespace slick::trader::test

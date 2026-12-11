#pragma once

// What a script is handed, in Python's terms: prices and quantities as floats, None for no price.

#include <slick-trader/strategy/script/bridge.hpp>
#include <slick-trader/utils/order_types.hpp>
#include <pybind11/pybind11.h>
#include <pybind11/stl.h>
#include <cmath>
#include <optional>
#include <string>
#include <vector>

namespace slick::trader::python {

namespace py = pybind11;

// NULL_PRICE is None.
inline std::optional<double> opt_price(price_t price) {
    if (price == NULL_PRICE) {
        return std::nullopt;
    }
    return from_price_t(price);
}

enum class PySubscriptionType : uint8_t { TRADE, QUOTE, LEVEL2, ORDER_BOOK };

inline SubscriptionType to_subscription_type(PySubscriptionType type) {
    switch (type) {
        case PySubscriptionType::TRADE: return SubscriptionType::TRADE;
        case PySubscriptionType::QUOTE: return SubscriptionType::QUOTE;
        case PySubscriptionType::LEVEL2: return SubscriptionType::LEVEL2;
        case PySubscriptionType::ORDER_BOOK: return SubscriptionType::ORDER_BOOK;
    }
    return SubscriptionType::QUOTE;
}

struct PySubscription {
    std::string broker;
    PySubscriptionType type{PySubscriptionType::QUOTE};
    std::vector<std::string> instruments;
    int depth{10};
};

struct PyQuote {
    std::string instrument;
    std::string broker;
    std::optional<double> bid_price, ask_price;
    double bid_quantity{0}, ask_quantity{0};
    uint64_t time_ns{0};
};

struct PyTrade {
    std::string instrument;
    std::string broker;
    double price{0}, quantity{0};
    Side side{Side::UNKNOWN};
    bool is_buyer_maker{false};
    uint64_t trade_id{0};
    uint64_t time_ns{0};
};

struct PyBook {
    std::string instrument;
    std::vector<std::pair<double, double>> bids, asks;   // (price, quantity), best first
    uint64_t time_ns{0};
};

struct PyOrder {
    std::string client_order_id, order_id, instrument, broker;
    Side side{Side::BUY};
    OrderType type{OrderType::LIMIT};
    TimeInForce time_in_force{TimeInForce::GTC};
    OrderStatus status{OrderStatus::PENDING_NEW};
    bool post_only{false};
    std::optional<double> price, stop_price, avg_fill_price;
    double quantity{0}, filled_quantity{0}, remaining_quantity{0};
    uint64_t created_time_ns{0}, updated_time_ns{0};

    bool is_open() const noexcept {
        return status == OrderStatus::PENDING_NEW || status == OrderStatus::ACKNOWLEDGED ||
               status == OrderStatus::PARTIALLY_FILLED;
    }
    bool is_done() const noexcept {
        return status == OrderStatus::FILLED || status == OrderStatus::CANCELLED || status == OrderStatus::REJECTED;
    }
};

struct PyPosition {
    std::string instrument;
    double quantity{0};
    std::optional<double> avg_price;
    double realized_pnl{0}, realized_fees{0}, open_fees{0}, multiplier{1.0};
};

// An ack, fill, leg fill, reject or cancel. The fields an event does not have are zero, None or empty.
struct PyOrderEvent {
    std::string client_order_id, order_id, instrument, broker, reason, fill_id;
    Side side{Side::BUY};
    std::optional<double> price, fill_price;
    double quantity{0}, fill_quantity{0}, remaining_quantity{0}, fee{0};
    uint64_t time_ns{0};
    std::optional<PyOrder> order;         // the order after the event, when the strategy tracks it
    std::optional<PyPosition> position;   // the position after a fill
};

struct PyInstrumentDefinition {
    std::string instrument, broker, currency;
    double tick_size{0}, contract_multiplier{1.0}, min_quantity{0}, max_quantity{0}, quantity_increment{0};
};

struct PyInstrumentStatus {
    std::string instrument, broker, status, reason;
    bool cancel_allowed{true};
};

inline PyOrder make_order(const ScriptOrder& o) {
    PyOrder out;
    out.client_order_id = o.client_order_id;
    out.order_id = o.order_id;
    out.instrument = o.instrument;
    out.broker = to_string(o.broker_id);
    out.side = o.side;
    out.type = o.type;
    out.time_in_force = o.time_in_force;
    out.status = o.status;
    out.post_only = o.post_only;
    out.price = opt_price(o.price);
    out.stop_price = opt_price(o.stop_price);
    out.avg_fill_price = o.filled_qty != 0 ? opt_price(o.avg_fill_price) : std::nullopt;
    out.quantity = from_qty_t(o.qty);
    out.filled_quantity = from_qty_t(o.filled_qty);
    out.remaining_quantity = from_qty_t(o.remaining_qty);
    out.created_time_ns = o.created_time;
    out.updated_time_ns = o.last_update_time;
    return out;
}

inline PyPosition make_position(const ScriptPosition& p) {
    PyPosition out;
    out.instrument = p.instrument;
    out.quantity = from_qty_t(p.quantity);
    out.avg_price = p.quantity != 0 ? opt_price(p.avg_price) : std::nullopt;
    out.realized_pnl = from_price_t(p.realized_pnl);
    out.realized_fees = from_price_t(p.realized_fees);
    out.open_fees = from_price_t(p.open_fees);
    out.multiplier = p.multiplier;
    return out;
}

inline PyQuote make_quote(const ScriptQuote& q) {
    PyQuote out;
    out.instrument = q.instrument;
    out.broker = to_string(q.broker_id);
    out.bid_price = opt_price(q.bid_price);
    out.ask_price = opt_price(q.ask_price);
    out.bid_quantity = from_qty_t(q.bid_quantity);
    out.ask_quantity = from_qty_t(q.ask_quantity);
    out.time_ns = q.event_time_ns;
    return out;
}

inline PyTrade make_trade(const TradeEvent& t) {
    PyTrade out;
    out.instrument = t.instrument;
    out.broker = to_string(t.broker_id);
    out.price = from_price_t(t.price);
    out.quantity = from_qty_t(t.quantity);
    out.side = t.side;
    out.is_buyer_maker = t.is_buyer_maker;
    out.trade_id = t.trade_id;
    out.time_ns = t.event_time_ns;
    return out;
}

inline PyBook make_book(const ScriptBook& b) {
    PyBook out;
    out.instrument = b.instrument;
    out.time_ns = b.event_time_ns;
    out.bids.reserve(b.num_bids);
    out.asks.reserve(b.num_asks);
    for (uint16_t i = 0; i < b.num_bids; ++i) {
        out.bids.emplace_back(from_price_t(b.bids[i].price), from_qty_t(b.bids[i].quantity));
    }
    for (uint16_t i = 0; i < b.num_asks; ++i) {
        out.asks.emplace_back(from_price_t(b.asks[i].price), from_qty_t(b.asks[i].quantity));
    }
    return out;
}

// The order event of `msg`, with the order and position that came with it.
inline PyOrderEvent make_order_event(const ScriptMsg& msg) {
    PyOrderEvent out;
    const auto common = [&](const auto& e) {
        out.client_order_id = e.client_order_id;
        out.order_id = e.order_id;
        out.instrument = e.instrument;
        out.broker = to_string(e.broker_id);
        out.side = e.side;
        out.time_ns = e.event_time_ns;
    };
    switch (msg.type) {
        case ScriptMsgType::ACK: {
            const auto e = msg.get<OrderAckEvent>();
            common(e);
            out.price = opt_price(e.price);
            out.quantity = from_qty_t(e.quantity);
            break;
        }
        case ScriptMsgType::FILL:
        case ScriptMsgType::LEG_FILL: {
            const auto e = msg.get<OrderFillEvent>();
            common(e);
            out.fill_id = e.fill_id;
            out.fill_price = opt_price(e.fill_price);
            out.fill_quantity = from_qty_t(e.fill_quantity);
            out.remaining_quantity = from_qty_t(e.remaining_quantity);
            out.fee = from_price_t(e.fee_amount);
            break;
        }
        case ScriptMsgType::REJECT: {
            const auto e = msg.get<OrderRejectEvent>();
            common(e);
            out.reason = e.reason;
            out.price = opt_price(e.price);
            out.quantity = from_qty_t(e.quantity);
            break;
        }
        case ScriptMsgType::CANCEL: {
            const auto e = msg.get<OrderCancelEvent>();
            common(e);
            out.reason = e.reason;
            out.remaining_quantity = from_qty_t(e.remaining_quantity);
            break;
        }
        default:
            break;
    }
    if (msg.has_order) {
        out.order = make_order(msg.order);
    }
    if (msg.has_position) {
        out.position = make_position(msg.position);
    }
    return out;
}

inline PyInstrumentDefinition make_definition(const InstrumentDefinitionEvent& e) {
    PyInstrumentDefinition out;
    out.instrument = e.instrument;
    out.broker = to_string(e.broker_id);
    out.currency = e.currency;
    out.tick_size = from_price_t(e.tick_size);
    out.contract_multiplier = e.contract_multiplier;
    out.min_quantity = from_qty_t(e.min_quantity);
    out.max_quantity = from_qty_t(e.max_quantity);
    out.quantity_increment = from_qty_t(e.quantity_increment);
    return out;
}

inline PyInstrumentStatus make_status(const InstrumentStatusEvent& e) {
    PyInstrumentStatus out;
    out.instrument = e.instrument;
    out.broker = to_string(e.broker_id);
    out.status = to_string(e.status);
    out.reason = e.reason;
    out.cancel_allowed = e.cancel_allowed;
    return out;
}

// A config JSON as the dict, list or scalar it is in Python.
inline py::object json_to_py(const nlohmann::json& j) {
    switch (j.type()) {
        case nlohmann::json::value_t::null: return py::none();
        case nlohmann::json::value_t::boolean: return py::bool_(j.get<bool>());
        case nlohmann::json::value_t::number_integer: return py::int_(j.get<int64_t>());
        case nlohmann::json::value_t::number_unsigned: return py::int_(j.get<uint64_t>());
        case nlohmann::json::value_t::number_float: return py::float_(j.get<double>());
        case nlohmann::json::value_t::string: return py::str(j.get<std::string>());
        case nlohmann::json::value_t::array: {
            py::list list;
            for (const auto& item : j) {
                list.append(json_to_py(item));
            }
            return list;
        }
        case nlohmann::json::value_t::object: {
            py::dict dict;
            for (const auto& [key, value] : j.items()) {
                dict[py::str(key)] = json_to_py(value);
            }
            return dict;
        }
        default: return py::none();
    }
}

} // namespace slick::trader::python

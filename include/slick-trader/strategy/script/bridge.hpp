#pragma once

// What passes between a ScriptStrategy, on the StrategyManager worker, and the thread a script
// runs on. Nothing here knows Python, and nothing here takes a lock:
//
//   market data   one TripleBuffer per instrument and kind: the script sees the newest
//   trades        an spsc_queue: dropped, and counted, when the script falls behind
//   order events  an spsc_queue: never dropped. A script that lets it fill is halted
//   config        a mailbox of one: the newest wins
//   run state     an epoch that counts start()s and stop()s: odd while running
//   commands      an spsc_queue from the script to the worker, which owns the orders
//   fault         a mailbox of one from the script: a halt that a full command queue cannot lose

#include <slick-trader/events/instrument_definition_event.hpp>
#include <slick-trader/events/instrument_status_event.hpp>
#include <slick-trader/events/order_event.hpp>
#include <slick-trader/events/trade_event.hpp>
#include <slick-trader/core/order.hpp>
#include <slick-trader/core/position.hpp>
#include <slick-trader/market_data/order_book.hpp>
#include <slick-trader/strategy/script/triple_buffer.hpp>
#include <slick-trader/utils/string_hash.hpp>
#include <slick-trader/utils/types.hpp>
#include <slick/spsc_queue.hpp>
#include <nlohmann/json.hpp>
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace slick::trader {

constexpr size_t SCRIPT_MAX_BOOK_DEPTH = 32;   // levels per side a script can be given
constexpr size_t SCRIPT_DEFAULT_BOOK_DEPTH = 10;

template <size_t N>
inline void copy_cstr(char (&dst)[N], std::string_view src) noexcept {
    const size_t len = std::min(src.size(), N - 1);
    std::memcpy(dst, src.data(), len);
    dst[len] = '\0';
}

#pragma pack(push, 1)
struct ScriptQuote {
    char instrument[MAX_INSTRUMENT_LENGTH]{};
    BrokerId broker_id{BrokerId::UNKNOWN};
    price_t bid_price{NULL_PRICE};
    qty_t bid_quantity{0};
    price_t ask_price{NULL_PRICE};
    qty_t ask_quantity{0};
    uint64_t event_time_ns{0};
};

struct ScriptLevel {
    price_t price{0};
    qty_t quantity{0};
};

struct ScriptBook {
    char instrument[MAX_INSTRUMENT_LENGTH]{};
    uint64_t event_time_ns{0};
    uint16_t num_bids{0};
    uint16_t num_asks{0};
    ScriptLevel bids[SCRIPT_MAX_BOOK_DEPTH];
    ScriptLevel asks[SCRIPT_MAX_BOOK_DEPTH];
};

// A copy of an Order as the strategy's own map holds it.
struct ScriptOrder {
    char order_id[MAX_ORDER_ID_LENGTH]{};
    char client_order_id[MAX_ORDER_ID_LENGTH]{};
    char instrument[MAX_INSTRUMENT_LENGTH]{};
    BrokerId broker_id{BrokerId::UNKNOWN};
    Side side{Side::BUY};
    OrderType type{OrderType::LIMIT};
    TimeInForce time_in_force{TimeInForce::GTC};
    OrderStatus status{OrderStatus::PENDING_NEW};
    bool post_only{false};
    price_t price{NULL_PRICE};
    price_t stop_price{NULL_PRICE};
    qty_t qty{0};
    qty_t filled_qty{0};
    qty_t remaining_qty{0};
    price_t avg_fill_price{0};
    uint64_t created_time{0};
    uint64_t last_update_time{0};

    bool is_open() const noexcept {
        return status == OrderStatus::PENDING_NEW || status == OrderStatus::ACKNOWLEDGED ||
               status == OrderStatus::PARTIALLY_FILLED;
    }
    bool is_done() const noexcept {
        return status == OrderStatus::FILLED || status == OrderStatus::CANCELLED ||
               status == OrderStatus::REJECTED;
    }
};

struct ScriptPosition {
    char instrument[MAX_INSTRUMENT_LENGTH]{};
    qty_t quantity{0};
    price_t avg_price{0};
    price_t realized_pnl{0};
    price_t realized_fees{0};
    price_t open_fees{0};
    double multiplier{1.0};
};
#pragma pack(pop)

inline ScriptOrder to_script_order(const Order& order) noexcept {
    ScriptOrder out;
    copy_cstr(out.order_id, order.order_id);
    copy_cstr(out.client_order_id, order.client_order_id);
    copy_cstr(out.instrument, order.instrument);
    out.broker_id = order.broker_id;
    out.side = order.side;
    out.type = order.type;
    out.time_in_force = order.time_in_force;
    out.status = order.status;
    out.post_only = order.post_only;
    out.price = order.price;
    out.stop_price = order.stop_price;
    out.qty = order.qty;
    out.filled_qty = order.filled_qty;
    out.remaining_qty = order.remaining_qty;
    out.avg_fill_price = order.avg_fill_price;
    out.created_time = order.created_time;
    out.last_update_time = order.last_update_time;
    return out;
}

inline ScriptPosition to_script_position(const Position& position) noexcept {
    ScriptPosition out;
    copy_cstr(out.instrument, position.instrument);
    out.quantity = position.quantity;
    out.avg_price = position.avg_price;
    out.realized_pnl = position.realized_pnl;
    out.realized_fees = position.realized_fees;
    out.open_fees = position.open_fees;
    out.multiplier = position.multiplier;
    return out;
}

enum class ScriptMsgType : uint8_t {
    ACK,
    FILL,        // an order's fill: the order and, unless it is a spread's, the position moved
    LEG_FILL,    // one leg of a spread's fill: the position moved
    REJECT,
    CANCEL,
    DEFINITION,
    STATUS,
};

// An order event, or an instrument's definition or status, with what the strategy's own state
// became because of it.
struct ScriptMsg {
    // Room for the largest event, which is copied in as raw bytes.
    static constexpr size_t PAYLOAD_SIZE = std::max({sizeof(OrderAckEvent), sizeof(OrderFillEvent),
                                                     sizeof(OrderRejectEvent), sizeof(OrderCancelEvent),
                                                     sizeof(InstrumentDefinitionEvent),
                                                     sizeof(InstrumentStatusEvent)});

    ScriptMsgType type{ScriptMsgType::ACK};
    bool has_order{false};       // `order` is the order after the event
    bool has_position{false};    // `position` is the position after the event
    ScriptOrder order;
    ScriptPosition position;
    alignas(8) unsigned char payload[PAYLOAD_SIZE]{};

    template <typename E>
    void set(ScriptMsgType t, const E& event) noexcept {
        static_assert(std::is_trivially_copyable_v<E> && sizeof(E) <= PAYLOAD_SIZE);
        type = t;
        std::memcpy(payload, &event, sizeof(E));
    }

    template <typename E>
    E get() const noexcept {
        static_assert(std::is_trivially_copyable_v<E> && sizeof(E) <= PAYLOAD_SIZE);
        E event;
        std::memcpy(&event, payload, sizeof(E));
        return event;
    }
};

enum class ScriptCmdType : uint8_t {
    SUBMIT,
    MODIFY,      // price NULL_PRICE or qty 0 keeps what the order has
    CANCEL,
    CANCEL_ALL,
    CLOSE_ALL,
    PRUNE,
};

struct ScriptCommand {
    ScriptCmdType type{ScriptCmdType::CANCEL_ALL};
    uint64_t epoch{0};   // the run epoch the script saw when it issued it
    BrokerId broker_id{BrokerId::UNKNOWN};
    Side side{Side::BUY};
    OrderType order_type{OrderType::LIMIT};
    TimeInForce time_in_force{TimeInForce::GTC};
    bool post_only{true};
    price_t price{NULL_PRICE};
    qty_t qty{0};
    char client_order_id[MAX_ORDER_ID_LENGTH]{};
    char instrument[MAX_INSTRUMENT_LENGTH]{};
};

// One subscribed instrument's market data for the script.
struct ScriptFeed {
    explicit ScriptFeed(std::string_view name, BrokerId broker) : broker_id(broker) {
        copy_cstr(instrument, name);
    }

    char instrument[MAX_INSTRUMENT_LENGTH]{};
    BrokerId broker_id;
    TripleBuffer<ScriptQuote> quote;
    TripleBuffer<ScriptBook> book;
    // The worker's alone: the book to copy from, and whether it changed since it was.
    const slick::orderbook::OrderBookL2* l2{nullptr};
    bool book_dirty{false};
};

class ScriptBridge {
public:
    static constexpr uint32_t CONTROL_CAPACITY = 4096;
    static constexpr uint32_t TRADE_CAPACITY = 16384;
    static constexpr uint32_t COMMAND_CAPACITY = 4096;

    // worker -> script
    slick::spsc_queue<ScriptMsg> control{CONTROL_CAPACITY};
    slick::spsc_queue<TradeEvent> trades{TRADE_CAPACITY};
    std::atomic<uint64_t> trades_dropped{0};
    // Where order events got to, for finding one that went missing. Bumped once per event, relaxed.
    std::atomic<uint64_t> acks_seen{0};         // reached ScriptStrategy::on_order_ack
    std::atomic<uint64_t> control_sent{0};      // put on `control`
    std::atomic<uint64_t> control_refused{0};   // dropped: not from the producer thread
    std::atomic<uint64_t> control_taken{0};     // read off `control` by the script
    std::atomic<uint64_t> producer_switches{0}; // times the thread that fills the queues changed
    std::atomic<std::string*> config{nullptr};
    std::atomic<uint64_t> run_epoch{0};      // odd while the strategy runs

    // script -> worker
    slick::spsc_queue<ScriptCommand> commands{COMMAND_CAPACITY};
    std::atomic<uint64_t> script_epoch{0};   // the last epoch whose on_start or on_stop has returned
    // Why the script failed, until the worker halts the strategy for it. Not a command: a fault
    // must get through when the command queue is full. The first one stands.
    std::atomic<std::string*> fault{nullptr};

    // Set before `ready`, read only after it.
    std::vector<std::unique_ptr<ScriptFeed>> feeds;
    std::vector<ScriptPosition> initial_positions;
    std::atomic<bool> ready{false};

    ~ScriptBridge() {
        delete config.exchange(nullptr, std::memory_order_acquire);
        delete fault.exchange(nullptr, std::memory_order_acquire);
    }

    // The script's side.
    void post_fault(std::string reason) {
        auto* text = new std::string(std::move(reason));
        std::string* expected = nullptr;
        if (!fault.compare_exchange_strong(expected, text, std::memory_order_acq_rel)) {
            delete text;
        }
    }

    // The worker's side.
    std::unique_ptr<std::string> take_fault() noexcept {
        return std::unique_ptr<std::string>(fault.exchange(nullptr, std::memory_order_acq_rel));
    }

    // Either side: leaves `text` as the config the script is to be given next.
    void post_config(std::string text) {
        delete config.exchange(new std::string(std::move(text)), std::memory_order_acq_rel);
    }

    std::unique_ptr<std::string> take_config() noexcept {
        return std::unique_ptr<std::string>(config.exchange(nullptr, std::memory_order_acq_rel));
    }
};

// What a script is told, on its own thread, by ScriptContext::poll().
class ScriptHandler {
public:
    virtual ~ScriptHandler() = default;

    virtual void on_start() {}
    virtual void on_stop() {}
    virtual void on_config(const nlohmann::json&) {}
    virtual void on_quote(const ScriptQuote&) {}
    virtual void on_book(const ScriptBook&) {}
    virtual void on_trade(const TradeEvent&) {}
    virtual void on_ack(const ScriptMsg&) {}
    virtual void on_fill(const ScriptMsg&) {}
    virtual void on_leg_fill(const ScriptMsg&) {}
    virtual void on_reject(const ScriptMsg&) {}
    virtual void on_cancel(const ScriptMsg&) {}
    virtual void on_definition(const InstrumentDefinitionEvent&) {}
    virtual void on_status(const InstrumentStatusEvent&) {}
};

// The side of a script that runs it. Its calls come from the thread that runs the script, the
// one that created it, and ScriptStrategy::initialize() waits on initialize() from the main
// thread before the script runs at all.
class IScriptHost {
public:
    virtual ~IScriptHost() = default;

    // Runs the script's on_config and on_initialize with `params` and reads its subscriptions.
    // The positions it holds are in the bridge already.
    virtual bool initialize(const nlohmann::json& params,
                            std::vector<SubscriptionRequest>& subscriptions) = 0;
};

} // namespace slick::trader

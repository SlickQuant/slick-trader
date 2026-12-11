#pragma once

#include <slick-trader/strategy/script/bridge.hpp>
#include <memory>
#include <string>
#include <string_view>

namespace slick::trader {

// A script's side of its ScriptBridge. One thread uses it: the one that runs the script. It
// keeps the script's view of its orders and positions, from the snapshots the worker sends,
// and turns what the script asks for into commands for the worker, which owns the orders.
class ScriptContext {
public:
    ScriptContext(std::shared_ptr<ScriptBridge> bridge, std::string name);

    const std::string& name() const noexcept { return name_; }
    ScriptBridge& bridge() noexcept { return *bridge_; }

    // The positions the strategy held when it was initialized.
    void load_initial_positions();

    // Takes what came in and tells `handler`, in this order: start and stop, config, order
    // events, trades, market data. True when there was something.
    bool poll(ScriptHandler& handler);

    // Whether the strategy is running, as of the last poll().
    bool is_running() const noexcept { return (seen_epoch_ & 1) != 0; }

    // Each command returns false when the worker has not taken the last ones: its queue is full.
    // submit_order returns the order's client id, or an empty string.
    std::string submit_order(std::string_view instrument, BrokerId broker, Side side, qty_t quantity,
                             OrderType type, price_t price, TimeInForce tif, bool post_only);
    bool modify_order(std::string_view client_order_id, price_t price, qty_t quantity);
    bool cancel_order(std::string_view client_order_id);
    bool cancel_all_orders();
    bool close_all_positions();
    // Always gets through: it does not use the command queue.
    void halt(std::string_view reason);
    bool prune_done_orders();

    const ScriptOrder* get_order(std::string_view client_order_id) const;
    const StringMap<ScriptOrder>& orders() const noexcept { return orders_; }
    // Null while the strategy has never held the instrument.
    const ScriptPosition* position(std::string_view instrument) const;
    const StringMap<ScriptPosition>& positions() const noexcept { return positions_; }

private:
    static constexpr int MAX_PER_POLL = 256;

    bool push(ScriptCommand& command);
    void apply(const ScriptMsg& msg, ScriptHandler& handler);
    void keep(const ScriptMsg& msg);

    std::shared_ptr<ScriptBridge> bridge_;
    std::string name_;
    uint64_t seen_epoch_{0};
    uint64_t next_id_{0};
    StringMap<ScriptOrder> orders_;
    StringMap<ScriptPosition> positions_;
};

} // namespace slick::trader

#pragma once

#include <slick-trader/strategy/polled_strategy.hpp>
#include <slick-trader/strategy/script/bridge.hpp>
#include <slick-trader/strategy/strategy_base.hpp>
#include <chrono>
#include <memory>
#include <string>
#include <vector>

namespace slick::trader {

// A strategy whose logic is a script on another thread. This is its half on the StrategyManager
// worker: an ordinary StrategyBase, so risk checks, order tracking, position booking, REST control,
// config updates, halts and auto-pause are the ones every strategy has. It passes market data
// and order events to the script through the ScriptBridge, and does what the script asks for,
// in poll(): the orders, the positions and the risk manager stay the worker's alone.
//
// The script's thread never touches an engine object. A script that stalls loses market data
// (quotes and books conflate, trades drop) and, once its order events fill a queue, is halted.
class ScriptStrategy : public StrategyBase, public IPolledStrategy {
public:
    static constexpr std::chrono::milliseconds DEFAULT_STOP_TIMEOUT{2000};

    ScriptStrategy(const std::string& name, const std::string& version,
                   std::shared_ptr<ScriptBridge> bridge, std::shared_ptr<IScriptHost> host);
    ~ScriptStrategy() override;

    std::vector<SubscriptionRequest> get_subscriptions() const override { return subscriptions_; }

    // How long a script has to return from on_stop() before the strategy cancels its orders itself.
    void set_stop_timeout(std::chrono::milliseconds timeout) noexcept { stop_timeout_ = timeout; }
    // Levels of each book a script is given: 1 to SCRIPT_MAX_BOOK_DEPTH.
    void set_book_depth(size_t depth) noexcept { book_depth_ = std::clamp<size_t>(depth, 1, SCRIPT_MAX_BOOK_DEPTH); }

    const ScriptBridge& bridge() const noexcept { return *bridge_; }
    const std::shared_ptr<IScriptHost>& host() const noexcept { return host_; }

    void on_trade(const TradeEvent& event) override;
    void on_quote(const QuoteEvent& event) override;
    void on_order_book(std::string_view instrument, const slick::orderbook::OrderBookL2& book) override;
    void on_instrument_definition(const InstrumentDefinitionEvent& event) override;
    void on_instrument_status(const InstrumentStatusEvent& event) override;
    // Only the worker, or the thread standing in for it, delivers these: that is how a producer is known.
    void on_order_ack(const OrderAckEvent& event) override;
    void on_order_fill(const OrderFillEvent& event) override;
    void on_order_cancel(const OrderCancelEvent& event) override;

    // IPolledStrategy
    bool poll() override;
    void drain() override;

protected:
    bool on_initialize() override;
    void on_config(const nlohmann::json& params) override;
    void on_start() override;
    void on_stop() override;
    void on_ack(const OrderAckEvent& event) override;
    void on_fill(const OrderFillEvent& event) override;
    void on_leg_fill(const OrderFillEvent& event) override;
    void on_reject(const OrderRejectEvent& event) override;
    void on_cancel(const OrderCancelEvent& event) override;

    std::string generate_order_id() override;

private:
    // The thread that fills the queues to the script: the worker, or the main thread when it is
    // stopped. A refusal from a thread of the web server's is not told to the script.
    static uintptr_t thread_token() noexcept;
    void note_producer() noexcept;
    bool is_producer() const noexcept;

    template <typename Fill>
    void push_control(Fill&& fill);
    template <typename Event>
    void forward_order_event(ScriptMsgType type, const Event& event, bool with_position);

    ScriptFeed* find_feed(std::string_view instrument) const;
    void snapshot_books();
    bool run_commands(int max);
    void execute(const ScriptCommand& command);
    void submit_from_script(const ScriptCommand& command);
    void close_all_gated();
    bool handle_fault();
    void cancel_all_after_timeout();
    void check_stop_deadline();
    void advance_epoch(bool running) noexcept;

    std::shared_ptr<ScriptBridge> bridge_;
    std::shared_ptr<IScriptHost> host_;
    std::vector<SubscriptionRequest> subscriptions_;
    StringMap<ScriptFeed*> feeds_;
    StringMap<BrokerId> brokers_;     // by instrument: where to close a position
    std::chrono::milliseconds stop_timeout_{DEFAULT_STOP_TIMEOUT};
    size_t book_depth_{SCRIPT_DEFAULT_BOOK_DEPTH};
    bool initialized_{false};

    std::atomic<uintptr_t> producer_{0};
    std::atomic<int64_t> stop_deadline_ns_{0};        // steady clock; 0 when no stop waits on the script
    uint64_t trades_dropped_logged_{0};
    size_t dirty_books_{0};
    std::atomic<bool> overflowed_{false};             // order events did not fit: halt, and tell nothing more
    std::atomic<bool> overflow_handled_{false};
    int64_t last_drop_log_ns_{0};
};

} // namespace slick::trader

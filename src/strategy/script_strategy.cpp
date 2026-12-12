#include <slick-trader/strategy/script/script_strategy.hpp>
#include <slick-trader/utils/time.hpp>
#include <slick/logger.hpp>
#include <cmath>
#include <cstdlib>
#include <thread>

namespace slick::trader {

namespace {

// The id a command from the script carries, for the one submit_order() running for it. Thread-local,
// so an order placed by the web server's thread at the same time takes an id of its own.
thread_local const std::string* pending_script_id = nullptr;

struct PendingIdScope {
    explicit PendingIdScope(const std::string& id) noexcept { pending_script_id = &id; }
    ~PendingIdScope() { pending_script_id = nullptr; }
};

constexpr int COMMANDS_PER_POLL = 64;
constexpr int MAX_CLOSE_SLICES = 256;
constexpr int64_t DROP_LOG_INTERVAL_NS = 1'000'000'000;

// Up to `depth` levels of one side, best first.
template <typename BookSide>
uint16_t copy_levels(const slick::orderbook::OrderBookL2& book, BookSide side, size_t depth, ScriptLevel* out) {
    const size_t count = std::min(depth, book.levelCount(side));
    for (size_t i = 0; i < count; ++i) {
        const auto* level = book.getLevelByIndex(side, static_cast<uint16_t>(i));
        out[i].price = static_cast<price_t>(level->price);
        out[i].quantity = static_cast<qty_t>(level->quantity);
    }
    return static_cast<uint16_t>(count);
}

} // namespace

ScriptStrategy::ScriptStrategy(const std::string& name, const std::string& version,
                               std::shared_ptr<ScriptBridge> bridge, std::shared_ptr<IScriptHost> host)
    : StrategyBase(name, version)
    , bridge_(std::move(bridge))
    , host_(std::move(host)) {}

ScriptStrategy::~ScriptStrategy() = default;

uintptr_t ScriptStrategy::thread_token() noexcept {
    static thread_local char marker;
    return reinterpret_cast<uintptr_t>(&marker);
}

void ScriptStrategy::note_producer() noexcept {
    const uintptr_t token = thread_token();
    if (producer_.load(std::memory_order_relaxed) != token) {
        producer_.store(token, std::memory_order_relaxed);
    }
}

bool ScriptStrategy::is_producer() const noexcept {
    return producer_.load(std::memory_order_relaxed) == thread_token();
}

// ---------------------------------------------------------------------------
// Lifecycle
// ---------------------------------------------------------------------------

bool ScriptStrategy::on_initialize() {
    if (get_config().is_object()) {
        const auto depth = get_config().value("book_depth", static_cast<int>(SCRIPT_DEFAULT_BOOK_DEPTH));
        set_book_depth(static_cast<size_t>(std::max(depth, 1)));
    }

    for (const auto& [instrument, position] : get_position_tracker()->get_all_positions(get_name())) {
        bridge_->initial_positions.push_back(to_script_position(position));
    }

    std::vector<SubscriptionRequest> subscriptions;
    if (!host_->initialize(get_config(), subscriptions)) {
        LOG_ERROR("ScriptStrategy {}: the script's on_initialize failed; it will not run", get_name());
        return false;
    }

    subscriptions_ = std::move(subscriptions);
    for (const auto& subscription : subscriptions_) {
        for (const auto& instrument : subscription.instruments) {
            brokers_.try_emplace(instrument, subscription.broker_id);
            if (!feeds_.contains(instrument)) {
                auto& feed = bridge_->feeds.emplace_back(std::make_unique<ScriptFeed>(instrument, subscription.broker_id));
                feeds_.emplace(instrument, feed.get());
            }
        }
    }

    note_producer();
    initialized_ = true;
    bridge_->ready.store(true, std::memory_order_release);
    return true;
}

// The first config reached the script through its initialize. Later ones are the script's to be told.
void ScriptStrategy::on_config(const nlohmann::json& params) {
    if (initialized_) {
        bridge_->post_config(params.dump());
    }
}

// The epoch is odd while running. start() and stop() may come from any thread, so it is moved by
// compare-and-swap and a start while running, or a stop while stopped, changes nothing.
void ScriptStrategy::advance_epoch(bool running) noexcept {
    uint64_t epoch = bridge_->run_epoch.load(std::memory_order_acquire);
    while (((epoch & 1) != 0) != running) {
        if (bridge_->run_epoch.compare_exchange_weak(epoch, epoch + 1, std::memory_order_acq_rel)) {
            return;
        }
    }
}

void ScriptStrategy::on_start() {
    overflowed_.store(false, std::memory_order_relaxed);
    overflow_handled_.store(false, std::memory_order_relaxed);
    advance_epoch(true);
}

void ScriptStrategy::on_stop() {
    advance_epoch(false);
    if (bridge_->ready.load(std::memory_order_acquire)) {
        stop_deadline_ns_.store(static_cast<int64_t>(get_timestamp_ns()) +
                                    std::chrono::duration_cast<std::chrono::nanoseconds>(stop_timeout_).count(),
                                std::memory_order_relaxed);
    }
}

// ---------------------------------------------------------------------------
// Worker to script
// ---------------------------------------------------------------------------

ScriptFeed* ScriptStrategy::find_feed(std::string_view instrument) const {
    const auto it = feeds_.find(instrument);
    return it != feeds_.end() ? it->second : nullptr;
}

void ScriptStrategy::on_quote(const QuoteEvent& event) {
    note_producer();
    ScriptFeed* feed = find_feed(event.instrument);
    if (feed == nullptr) {
        return;
    }
    ScriptQuote& quote = feed->quote.write_slot();
    copy_cstr(quote.instrument, feed->instrument);
    quote.broker_id = event.broker_id;
    quote.bid_price = event.bid_price;
    quote.bid_quantity = event.bid_quantity;
    quote.ask_price = event.ask_price;
    quote.ask_quantity = event.ask_quantity;
    quote.event_time_ns = event.event_time_ns;
    feed->quote.publish();
}

void ScriptStrategy::on_trade(const TradeEvent& event) {
    note_producer();
    if (find_feed(event.instrument) == nullptr) {
        return;
    }
    auto& queue = bridge_->trades;
    const uint64_t index = queue.try_reserve();
    if (index == slick::spsc_queue<TradeEvent>::invalid_index) {
        bridge_->trades_dropped.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    *queue[index] = event;
    queue.publish(index);
}

// Books change a level at a time: copying one per level would be a copy per update. It is marked,
// and poll() copies each marked book once, after the event that changed it.
void ScriptStrategy::on_order_book(std::string_view instrument, const slick::orderbook::OrderBookL2& book) {
    note_producer();
    ScriptFeed* feed = find_feed(instrument);
    if (feed == nullptr) {
        return;
    }
    feed->l2 = &book;
    if (!feed->book_dirty) {
        feed->book_dirty = true;
        ++dirty_books_;
    }
}

void ScriptStrategy::snapshot_books() {
    for (auto& feed : bridge_->feeds) {
        if (!feed->book_dirty) {
            continue;
        }
        feed->book_dirty = false;
        ScriptBook& out = feed->book.write_slot();
        copy_cstr(out.instrument, feed->instrument);
        out.event_time_ns = get_timestamp_ns();
        out.num_bids = copy_levels(*feed->l2, slick::orderbook::Side::Buy, book_depth_, out.bids);
        out.num_asks = copy_levels(*feed->l2, slick::orderbook::Side::Sell, book_depth_, out.asks);
        feed->book.publish();
    }
    dirty_books_ = 0;
}

// Fills the next slot of the order event queue. Dropped silently when it is not the worker (or the
// thread standing in for it) that is here, and the strategy is halted once the queue is full: an order
// event a script never hears of is a position or an order it is wrong about.
template <typename Fill>
void ScriptStrategy::push_control(Fill&& fill) {
    if (!is_producer()) {
        bridge_->control_refused.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (overflowed_.load(std::memory_order_relaxed)) {
        return;
    }
    auto& queue = bridge_->control;
    const uint64_t index = queue.try_reserve();
    if (index == slick::spsc_queue<ScriptMsg>::invalid_index) {
        overflowed_.store(true, std::memory_order_relaxed);
        return;
    }
    ScriptMsg& msg = *queue[index];
    msg.has_order = false;
    msg.has_position = false;
    fill(msg);
    queue.publish(index);
    bridge_->control_sent.fetch_add(1, std::memory_order_relaxed);
}

template <typename Event>
void ScriptStrategy::forward_order_event(ScriptMsgType type, const Event& event, bool with_position) {
    push_control([&](ScriptMsg& msg) {
        msg.set(type, event);
        const std::string_view client_id(event.client_order_id);
        const Order* order = client_id.empty() ? nullptr : get_order(std::string(client_id));
        if (order == nullptr && event.order_id[0] != '\0') {
            order = get_order_by_id(event.order_id);
        }
        if (order != nullptr) {
            msg.order = to_script_order(*order);
            msg.has_order = true;
        }
        if (with_position) {
            msg.position = to_script_position(get_position_tracker()->get_position(get_name(), event.instrument));
            msg.has_position = true;
        }
    });
}

void ScriptStrategy::on_order_ack(const OrderAckEvent& event) {
    bridge_->acks_seen.fetch_add(1, std::memory_order_relaxed);
    note_producer();
    StrategyBase::on_order_ack(event);
}

void ScriptStrategy::on_order_fill(const OrderFillEvent& event) {
    note_producer();
    StrategyBase::on_order_fill(event);
}

void ScriptStrategy::on_order_cancel(const OrderCancelEvent& event) {
    note_producer();
    StrategyBase::on_order_cancel(event);
}

void ScriptStrategy::on_ack(const OrderAckEvent& event) {
    forward_order_event(ScriptMsgType::ACK, event, false);
}

void ScriptStrategy::on_fill(const OrderFillEvent& event) {
    forward_order_event(ScriptMsgType::FILL, event, true);
}

void ScriptStrategy::on_leg_fill(const OrderFillEvent& event) {
    forward_order_event(ScriptMsgType::LEG_FILL, event, true);
}

void ScriptStrategy::on_reject(const OrderRejectEvent& event) {
    forward_order_event(ScriptMsgType::REJECT, event, false);
}

void ScriptStrategy::on_cancel(const OrderCancelEvent& event) {
    forward_order_event(ScriptMsgType::CANCEL, event, false);
}

void ScriptStrategy::on_instrument_definition(const InstrumentDefinitionEvent& event) {
    note_producer();
    if (find_feed(event.instrument) != nullptr) {
        push_control([&](ScriptMsg& msg) { msg.set(ScriptMsgType::DEFINITION, event); });
    }
}

void ScriptStrategy::on_instrument_status(const InstrumentStatusEvent& event) {
    note_producer();
    if (find_feed(event.instrument) != nullptr) {
        push_control([&](ScriptMsg& msg) { msg.set(ScriptMsgType::STATUS, event); });
    }
}

// ---------------------------------------------------------------------------
// Script to worker
// ---------------------------------------------------------------------------

std::string ScriptStrategy::generate_order_id() {
    return pending_script_id != nullptr ? *pending_script_id : StrategyBase::generate_order_id();
}

bool ScriptStrategy::poll() {
    note_producer();
    bool busy = run_commands(COMMANDS_PER_POLL);
    busy |= handle_fault();

    if (dirty_books_ != 0) {
        snapshot_books();
        busy = true;
    }

    check_stop_deadline();

    if (overflowed_.load(std::memory_order_relaxed) && !overflow_handled_.exchange(true, std::memory_order_relaxed)) {
        LOG_ERROR("ScriptStrategy {}: its script did not keep up with order events: halting it and cancelling its orders",
                  get_name());
        get_risk_manager()->halt_strategy(get_name(), "Script fell behind order events");
        cancel_all_orders();
        stop();
        busy = true;
    }

    const uint64_t dropped = bridge_->trades_dropped.load(std::memory_order_relaxed);
    if (dropped != trades_dropped_logged_) {
        const auto now = static_cast<int64_t>(get_timestamp_ns());
        if (now - last_drop_log_ns_ >= DROP_LOG_INTERVAL_NS) {
            LOG_WARN("ScriptStrategy {}: its script fell behind: {} trade(s) dropped so far", get_name(), dropped);
            trades_dropped_logged_ = dropped;
            last_drop_log_ns_ = now;
        }
    }
    return busy;
}

bool ScriptStrategy::run_commands(int max) {
    auto& queue = bridge_->commands;
    bool did = false;
    for (int i = 0; i < max; ++i) {
        const ScriptCommand* command = queue.read();
        if (command == nullptr) {
            break;
        }
        execute(*command);
        did = true;
    }
    return did;
}

void ScriptStrategy::execute(const ScriptCommand& command) {
    switch (command.type) {
        case ScriptCmdType::SUBMIT:
            submit_from_script(command);
            break;
        case ScriptCmdType::MODIFY: {
            const Order* order = get_order(command.client_order_id);
            if (order == nullptr || order->order_id.empty() || !(order->is_open() || order->status == OrderStatus::PENDING_MODIFY)) {
                // Nothing to modify at a broker until its ack has come, or once it is done.
                LOG_WARN("ScriptStrategy {}: modify of {} dropped: no acknowledged order", get_name(), command.client_order_id);
                break;
            }
            modify_order(std::string(command.client_order_id),
                         command.price == NULL_PRICE ? order->price : command.price,
                         command.qty == 0 ? order->qty : command.qty);
            break;
        }
        case ScriptCmdType::CANCEL: {
            const Order* order = get_order(command.client_order_id);
            if (order == nullptr || order->order_id.empty() ||
                !(order->is_open() || order->status == OrderStatus::PENDING_MODIFY)) {
                LOG_DEBUG("ScriptStrategy {}: cancel of {} dropped: not a working order", get_name(), command.client_order_id);
                break;
            }
            cancel_order(order->order_id, order->client_order_id);
            break;
        }
        case ScriptCmdType::CANCEL_ALL:
            cancel_all_orders();
            break;
        case ScriptCmdType::CLOSE_ALL:
            close_all_gated();
            break;
        case ScriptCmdType::PRUNE:
            prune_done_orders();
            break;
    }
}

void ScriptStrategy::submit_from_script(const ScriptCommand& command) {
    const std::string id(command.client_order_id);
    const std::string_view instrument(command.instrument);

    // Issued before a stop, it would otherwise go out after one: refused, and the script told. So is
    // one issued while stopped (an even epoch): market data still reaches a stopped script.
    const uint64_t run_epoch = bridge_->run_epoch.load(std::memory_order_acquire);
    if (command.epoch != run_epoch || (run_epoch & 1) == 0) {
        OrderRejectEvent reject;
        reject.timestamp_ns = get_timestamp_ns();
        reject.broker_id = command.broker_id;
        reject.set_instrument(instrument);
        reject.set_client_order_id(id);
        reject.set_reason("Strategy stopped");
        on_order_reject(reject);
        return;
    }

    brokers_.insert_or_assign(std::string(instrument), command.broker_id);
    PendingIdScope scope(id);
    std::string refusal;   // a refusal already reached the script, as a reject, through on_order_reject()
    submit_order(instrument, command.broker_id, command.side, command.qty, command.order_type, command.price,
                 command.time_in_force, command.post_only, &refusal);
}

// What StrategyBase::close_all_positions() does, through the risk manager: cancel everything, then an
// aggressive IOC limit per position, 10% through the mark, in slices that fit max_order_value. It stops at
// the first one refused, and the script hears of it as a reject.
void ScriptStrategy::close_all_gated() {
    cancel_all_orders();

    const auto limits = get_risk_manager()->get_limits(get_name());
    for (const auto& [instrument, position] : get_position_tracker()->get_all_positions(get_name())) {
        if (position.is_flat()) {
            continue;
        }
        const auto broker = brokers_.find(instrument);
        if (broker == brokers_.end()) {
            LOG_WARN("ScriptStrategy {}: cannot close {}: no broker known for it", get_name(), instrument);
            continue;
        }

        const price_t reference = get_pnl_calculator()->has_mark_price(instrument)
                                      ? get_pnl_calculator()->get_mark_price(instrument)
                                      : position.avg_price;
        const double through = from_price_t(reference) * (position.is_long() ? 0.90 : 1.10);
        const price_t price = to_price_t(through);
        const Side side = position.is_long() ? Side::SELL : Side::BUY;
        qty_t remaining = std::abs(position.quantity);

        // The most one order may be worth, in units of the instrument.
        const double unit_value = std::abs(through) * position.multiplier;
        const double max_value = from_price_t(limits.get_instrument_limits(instrument).max_order_value);
        qty_t slice = unit_value > 0.0 ? static_cast<qty_t>(std::floor(max_value / unit_value * QTY_SCALE)) : remaining;
        if (slice <= 0) {
            slice = remaining;   // one order, for the risk manager to refuse
        }

        LOG_WARN("ScriptStrategy {}: closing {} qty={} limit@{}", get_name(), instrument,
                 from_qty_t(remaining), from_price_t(price));
        for (int i = 0; i < MAX_CLOSE_SLICES && remaining > 0; ++i) {
            const qty_t quantity = std::min(slice, remaining);
            std::string refusal;
            if (submit_order(instrument, broker->second, side, quantity, OrderType::LIMIT, price, TimeInForce::IOC,
                             false, &refusal).empty()) {
                break;
            }
            remaining -= quantity;
        }
    }
}

// The script failed: halt the strategy and pull its orders. Whether the command queue has room does not matter.
bool ScriptStrategy::handle_fault() {
    if (bridge_->fault.load(std::memory_order_relaxed) == nullptr) {
        return false;
    }
    const auto text = bridge_->take_fault();
    if (!text) {
        return false;
    }
    const std::string reason = text->empty() ? "Script failed" : *text;
    LOG_ERROR("ScriptStrategy {}: halted: {}", get_name(), reason);
    get_risk_manager()->halt_strategy(get_name(), reason);
    cancel_all_orders();
    stop();
    return true;
}

// ---------------------------------------------------------------------------
// Stopping
// ---------------------------------------------------------------------------

void ScriptStrategy::cancel_all_after_timeout() {
    LOG_ERROR("ScriptStrategy {}: its script did not return from on_stop in {} ms: cancelling its orders here",
              get_name(), stop_timeout_.count());
    cancel_all_orders();
}

// A stop never blocks the worker: the script's own cancels come through poll(). One that has not
// returned from on_stop by the deadline is not waited for.
void ScriptStrategy::check_stop_deadline() {
    const int64_t deadline = stop_deadline_ns_.load(std::memory_order_relaxed);
    if (deadline == 0) {
        return;
    }
    if (bridge_->script_epoch.load(std::memory_order_acquire) == bridge_->run_epoch.load(std::memory_order_acquire)) {
        stop_deadline_ns_.store(0, std::memory_order_relaxed);
        return;
    }
    if (static_cast<int64_t>(get_timestamp_ns()) >= deadline) {
        stop_deadline_ns_.store(0, std::memory_order_relaxed);
        cancel_all_after_timeout();
    }
}

void ScriptStrategy::drain() {
    note_producer();
    stop_deadline_ns_.store(0, std::memory_order_relaxed);
    if (!bridge_->ready.load(std::memory_order_acquire)) {
        return;
    }

    // The worker is joined: the script's cancels from on_stop have nobody to run them but this.
    const auto deadline = std::chrono::steady_clock::now() + stop_timeout_;
    while (bridge_->script_epoch.load(std::memory_order_acquire) != bridge_->run_epoch.load(std::memory_order_acquire)) {
        run_commands(COMMANDS_PER_POLL);
        if (std::chrono::steady_clock::now() >= deadline) {
            break;
        }
        std::this_thread::yield();
    }
    run_commands(static_cast<int>(ScriptBridge::COMMAND_CAPACITY));
    handle_fault();

    if (bridge_->script_epoch.load(std::memory_order_acquire) != bridge_->run_epoch.load(std::memory_order_acquire)) {
        cancel_all_after_timeout();
    }
}

} // namespace slick::trader

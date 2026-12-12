#include <slick-trader/strategy/script/script_context.hpp>
#include <slick-trader/utils/time.hpp>
#include <slick/logger.hpp>

namespace slick::trader {

ScriptContext::ScriptContext(std::shared_ptr<ScriptBridge> bridge, std::string name)
    : bridge_(std::move(bridge))
    , name_(std::move(name)) {}

void ScriptContext::load_initial_positions() {
    for (const auto& position : bridge_->initial_positions) {
        positions_[position.instrument] = position;
    }
}

bool ScriptContext::push(ScriptCommand& command) {
    command.epoch = seen_epoch_;
    auto& queue = bridge_->commands;
    const uint64_t index = queue.try_reserve();
    if (index == slick::spsc_queue<ScriptCommand>::invalid_index) {
        return false;
    }
    *queue[index] = command;
    queue.publish(index);
    return true;
}

std::string ScriptContext::submit_order(std::string_view instrument, BrokerId broker, Side side, qty_t quantity,
                                        OrderType type, price_t price, TimeInForce tif, bool post_only) {
    // "<name>_" is what ties the order's events back to this strategy.
    std::string id = name_ + "_" + std::to_string(get_timestamp_ns()) + "p" + std::to_string(next_id_++);

    ScriptCommand command;
    command.type = ScriptCmdType::SUBMIT;
    command.broker_id = broker;
    command.side = side;
    command.order_type = type;
    command.time_in_force = tif;
    command.post_only = post_only;
    command.price = price;
    command.qty = quantity;
    copy_cstr(command.client_order_id, id);
    copy_cstr(command.instrument, instrument);
    if (!push(command)) {
        return {};
    }

    // Seen at once, as the strategy does its own: the worker's snapshots replace it.
    ScriptOrder order;
    copy_cstr(order.client_order_id, id);
    copy_cstr(order.instrument, instrument);
    order.broker_id = broker;
    order.side = side;
    order.type = type;
    order.time_in_force = tif;
    order.post_only = post_only;
    order.price = price;
    order.qty = quantity;
    order.remaining_qty = quantity;
    order.created_time = order.last_update_time = get_timestamp_ns();
    orders_[id] = order;
    return id;
}

bool ScriptContext::modify_order(std::string_view client_order_id, price_t price, qty_t quantity) {
    ScriptCommand command;
    command.type = ScriptCmdType::MODIFY;
    command.price = price;
    command.qty = quantity;
    copy_cstr(command.client_order_id, client_order_id);
    return push(command);
}

bool ScriptContext::cancel_order(std::string_view client_order_id) {
    ScriptCommand command;
    command.type = ScriptCmdType::CANCEL;
    copy_cstr(command.client_order_id, client_order_id);
    return push(command);
}

bool ScriptContext::cancel_all_orders() {
    ScriptCommand command;
    command.type = ScriptCmdType::CANCEL_ALL;
    return push(command);
}

bool ScriptContext::close_all_positions() {
    ScriptCommand command;
    command.type = ScriptCmdType::CLOSE_ALL;
    return push(command);
}

void ScriptContext::halt(std::string_view reason) {
    bridge_->post_fault(std::string(reason));
}

bool ScriptContext::prune_done_orders() {
    ScriptCommand command;
    command.type = ScriptCmdType::PRUNE;
    if (!push(command)) {
        return false;
    }
    std::erase_if(orders_, [](const auto& entry) { return entry.second.is_done(); });
    return true;
}

const ScriptOrder* ScriptContext::get_order(std::string_view client_order_id) const {
    const auto it = orders_.find(client_order_id);
    return it != orders_.end() ? &it->second : nullptr;
}

const ScriptPosition* ScriptContext::position(std::string_view instrument) const {
    const auto it = positions_.find(instrument);
    return it != positions_.end() ? &it->second : nullptr;
}

// Takes into the script's view what the event did to the strategy's own.
void ScriptContext::keep(const ScriptMsg& msg) {
    if (msg.has_order) {
        orders_[msg.order.client_order_id] = msg.order;
    }
    if (msg.has_position) {
        positions_[msg.position.instrument] = msg.position;
    }
}

void ScriptContext::apply(const ScriptMsg& msg, ScriptHandler& handler) {
    keep(msg);
    switch (msg.type) {
        case ScriptMsgType::ACK:
            handler.on_ack(msg);
            break;
        case ScriptMsgType::FILL:
            handler.on_fill(msg);
            break;
        case ScriptMsgType::LEG_FILL:
            handler.on_leg_fill(msg);
            break;
        case ScriptMsgType::REJECT: {
            // One refused before it left the engine is in no order map but the script's.
            if (!msg.has_order) {
                const auto event = msg.get<OrderRejectEvent>();
                if (const auto it = orders_.find(std::string_view(event.client_order_id)); it != orders_.end()) {
                    it->second.status = OrderStatus::REJECTED;
                    it->second.last_update_time = event.timestamp_ns;
                }
            }
            handler.on_reject(msg);
            break;
        }
        case ScriptMsgType::CANCEL:
            handler.on_cancel(msg);
            break;
        case ScriptMsgType::DEFINITION:
            handler.on_definition(msg.get<InstrumentDefinitionEvent>());
            break;
        case ScriptMsgType::STATUS:
            handler.on_status(msg.get<InstrumentStatusEvent>());
            break;
    }
}

bool ScriptContext::poll(ScriptHandler& handler) {
    if (!bridge_->ready.load(std::memory_order_acquire)) {
        return false;
    }
    bool busy = false;

    // Each start and stop in turn, so a stop and start between two polls is both told. Commands the
    // callback sends carry that epoch: after a later stop, the worker refuses its orders.
    const uint64_t epoch = bridge_->run_epoch.load(std::memory_order_acquire);
    while (seen_epoch_ != epoch) {
        ++seen_epoch_;
        if (is_running()) {
            handler.on_start();
        } else {
            handler.on_stop();
        }
        bridge_->script_epoch.store(seen_epoch_, std::memory_order_release);
        busy = true;
    }

    if (bridge_->config.load(std::memory_order_relaxed) != nullptr) {
        if (const auto text = bridge_->take_config()) {
            const auto params = nlohmann::json::parse(*text, nullptr, false);
            if (params.is_object()) {
                handler.on_config(params);
            } else {
                LOG_ERROR("ScriptContext: {}: unparsable config update dropped", name_);
            }
            busy = true;
        }
    }

    auto& control = bridge_->control;
    for (int i = 0; i < MAX_PER_POLL; ++i) {
        const ScriptMsg* msg = control.read();
        if (msg == nullptr) {
            break;
        }
        bridge_->control_taken.fetch_add(1, std::memory_order_relaxed);
        apply(*msg, handler);
        busy = true;
    }

    auto& trades = bridge_->trades;
    for (int i = 0; i < MAX_PER_POLL; ++i) {
        const TradeEvent* trade = trades.read();
        if (trade == nullptr) {
            break;
        }
        handler.on_trade(*trade);
        busy = true;
    }

    for (auto& feed : bridge_->feeds) {
        if (feed->quote.update()) {
            handler.on_quote(feed->quote.read_slot());
            busy = true;
        }
        if (feed->book.update()) {
            handler.on_book(feed->book.read_slot());
            busy = true;
        }
    }
    return busy;
}

} // namespace slick::trader

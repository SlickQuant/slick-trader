#pragma once

// What a script's `self` can do, as the Python side sees it. One thread uses it: the Python thread.

#include "python_types.hpp"
#include <slick-trader/strategy/script/script_context.hpp>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace slick::trader::python {

class ScriptApi {
public:
    explicit ScriptApi(ScriptContext& context) : context_(&context) {}

    // Orders. A command the worker has no room for raises RuntimeError.
    std::string submit_order(const std::string& instrument, const std::string& broker, Side side, double quantity,
                             std::optional<double> price, OrderType type, TimeInForce tif, bool post_only);
    void modify_order(const std::string& client_order_id, std::optional<double> price, std::optional<double> quantity);
    void cancel_order(const std::string& client_order_id);
    void cancel_all_orders();
    void close_all_positions();
    void halt(const std::string& reason);
    void prune_done_orders();

    std::optional<PyOrder> get_order(const std::string& client_order_id) const;
    std::vector<PyOrder> get_orders() const;
    std::vector<PyOrder> get_open_orders() const;
    PyPosition position(const std::string& instrument) const;
    std::vector<PyPosition> positions() const;

    bool is_running() const noexcept { return context_->is_running(); }
    // UTC nanoseconds since the epoch, from the system clock.
    static uint64_t now() noexcept {
        return static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch())
                .count());
    }
    void log(const std::string& level, const std::string& message) const;

private:
    ScriptContext* context_;
};

} // namespace slick::trader::python

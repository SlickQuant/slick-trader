// The `slick_trader` module a script imports. The classes are plain data (a quote, an order, an event);
// the Strategy base is Python, so a subclass need not call super().__init__() and what `self` can do
// is a thin layer over one ScriptApi.

#include "script_api.hpp"
#include <pybind11/embed.h>
#include <pybind11/eval.h>
#include <slick/logger.hpp>
#include <cmath>
#include <stdexcept>

namespace py = pybind11;

namespace slick::trader::python {

namespace {

// Prices and quantities are 1e-8 fixed point in an int64: beyond this they would not fit.
constexpr double MAX_VALUE = 9.0e10;

double finite(double value, const char* what) {
    if (!std::isfinite(value)) {
        throw py::value_error(std::string(what) + " must be a finite number");
    }
    if (std::abs(value) > MAX_VALUE) {
        throw py::value_error(std::string(what) + " is out of range");
    }
    return value;
}

void sent(bool ok) {
    if (!ok) {
        throw std::runtime_error("the strategy's command queue is full: the engine has not taken the last commands");
    }
}

template <typename Out, typename In, typename Make>
std::vector<Out> collect(const StringMap<In>& map, Make&& make, bool open_only) {
    std::vector<Out> out;
    out.reserve(map.size());
    for (const auto& [id, item] : map) {
        if (!open_only || item.is_open()) {
            out.push_back(make(item));
        }
    }
    return out;
}

} // namespace

std::string ScriptApi::submit_order(const std::string& instrument, const std::string& broker, Side side,
                                    double quantity, std::optional<double> price, OrderType type, TimeInForce tif,
                                    bool post_only) {
    if (instrument.empty() || instrument.size() >= MAX_INSTRUMENT_LENGTH) {
        throw py::value_error("instrument must be 1 to " + std::to_string(MAX_INSTRUMENT_LENGTH - 1) + " characters");
    }
    const BrokerId broker_id = to_broker_id(broker);
    if (broker_id == BrokerId::UNKNOWN) {
        throw py::value_error("unknown broker '" + broker + "'");
    }
    if (side != BUY && side != SELL) {
        throw py::value_error("side must be BUY or SELL");
    }
    if (type != OrderType::MARKET && type != OrderType::LIMIT) {
        throw py::value_error("order_type must be MARKET or LIMIT");
    }
    if (finite(quantity, "quantity") <= 0.0) {
        throw py::value_error("quantity must be positive");
    }
    price_t limit_price = NULL_PRICE;
    if (type == OrderType::LIMIT) {
        if (!price) {
            throw py::value_error("a LIMIT order needs a price");
        }
        if (finite(*price, "price") <= 0.0) {
            throw py::value_error("price must be positive");
        }
        limit_price = to_price_t(*price);
    }
    auto id = context_->submit_order(instrument, broker_id, side, to_qty_t(quantity), type, limit_price, tif, post_only);
    sent(!id.empty());
    return id;
}

void ScriptApi::modify_order(const std::string& client_order_id, std::optional<double> price,
                             std::optional<double> quantity) {
    if (!price && !quantity) {
        throw py::value_error("modify_order needs a price or a quantity");
    }
    const price_t new_price = price ? to_price_t(finite(*price, "price")) : NULL_PRICE;
    const qty_t new_quantity = quantity ? to_qty_t(finite(*quantity, "quantity")) : 0;
    if ((price && *price <= 0.0) || (quantity && *quantity <= 0.0)) {
        throw py::value_error("price and quantity must be positive");
    }
    sent(context_->modify_order(client_order_id, new_price, new_quantity));
}

void ScriptApi::cancel_order(const std::string& client_order_id) {
    sent(context_->cancel_order(client_order_id));
}

void ScriptApi::cancel_all_orders() {
    sent(context_->cancel_all_orders());
}

void ScriptApi::close_all_positions() {
    sent(context_->close_all_positions());
}

void ScriptApi::halt(const std::string& reason) {
    context_->halt(reason);
}

void ScriptApi::prune_done_orders() {
    sent(context_->prune_done_orders());
}

std::optional<PyOrder> ScriptApi::get_order(const std::string& client_order_id) const {
    if (const auto* order = context_->get_order(client_order_id)) {
        return make_order(*order);
    }
    return std::nullopt;
}

std::vector<PyOrder> ScriptApi::get_orders() const {
    return collect<PyOrder>(context_->orders(), make_order, false);
}

std::vector<PyOrder> ScriptApi::get_open_orders() const {
    return collect<PyOrder>(context_->orders(), make_order, true);
}

// A position never held is a flat one.
PyPosition ScriptApi::position(const std::string& instrument) const {
    if (const auto* position = context_->position(instrument)) {
        return make_position(*position);
    }
    PyPosition flat;
    flat.instrument = instrument;
    return flat;
}

std::vector<PyPosition> ScriptApi::positions() const {
    std::vector<PyPosition> out;
    for (const auto& [instrument, position] : context_->positions()) {
        out.push_back(make_position(position));
    }
    return out;
}

void ScriptApi::log(const std::string& level, const std::string& message) const {
    const auto& name = context_->name();
    if (level == "error") {
        LOG_ERROR("[{}] {}", name, message);
    } else if (level == "warning" || level == "warn") {
        LOG_WARN("[{}] {}", name, message);
    } else if (level == "debug") {
        LOG_DEBUG("[{}] {}", name, message);
    } else {
        LOG_INFO("[{}] {}", name, message);
    }
}

namespace {

// The Python half of Strategy. Run in the module's namespace, after the enums and classes are in it.
constexpr const char* STRATEGY_SOURCE = R"PY(
class Strategy:
    """Subclass it, set the class attributes `name` and `version`, override the callbacks you need."""
    name = ""
    version = "1.0.0"
    _ctx = None
    _params = {}

    def get_subscriptions(self):
        return []

    def on_config(self, params): pass
    def on_initialize(self): pass
    def on_start(self): pass
    def on_stop(self): pass
    def on_shutdown(self): pass
    def on_trade(self, trade): pass
    def on_quote(self, quote): pass
    def on_order_book(self, book): pass
    def on_instrument_definition(self, definition): pass
    def on_instrument_status(self, status): pass
    def on_ack(self, event): pass
    def on_fill(self, event): pass
    def on_leg_fill(self, event): pass
    def on_reject(self, event): pass
    def on_cancel(self, event): pass

    @property
    def is_running(self):
        return self._ctx.is_running()

    @property
    def config(self):
        return self._params

    def get_parameter(self, key, default=None):
        return self._params.get(key, default)

    def submit_order(self, instrument, broker, side, quantity, price=None, order_type=None,
                     time_in_force=GTC, post_only=False):
        if order_type is None:
            order_type = LIMIT if price is not None else MARKET
        return self._ctx.submit_order(instrument, broker, side, quantity, price, order_type, time_in_force, post_only)

    def modify_order(self, client_order_id, price=None, quantity=None):
        self._ctx.modify_order(client_order_id, price, quantity)

    def cancel_order(self, client_order_id):
        self._ctx.cancel_order(client_order_id)

    def cancel_all_orders(self):
        self._ctx.cancel_all_orders()

    def close_all_positions(self):
        self._ctx.close_all_positions()

    def halt(self, reason="halted by the script"):
        self._ctx.halt(str(reason))

    def prune_done_orders(self):
        self._ctx.prune_done_orders()

    def get_order(self, client_order_id):
        return self._ctx.get_order(client_order_id)

    def get_orders(self):
        return self._ctx.get_orders()

    def get_open_orders(self):
        return self._ctx.get_open_orders()

    def position(self, instrument):
        return self._ctx.position(instrument)

    def positions(self):
        return self._ctx.positions()

    def log(self, message, level="info"):
        self._ctx.log(level, str(message))

    def now(self):
        """UTC nanoseconds since the epoch."""
        return self._ctx.now()
)PY";

} // namespace

} // namespace slick::trader::python

PYBIND11_EMBEDDED_MODULE(slick_trader, m) {
    using namespace slick::trader;
    using namespace slick::trader::python;

    m.doc() = "Strategies in Python for slick-trader";

    py::enum_<Side>(m, "Side").value("BUY", BUY).value("SELL", SELL).value("UNKNOWN", Side::UNKNOWN).export_values();
    py::enum_<OrderType>(m, "OrderType").value("MARKET", OrderType::MARKET).value("LIMIT", OrderType::LIMIT).export_values();
    py::enum_<TimeInForce>(m, "TimeInForce")
        .value("GTC", TimeInForce::GTC)
        .value("IOC", TimeInForce::IOC)
        .value("FOK", TimeInForce::FOK)
        .value("GTD", TimeInForce::GTD)
        .value("DAY", TimeInForce::DAY)
        .export_values();
    py::enum_<OrderStatus>(m, "OrderStatus")
        .value("PENDING_NEW", OrderStatus::PENDING_NEW)
        .value("PENDING_MODIFY", OrderStatus::PENDING_MODIFY)
        .value("PENDING_CANCEL", OrderStatus::PENDING_CANCEL)
        .value("ACKNOWLEDGED", OrderStatus::ACKNOWLEDGED)
        .value("PARTIALLY_FILLED", OrderStatus::PARTIALLY_FILLED)
        .value("FILLED", OrderStatus::FILLED)
        .value("CANCELLED", OrderStatus::CANCELLED)
        .value("REJECTED", OrderStatus::REJECTED)
        .export_values();
    py::enum_<PySubscriptionType>(m, "SubscriptionType")
        .value("TRADE", PySubscriptionType::TRADE)
        .value("QUOTE", PySubscriptionType::QUOTE)
        .value("LEVEL2", PySubscriptionType::LEVEL2)
        .value("ORDER_BOOK", PySubscriptionType::ORDER_BOOK)
        .export_values();

    py::class_<PySubscription>(m, "Subscription")
        .def(py::init([](std::string broker, PySubscriptionType type, std::vector<std::string> instruments, int depth) {
                 return PySubscription{std::move(broker), type, std::move(instruments), depth};
             }),
             py::arg("broker"), py::arg("type"), py::arg("instruments"), py::arg("depth") = 10)
        .def_readonly("broker", &PySubscription::broker)
        .def_readonly("type", &PySubscription::type)
        .def_readonly("instruments", &PySubscription::instruments)
        .def_readonly("depth", &PySubscription::depth);

    py::class_<PyQuote>(m, "Quote")
        .def_readonly("instrument", &PyQuote::instrument)
        .def_readonly("broker", &PyQuote::broker)
        .def_readonly("bid_price", &PyQuote::bid_price)
        .def_readonly("ask_price", &PyQuote::ask_price)
        .def_readonly("bid_quantity", &PyQuote::bid_quantity)
        .def_readonly("ask_quantity", &PyQuote::ask_quantity)
        .def_readonly("time_ns", &PyQuote::time_ns);

    py::class_<PyTrade>(m, "Trade")
        .def_readonly("instrument", &PyTrade::instrument)
        .def_readonly("broker", &PyTrade::broker)
        .def_readonly("price", &PyTrade::price)
        .def_readonly("quantity", &PyTrade::quantity)
        .def_readonly("side", &PyTrade::side)
        .def_readonly("is_buyer_maker", &PyTrade::is_buyer_maker)
        .def_readonly("trade_id", &PyTrade::trade_id)
        .def_readonly("time_ns", &PyTrade::time_ns);

    py::class_<PyBook>(m, "Book")
        .def_readonly("instrument", &PyBook::instrument)
        .def_readonly("bids", &PyBook::bids)
        .def_readonly("asks", &PyBook::asks)
        .def_readonly("time_ns", &PyBook::time_ns);

    py::class_<PyOrder>(m, "Order")
        .def_readonly("client_order_id", &PyOrder::client_order_id)
        .def_readonly("order_id", &PyOrder::order_id)
        .def_readonly("instrument", &PyOrder::instrument)
        .def_readonly("broker", &PyOrder::broker)
        .def_readonly("side", &PyOrder::side)
        .def_readonly("type", &PyOrder::type)
        .def_readonly("time_in_force", &PyOrder::time_in_force)
        .def_readonly("status", &PyOrder::status)
        .def_readonly("post_only", &PyOrder::post_only)
        .def_readonly("price", &PyOrder::price)
        .def_readonly("stop_price", &PyOrder::stop_price)
        .def_readonly("avg_fill_price", &PyOrder::avg_fill_price)
        .def_readonly("quantity", &PyOrder::quantity)
        .def_readonly("filled_quantity", &PyOrder::filled_quantity)
        .def_readonly("remaining_quantity", &PyOrder::remaining_quantity)
        .def_readonly("created_time_ns", &PyOrder::created_time_ns)
        .def_readonly("updated_time_ns", &PyOrder::updated_time_ns)
        .def_property_readonly("is_open", &PyOrder::is_open)
        .def_property_readonly("is_done", &PyOrder::is_done);

    py::class_<PyPosition>(m, "Position")
        .def_readonly("instrument", &PyPosition::instrument)
        .def_readonly("quantity", &PyPosition::quantity)
        .def_readonly("avg_price", &PyPosition::avg_price)
        .def_readonly("realized_pnl", &PyPosition::realized_pnl)
        .def_readonly("realized_fees", &PyPosition::realized_fees)
        .def_readonly("open_fees", &PyPosition::open_fees)
        .def_readonly("multiplier", &PyPosition::multiplier);

    py::class_<PyOrderEvent>(m, "OrderEvent")
        .def_readonly("client_order_id", &PyOrderEvent::client_order_id)
        .def_readonly("order_id", &PyOrderEvent::order_id)
        .def_readonly("instrument", &PyOrderEvent::instrument)
        .def_readonly("broker", &PyOrderEvent::broker)
        .def_readonly("side", &PyOrderEvent::side)
        .def_readonly("price", &PyOrderEvent::price)
        .def_readonly("quantity", &PyOrderEvent::quantity)
        .def_readonly("fill_id", &PyOrderEvent::fill_id)
        .def_readonly("fill_price", &PyOrderEvent::fill_price)
        .def_readonly("fill_quantity", &PyOrderEvent::fill_quantity)
        .def_readonly("remaining_quantity", &PyOrderEvent::remaining_quantity)
        .def_readonly("fee", &PyOrderEvent::fee)
        .def_readonly("reason", &PyOrderEvent::reason)
        .def_readonly("time_ns", &PyOrderEvent::time_ns)
        .def_readonly("order", &PyOrderEvent::order)
        .def_readonly("position", &PyOrderEvent::position);

    py::class_<PyInstrumentDefinition>(m, "InstrumentDefinition")
        .def_readonly("instrument", &PyInstrumentDefinition::instrument)
        .def_readonly("broker", &PyInstrumentDefinition::broker)
        .def_readonly("currency", &PyInstrumentDefinition::currency)
        .def_readonly("tick_size", &PyInstrumentDefinition::tick_size)
        .def_readonly("contract_multiplier", &PyInstrumentDefinition::contract_multiplier)
        .def_readonly("min_quantity", &PyInstrumentDefinition::min_quantity)
        .def_readonly("max_quantity", &PyInstrumentDefinition::max_quantity)
        .def_readonly("quantity_increment", &PyInstrumentDefinition::quantity_increment);

    py::class_<PyInstrumentStatus>(m, "InstrumentStatus")
        .def_readonly("instrument", &PyInstrumentStatus::instrument)
        .def_readonly("broker", &PyInstrumentStatus::broker)
        .def_readonly("status", &PyInstrumentStatus::status)
        .def_readonly("reason", &PyInstrumentStatus::reason)
        .def_readonly("cancel_allowed", &PyInstrumentStatus::cancel_allowed);

    py::class_<ScriptApi>(m, "_Context")
        .def("submit_order", &ScriptApi::submit_order)
        .def("modify_order", &ScriptApi::modify_order)
        .def("cancel_order", &ScriptApi::cancel_order)
        .def("cancel_all_orders", &ScriptApi::cancel_all_orders)
        .def("close_all_positions", &ScriptApi::close_all_positions)
        .def("halt", &ScriptApi::halt)
        .def("prune_done_orders", &ScriptApi::prune_done_orders)
        .def("get_order", &ScriptApi::get_order)
        .def("get_orders", &ScriptApi::get_orders)
        .def("get_open_orders", &ScriptApi::get_open_orders)
        .def("position", &ScriptApi::position)
        .def("positions", &ScriptApi::positions)
        .def("is_running", &ScriptApi::is_running)
        .def("now", &ScriptApi::now)
        .def("log", &ScriptApi::log);

    py::exec(STRATEGY_SOURCE, m.attr("__dict__"));
}

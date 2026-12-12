// Python strategies through the real module: slick_trader_python is loaded by StrategyManager as
// the engine would, and a script runs on the module's Python thread. What the scripts do is seen
// from the engine's side: orders on the request queue, halts in the risk manager, and a trace file
// the probe script writes.

#include <gtest/gtest.h>

#include "script_test_support.hpp"
#include "strategy_manager_fixture.hpp"

#include <slick-trader/strategy/script/script_strategy.hpp>
#include <slick-trader/utils/sha256.hpp>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <sstream>
#include <string>
#include <thread>
#include <tuple>

using namespace slick::trader;
using namespace slick::trader::test;
using namespace std::chrono_literals;
namespace fs = std::filesystem;

namespace {

constexpr const char* kName = "PyProbe";

// A strategy driven by its config: "mode" says what a quote makes it do, "trace" is the file it
// writes what it hears to.
constexpr const char* kProbeScript = R"PY(
import json
import time
import slick_trader as st

open(r"@MARKER@", "w").write("imported")

class Probe(st.Strategy):
    name = "PyProbe"
    version = "1.2.3"

    def trace(self, *parts):
        path = self.config.get("trace")
        if path:
            with open(path, "a") as f:
                f.write(" ".join(str(p) for p in parts) + "\n")

    def on_config(self, params):
        self.trace("config", json.dumps(params, sort_keys=True))

    def get_subscriptions(self):
        return [st.Subscription("COINBASE", st.QUOTE, ["BTC-USD"])]

    def on_start(self):
        self.trace("start")

    def on_stop(self):
        self.trace("stop")
        if self.get_parameter("mode") == "cancel_on_stop":
            self.cancel_all_orders()

    def on_quote(self, q):
        mode = self.get_parameter("mode", "order")
        if mode == "raise":
            raise ValueError("boom")
        elif mode == "slow":
            time.sleep(0.4)
        elif mode == "nan":
            self.submit_order("BTC-USD", "COINBASE", st.BUY, 1.0, price=float("nan"))
        elif mode == "closeall":
            self.close_all_positions()
        else:
            self.trace("quote", q.bid_price, q.ask_price)
            if not self.get_open_orders():
                oid = self.submit_order("BTC-USD", "COINBASE", st.BUY, 0.01, price=q.bid_price)
                self.trace("order", oid)

    def on_ack(self, e):
        self.trace("ack", e.client_order_id, e.order_id, e.order.status.name)

    def on_fill(self, e):
        self.trace("fill", e.fill_quantity, e.fill_price, e.position.quantity)

    def on_reject(self, e):
        self.trace("reject", e.reason)
)PY";

class PythonStrategyTest : public ::testing::Test, protected StrategyManagerFixture {
protected:
    void SetUp() override {
        enable_coinbase_orders();
        const auto* info = ::testing::UnitTest::GetInstance()->current_test_info();
        dir_ = fs::temp_directory_path() / (std::string("slick-trader-py-") + info->name());
        fs::remove_all(dir_);
        fs::create_directories(dir_);
        order_cursor_ = order_q_.initial_reading_index();
    }

    void TearDown() override { fs::remove_all(dir_); }

    std::string script_text(const std::string& marker) const {
        std::string text = kProbeScript;
        text.replace(text.find("@MARKER@"), 8, marker);
        return text;
    }

    fs::path write(const std::string& name, const std::string& text) const {
        const auto path = dir_ / name;
        std::ofstream(path, std::ios::binary) << text;
        return path;
    }

    // The probe as probe.py, named by PyProbe.config.json with `config` merged over the usual.
    void install_probe(nlohmann::json config = nlohmann::json::object(), const std::string& file = "probe.py") {
        marker_ = (dir_ / "marker.txt").string();
        trace_ = (dir_ / "trace.txt").string();
        write(file, script_text(marker_));
        nlohmann::json base = {{"name", kName},
                               {"script", file},
                               {"parameters", {{"trace", trace_}}},
                               {"risk_limits", {{"max_order_value", 100000.0},
                                                {"max_position_size", 1000.0},
                                                {"max_orders_per_second", 1000}}}};
        base.update(config, true);
        write("PyProbe.config.json", base.dump());
    }

    void load(nlohmann::json python = nlohmann::json::object()) {
        python["host_library"] = SLICK_TRADER_TEST_PYTHON_HOST;
#ifdef SLICK_TRADER_TEST_PYTHON_DIR
        python["dll_directory"] = SLICK_TRADER_TEST_PYTHON_DIR;
        python["home"] = SLICK_TRADER_TEST_PYTHON_DIR;
#endif
        manager_.load_strategies(nlohmann::json{{"strategy_plugins_folder", dir_.string()}, {"python", python}});
        strategy_ = std::dynamic_pointer_cast<StrategyBase>(manager_.get_strategy(kName));
    }

    // The worker's part, until `done` or the time is up.
    bool wait_for(const std::function<bool()>& done, std::chrono::milliseconds limit = 10000ms) {
        const auto deadline = std::chrono::steady_clock::now() + limit;
        while (!done()) {
            if (std::chrono::steady_clock::now() > deadline) {
                return false;
            }
            manager_.poll_strategies();
            std::this_thread::sleep_for(1ms);
        }
        return true;
    }

    std::string trace() const {
        std::ifstream in(trace_);
        std::stringstream text;
        text << in.rdbuf();
        return text.str();
    }

    bool traced(const std::string& what) const { return trace().find(what) != std::string::npos; }

    // Waits for the script to trace `what`, with a fresh quote in on each pass. A failure whose trace has
    // grown with quotes but lacks `what` shows a script that is alive and has not heard of the event.
    bool wait_traced(const std::string& what) {
        int n = 0;
        return wait_for([&] {
            quote(100.0 + 0.01 * (++n % 100), 101.0);
            return traced(what);
        });
    }

    // How far order events got: into the strategy, onto the queue, off it.
    std::string hops() const {
        if (!strategy_) {
            return {};
        }
        const auto& bridge = static_cast<const ScriptStrategy&>(*strategy_).bridge();
        return "acks_seen=" + std::to_string(bridge.acks_seen.load()) +
               " control_sent=" + std::to_string(bridge.control_sent.load()) +
               " control_refused=" + std::to_string(bridge.control_refused.load()) +
               " control_taken=" + std::to_string(bridge.control_taken.load()) +
               " producer_switches=" + std::to_string(bridge.producer_switches.load());
    }

    // What a failed wait prints: what the script heard, and whether the engine halted it.
    std::string describe() {
        const std::string name = strategy_ ? strategy_->name() : std::string();
        return "trace:\n" + trace() + "halted=" + std::to_string(risk_.is_halted(name)) +
               " reason=" + risk_.get_halt_reason(name) + " sent=" + std::to_string(sent().size()) + " " + hops();
    }

    // Sent orders and cancels not yet looked at, added to those that were.
    const std::vector<Sent>& sent() {
        for (auto& s : read_sent(order_q_, order_cursor_)) {
            sent_.push_back(std::move(s));
        }
        return sent_;
    }

    bool sent_has(EventType type) {
        const auto& all = sent();
        return std::ranges::any_of(all, [type](const Sent& s) { return s.type == type; });
    }

    void start() {
        ASSERT_NE(strategy_, nullptr);
        strategy_->start();
        ASSERT_TRUE(wait_for([&] { return traced("start"); }));
    }

    void quote(double bid = 100.0, double ask = 101.0) {
        const auto q = make_quote(to_price_t(bid), to_price_t(ask));
        manager_.process_event(&q);
    }

    fs::path dir_;
    std::string marker_, trace_;
    std::shared_ptr<StrategyBase> strategy_;
    uint64_t order_cursor_{0};
    std::vector<Sent> sent_;
};

} // namespace

TEST_F(PythonStrategyTest, ALoadedScriptIsAStrategyOfTheEngine) {
    install_probe();
    load();
    ASSERT_NE(strategy_, nullptr);
    EXPECT_STREQ(strategy_->version(), "1.2.3");
    ASSERT_EQ(strategy_->get_subscriptions().size(), 1u);
    EXPECT_EQ(strategy_->get_subscriptions()[0].instruments[0], kInstrument);
    // initialize() gave it its config, and the risk limits are the config's.
    EXPECT_TRUE(traced("config {\"trace\":"));
    EXPECT_EQ(risk_.get_limits(kName).max_orders_per_second, 1000u);
}

TEST_F(PythonStrategyTest, OnlyAScriptAnEnabledConfigNamesIsImported) {
    install_probe();
    // Another script in the folder, with a Strategy class of its own, that no config names.
    const auto stray_marker = (dir_ / "stray.txt").string();
    write("stray.py", script_text(stray_marker));
    write("_helper.py", "raise RuntimeError('never imported')\n");
    load();
    EXPECT_NE(strategy_, nullptr);
    EXPECT_TRUE(fs::exists(marker_));
    EXPECT_FALSE(fs::exists(stray_marker));
}

TEST_F(PythonStrategyTest, ADisabledScriptIsNotImported) {
    install_probe({{"enabled", false}});
    load();
    EXPECT_EQ(strategy_, nullptr);
    EXPECT_FALSE(fs::exists(marker_));
}

TEST_F(PythonStrategyTest, AScriptNamedByPathIsRefused) {
    install_probe({{"script", "../probe.py"}});
    load();
    EXPECT_EQ(strategy_, nullptr);
    EXPECT_FALSE(fs::exists(marker_));
}

TEST_F(PythonStrategyTest, ASha256ThatDoesNotMatchIsRefusedBeforeTheScriptRuns) {
    install_probe({{"sha256", std::string(64, 'a')}});
    load();
    EXPECT_EQ(strategy_, nullptr);
    EXPECT_FALSE(fs::exists(marker_));
}

TEST_F(PythonStrategyTest, ASha256ThatMatchesLoads) {
    install_probe();
    marker_ = (dir_ / "marker.txt").string();
    const auto digest = Sha256::hash(script_text(marker_));
    install_probe({{"sha256", digest}});
    load();
    EXPECT_NE(strategy_, nullptr);
    EXPECT_TRUE(fs::exists(marker_));
}

// The load timeout covers the wait for the Python thread's one-slot mailbox, not only the answer. The
// first script keeps the thread busy at import, the second sits in the slot and times out there, and the
// third, which waited for the slot, used to wait until the first was done. Files load in directory order,
// which is by name on Windows: if the busy one is not first, this passes without proving anything.
TEST_F(PythonStrategyTest, TheLoadTimeoutCountsTheWaitForTheMailbox) {
    const std::tuple<std::string, std::string, int> scripts[] = {{"a.py", "PyA", 3}, {"b.py", "PyB", 0}, {"c.py", "PyC", 0}};
    for (const auto& [file, name, sleep_s] : scripts) {
        write(file, "import time\nimport slick_trader as st\ntime.sleep(" + std::to_string(sleep_s) +
                        ")\nclass S(st.Strategy):\n    name = \"" + name + "\"\n");
        write(name + ".config.json", nlohmann::json{{"name", name}, {"script", file}}.dump());
    }
    const auto begin = std::chrono::steady_clock::now();
    load({{"init_timeout_ms", 50}});
    const auto took = std::chrono::steady_clock::now() - begin;
    EXPECT_LT(took, 2000ms);
}

TEST_F(PythonStrategyTest, AScriptWhoseNameIsNotTheConfigsIsNotAdded) {
    install_probe({{"name", "SomethingElse"}});
    load();
    EXPECT_EQ(manager_.get_strategy("SomethingElse"), nullptr);
    EXPECT_EQ(manager_.get_strategy(kName), nullptr);
}

TEST_F(PythonStrategyTest, AQuoteBecomesAnOrderWithTheScriptsIdAndEventsComeBack) {
    install_probe();
    load();
    start();
    quote(100.0, 101.0);
    ASSERT_TRUE(wait_for([&] { return sent_has(EventType::NEW_ORDER); }));
    std::string id;
    for (const auto& s : sent_) {
        if (s.type == EventType::NEW_ORDER) {
            id = s.client_id;
        }
    }
    EXPECT_EQ(id.rfind("PyProbe_", 0), 0u);
    EXPECT_TRUE(traced("quote 100.0 101.0")) << trace();

    const auto ack = make_ack(id, "oid-1", to_qty_t(0.01), to_price_t(100.0));
    manager_.process_event(&ack);
    ASSERT_TRUE(wait_traced("ack " + id + " oid-1 ACKNOWLEDGED")) << describe();

    const auto fill = make_fill(id, "oid-1", to_qty_t(0.01), to_price_t(100.0), 0);
    manager_.process_event(&fill);
    ASSERT_TRUE(wait_for([&] { return traced("fill 0.01 100.0 0.01"); })) << trace();
}

TEST_F(PythonStrategyTest, ACallbackThatRaisesHaltsItsStrategy) {
    install_probe({{"parameters", {{"mode", "raise"}}}});
    load();
    start();
    quote();
    ASSERT_TRUE(wait_for([&] { return risk_.is_halted(kName); }));
    EXPECT_NE(risk_.get_halt_reason(kName).find("boom"), std::string::npos) << risk_.get_halt_reason(kName);
}

TEST_F(PythonStrategyTest, ACallbackOverTheBudgetHaltsItsStrategy) {
    install_probe({{"parameters", {{"mode", "slow"}}}});
    load({{"callback_budget_ms", 100}});
    start();
    quote();
    ASSERT_TRUE(wait_for([&] { return risk_.is_halted(kName); }));
    EXPECT_NE(risk_.get_halt_reason(kName).find("budget"), std::string::npos) << risk_.get_halt_reason(kName);
}

TEST_F(PythonStrategyTest, ANanPriceRaisesInTheScriptAndHaltsIt) {
    install_probe({{"parameters", {{"mode", "nan"}}}});
    load();
    start();
    quote();
    ASSERT_TRUE(wait_for([&] { return risk_.is_halted(kName); }));
    EXPECT_NE(risk_.get_halt_reason(kName).find("finite"), std::string::npos) << risk_.get_halt_reason(kName);
    EXPECT_FALSE(sent_has(EventType::NEW_ORDER));
}

TEST_F(PythonStrategyTest, AConfigUpdateReachesOnConfig) {
    install_probe();
    load();
    start();
    strategy_->set_config({{"trace", trace_}, {"size", 7}});
    ASSERT_TRUE(wait_for([&] { return traced("\"size\": 7"); })) << trace();
}

TEST_F(PythonStrategyTest, CloseAllGoesThroughRiskAndIsSlicedToTheOrderValueLimit) {
    install_probe({{"parameters", {{"mode", "closeall"}}},
                   {"risk_limits", {{"max_order_value", 250.0}, {"max_position_size", 100.0},
                                    {"max_orders_per_second", 1000}}}});
    load();
    positions_.on_fill(kName, make_fill("PyProbe_x", "o9", to_qty_t(10.0), to_price_t(100.0), 0));
    start();
    quote();
    ASSERT_TRUE(wait_for([&] { return sent().size() >= 4; }));
    qty_t total = 0;
    for (const auto& s : sent()) {
        ASSERT_EQ(s.type, EventType::NEW_ORDER);
        EXPECT_LE(from_qty_t(s.quantity) * 90.0, 250.0 + 1e-6);
        total += s.quantity;
    }
    EXPECT_EQ(total, to_qty_t(10.0));
}

// The shipped example, as a user installs it: the script and its config copied from strategies/python.
TEST_F(PythonStrategyTest, TheMarketMakerExampleQuotesBothSidesAndReprices) {
    const fs::path examples = SLICK_TRADER_PYTHON_EXAMPLES;
    fs::copy_file(examples / "market_maker.py", dir_ / "market_maker.py");
    fs::copy_file(examples / "market_maker.json", dir_ / "PyMarketMaker.config.json");
    load();
    strategy_ = std::dynamic_pointer_cast<StrategyBase>(manager_.get_strategy("PyMarketMaker"));
    ASSERT_NE(strategy_, nullptr);
    strategy_->start();

    const auto count_new = [&] {
        sent();
        return std::ranges::count_if(sent_, [](const Sent& s) { return s.type == EventType::NEW_ORDER; });
    };
    ASSERT_TRUE(wait_for([&] {
        quote(100.0, 101.0);
        return count_new() >= 2;
    }));
    // Quotes keep coming while the orders are unconfirmed, and nothing more goes out.
    quote(100.0, 101.0);
    EXPECT_EQ(count_new(), 2);
    for (const auto& s : sent_) {
        EXPECT_EQ(s.client_id.rfind("PyMarketMaker_", 0), 0u);
        EXPECT_EQ(s.tif, TimeInForce::GTC);
    }

    // Acknowledged, and the market moves far away: both orders are modified, not replaced.
    std::vector<std::string> ids;
    for (const auto& s : sent_) {
        ids.push_back(s.client_id);
    }
    for (const auto& id : ids) {
        const auto ack = make_ack(id, "oid-" + id);
        manager_.process_event(&ack);
    }
    ASSERT_TRUE(wait_for([&] {
        quote(200.0, 201.0);
        return sent_has(EventType::MODIFY_ORDER);
    })) << describe();
    EXPECT_EQ(count_new(), 2);

    strategy_->stop();
    ASSERT_TRUE(wait_for([&] { return sent_has(EventType::CANCEL_ORDER); }));
}

TEST_F(PythonStrategyTest, StopCallsOnStopAndItsCancelsReachTheQueue) {
    // Any mode but the special ones puts an order out on a quote; this one cancels them on stop.
    install_probe({{"parameters", {{"mode", "cancel_on_stop"}}}});
    load();
    start();
    quote();
    ASSERT_TRUE(wait_for([&] { return sent_has(EventType::NEW_ORDER); }));
    const auto id = sent_.back().client_id;
    const auto ack = make_ack(id, "oid-2");
    manager_.process_event(&ack);
    ASSERT_TRUE(wait_traced("ack " + id)) << describe();

    strategy_->stop();
    ASSERT_TRUE(wait_for([&] { return sent_has(EventType::CANCEL_ORDER); }));
    EXPECT_EQ(sent_.back().client_id, id);
    EXPECT_TRUE(traced("stop"));
}

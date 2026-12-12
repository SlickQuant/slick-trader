// The Python-free half of script strategies: a ScriptStrategy on the StrategyManager worker and the
// ScriptContext a script's thread uses, joined by a ScriptBridge. Covers what must hold whatever
// the script is written in: what crosses and how, that orders stay the worker's, and what a
// script that stalls, fails or ignores a stop costs.

#include <gtest/gtest.h>

#include "script_test_support.hpp"
#include "strategy_manager_fixture.hpp"

#include <slick-trader/core/broker_status.hpp>
#include <slick-trader/strategy/script/script_context.hpp>
#include <slick-trader/strategy/script/script_strategy.hpp>

#include <atomic>
#include <chrono>
#include <functional>
#include <string>
#include <thread>
#include <vector>

using namespace slick::trader;
using namespace slick::trader::test;
using namespace std::chrono_literals;

namespace {

constexpr const char* kName = "PyTest";

class FakeHost : public IScriptHost {
public:
    bool initialize(const nlohmann::json& params, std::vector<SubscriptionRequest>& subscriptions) override {
        params_seen = params;
        ++calls;
        subscriptions = subscribed;
        return ok;
    }

    nlohmann::json params_seen;
    int calls{0};
    bool ok{true};
    std::vector<SubscriptionRequest> subscribed{
        SubscriptionRequest(BrokerId::COINBASE, SubscriptionType::LEVEL2, {kInstrument})};
};

class Recorder : public ScriptHandler {
public:
    void on_start() override { ++starts; }
    void on_stop() override {
        ++stops;
        if (on_stop_hook) {
            on_stop_hook();
        }
    }
    void on_config(const nlohmann::json& params) override { configs.push_back(params); }
    void on_quote(const ScriptQuote& q) override { quotes.push_back(q); last_bid.store(q.bid_price); }
    void on_book(const ScriptBook& b) override { books.push_back(b); }
    void on_trade(const TradeEvent& t) override { trades.push_back(t); }
    void on_ack(const ScriptMsg& m) override { acks.push_back(m); }
    void on_fill(const ScriptMsg& m) override { fills.push_back(m); }
    void on_leg_fill(const ScriptMsg& m) override { leg_fills.push_back(m); }
    void on_reject(const ScriptMsg& m) override { rejects.push_back(m); }
    void on_cancel(const ScriptMsg& m) override { cancels.push_back(m); }
    void on_definition(const InstrumentDefinitionEvent& e) override { definitions.push_back(e); }
    void on_status(const InstrumentStatusEvent& e) override { statuses.push_back(e); }

    std::string reject_reason(size_t i) const {
        return std::string(rejects.at(i).get<OrderRejectEvent>().reason);
    }

    int starts{0};
    int stops{0};
    std::function<void()> on_stop_hook;
    std::atomic<price_t> last_bid{0};
    std::vector<nlohmann::json> configs;
    std::vector<ScriptQuote> quotes;
    std::vector<ScriptBook> books;
    std::vector<TradeEvent> trades;
    std::vector<ScriptMsg> acks, fills, leg_fills, rejects, cancels;
    std::vector<InstrumentDefinitionEvent> definitions;
    std::vector<InstrumentStatusEvent> statuses;
};

// Makes submit_order() reachable, as the web server's friend access does.
class TestScript : public ScriptStrategy {
public:
    using ScriptStrategy::ScriptStrategy;
    using StrategyBase::submit_order;
    using StrategyBase::get_order;
    using StrategyBase::is_running;
};

// Polls a context on a thread of its own, the way a script's thread does.
class ScriptThread {
public:
    ScriptThread(ScriptContext& context, ScriptHandler& handler)
        : thread_([this, &context, &handler] {
              while (!stop_.load(std::memory_order_acquire)) {
                  if (!context.poll(handler)) {
                      std::this_thread::yield();
                  }
              }
          }) {}
    ~ScriptThread() { finish(); }
    void finish() {
        stop_.store(true, std::memory_order_release);
        if (thread_.joinable()) {
            thread_.join();
        }
    }

private:
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

class ScriptStrategyTest : public ::testing::Test, protected test::StrategyManagerFixture {
protected:
    void SetUp() override {
        enable_coinbase_orders();
        order_cursor_ = order_q_.initial_reading_index();
    }

    // Builds the pair, as the Python runtime does: the strategy initialized by the engine, the context by the script's thread.
    void make(const nlohmann::json& params = nlohmann::json::object()) {
        bridge_ = std::make_shared<ScriptBridge>();
        host_ = std::make_shared<FakeHost>();
        strategy_ = std::make_shared<TestScript>(kName, "1.0.0", bridge_, host_);
        add_strategy(strategy_, params);
        context_ = std::make_unique<ScriptContext>(bridge_, kName);
        context_->load_initial_positions();
    }

    // Started and seen as started by the script.
    void run() {
        strategy_->start();
        context_->poll(seen_);
    }

    std::vector<Sent> sent() { return read_sent(order_q_, order_cursor_); }

    void dispatch(const OrderAckEvent& e) { manager_.process_event(&e); }
    void dispatch(const OrderFillEvent& e) { manager_.process_event(&e); }
    void dispatch(const QuoteEvent& e) { manager_.process_event(&e); }

    // An order the script placed, acknowledged by its broker.
    std::string place_acked(const std::string& order_id, qty_t qty = to_qty_t(0.01), price_t price = to_price_t(100.0)) {
        const auto id = context_->submit_order(kInstrument, BrokerId::COINBASE, Side::BUY, qty, OrderType::LIMIT,
                                               price, TimeInForce::GTC, true);
        EXPECT_FALSE(id.empty());
        manager_.poll_strategies();
        dispatch(make_ack(id, order_id, qty, price));
        context_->poll(seen_);
        sent();   // the new order request
        return id;
    }

    uint64_t order_cursor_{0};
    std::shared_ptr<ScriptBridge> bridge_;
    std::shared_ptr<FakeHost> host_;
    std::shared_ptr<TestScript> strategy_;
    std::unique_ptr<ScriptContext> context_;
    Recorder seen_;
};

} // namespace

// ---------------------------------------------------------------------------
// TripleBuffer
// ---------------------------------------------------------------------------

TEST(TripleBufferTest, ReaderSeesTheNewestAndOnlyOnce) {
    TripleBuffer<int> buffer;
    EXPECT_FALSE(buffer.update());
    for (int i = 1; i <= 3; ++i) {
        buffer.write_slot() = i;
        buffer.publish();
    }
    ASSERT_TRUE(buffer.update());
    EXPECT_EQ(buffer.read_slot(), 3);
    EXPECT_FALSE(buffer.update());
    EXPECT_EQ(buffer.read_slot(), 3);
}

TEST(TripleBufferTest, NeverTearsOrGoesBackwardsAcrossThreads) {
    struct Pair {
        int64_t a{0};
        int64_t b{0};
    };
    TripleBuffer<Pair> buffer;
    constexpr int64_t LAST = 200000;
    std::thread writer([&] {
        for (int64_t i = 1; i <= LAST; ++i) {
            auto& slot = buffer.write_slot();
            slot.a = i;
            slot.b = -i;
            buffer.publish();
        }
    });
    int64_t previous = 0;
    bool torn = false;
    bool backwards = false;
    while (previous != LAST) {
        if (buffer.update()) {
            const Pair p = buffer.read_slot();
            torn = torn || p.a != -p.b;
            backwards = backwards || p.a < previous;
            previous = p.a;
        }
    }
    writer.join();
    EXPECT_FALSE(torn);
    EXPECT_FALSE(backwards);
}

// ---------------------------------------------------------------------------
// Setup
// ---------------------------------------------------------------------------

TEST_F(ScriptStrategyTest, InitializeRunsTheScriptAndTakesItsSubscriptions) {
    make({{"size", 2}});
    EXPECT_EQ(host_->calls, 1);
    EXPECT_EQ(host_->params_seen["size"], 2);
    ASSERT_EQ(strategy_->get_subscriptions().size(), 1u);
    EXPECT_EQ(strategy_->get_subscriptions()[0].instruments[0], kInstrument);
    EXPECT_TRUE(bridge_->ready.load());
    EXPECT_EQ(bridge_->feeds.size(), 1u);
}

TEST_F(ScriptStrategyTest, ScriptThatFailsToInitializeNeverRuns) {
    bridge_ = std::make_shared<ScriptBridge>();
    host_ = std::make_shared<FakeHost>();
    host_->ok = false;
    strategy_ = std::make_shared<TestScript>(kName, "1.0.0", bridge_, host_);
    add_strategy(strategy_);
    EXPECT_FALSE(bridge_->ready.load());
    EXPECT_TRUE(strategy_->get_subscriptions().empty());
    Recorder seen;
    ScriptContext context(bridge_, kName);
    strategy_->start();
    EXPECT_FALSE(context.poll(seen));
    EXPECT_EQ(seen.starts, 0);
}

TEST_F(ScriptStrategyTest, PositionsHeldAtStartAreTheScripts) {
    OrderFillEvent fill = make_fill("PyTest_old", "o1", to_qty_t(1.5), to_price_t(100.0), 0);
    positions_.on_fill(kName, fill);
    make();
    const auto* position = context_->position(kInstrument);
    ASSERT_NE(position, nullptr);
    EXPECT_EQ(copy_of(position->quantity), to_qty_t(1.5));
}

TEST_F(ScriptStrategyTest, ConfigUpdateReachesTheScriptOnceAndTheFirstOneNotAtAll) {
    make({{"size", 1}});
    run();
    EXPECT_TRUE(seen_.configs.empty());
    strategy_->set_config({{"size", 5}});
    strategy_->set_config({{"size", 6}});   // newest wins
    context_->poll(seen_);
    ASSERT_EQ(seen_.configs.size(), 1u);
    EXPECT_EQ(seen_.configs[0]["size"], 6);
    context_->poll(seen_);
    EXPECT_EQ(seen_.configs.size(), 1u);
}

// ---------------------------------------------------------------------------
// Market data
// ---------------------------------------------------------------------------

TEST_F(ScriptStrategyTest, QuotesConflateAndOnlySubscribedInstrumentsCross) {
    make();
    run();
    dispatch(make_quote(to_price_t(100.0), to_price_t(101.0)));
    dispatch(make_quote(to_price_t(100.5), to_price_t(101.5)));
    dispatch(make_quote(to_price_t(7.0), to_price_t(8.0), "ETH-USD"));
    context_->poll(seen_);
    ASSERT_EQ(seen_.quotes.size(), 1u);
    EXPECT_EQ(copy_of(seen_.quotes[0].bid_price), to_price_t(100.5));
    EXPECT_EQ(copy_of(seen_.quotes[0].ask_quantity), to_qty_t(2.0));
    EXPECT_STREQ(seen_.quotes[0].instrument, kInstrument);
}

TEST_F(ScriptStrategyTest, BookIsCopiedOnceBestFirstAndToTheDepthAsked) {
    make();
    run();
    strategy_->set_book_depth(2);
    slick::orderbook::OrderBookL2 book(0);
    for (int i = 0; i < 3; ++i) {
        book.updateLevel(slick::orderbook::Side::Buy, to_price_t(100.0 - i), to_qty_t(1.0 + i), 1);
        book.updateLevel(slick::orderbook::Side::Sell, to_price_t(101.0 + i), to_qty_t(2.0 + i), 1);
        strategy_->on_order_book(kInstrument, book);   // once per level, as the manager does
    }
    EXPECT_TRUE(seen_.books.empty());
    manager_.poll_strategies();
    context_->poll(seen_);
    ASSERT_EQ(seen_.books.size(), 1u);
    const auto& copy = seen_.books[0];
    ASSERT_EQ(copy_of(copy.num_bids), 2);
    ASSERT_EQ(copy_of(copy.num_asks), 2);
    EXPECT_EQ(copy_of(copy.bids[0].price), to_price_t(100.0));
    EXPECT_EQ(copy_of(copy.bids[1].price), to_price_t(99.0));
    EXPECT_EQ(copy_of(copy.asks[0].price), to_price_t(101.0));
    EXPECT_EQ(copy_of(copy.asks[1].quantity), to_qty_t(3.0));

    manager_.poll_strategies();   // nothing changed since
    context_->poll(seen_);
    EXPECT_EQ(seen_.books.size(), 1u);
}

TEST_F(ScriptStrategyTest, TradesQueueAndAreDroppedAndCountedWhenTheScriptFallsBehind) {
    make();
    run();
    TradeEvent trade;
    trade.set_instrument(kInstrument);
    trade.price = to_price_t(100.0);
    const size_t pushed = ScriptBridge::TRADE_CAPACITY + 50;
    for (size_t i = 0; i < pushed; ++i) {
        trade.trade_id = i;
        strategy_->on_trade(trade);
    }
    trade.set_instrument("ETH-USD");
    strategy_->on_trade(trade);   // not its instrument: not counted either way

    const uint64_t dropped = bridge_->trades_dropped.load();
    EXPECT_GT(dropped, 0u);
    while (context_->poll(seen_)) {
    }
    EXPECT_EQ(seen_.trades.size() + dropped, pushed);
    EXPECT_EQ(copy_of(seen_.trades.front().trade_id), 0u) << "what is kept is the oldest, in order";
}

TEST_F(ScriptStrategyTest, DefinitionsAndStatusesCrossForSubscribedInstruments) {
    make();
    run();
    InstrumentDefinitionEvent def;
    def.set_instrument(kInstrument);
    def.contract_multiplier = 50.0;
    strategy_->on_instrument_definition(def);
    def.set_instrument("OTHER");
    strategy_->on_instrument_definition(def);
    InstrumentStatusEvent status;
    status.set_instrument(kInstrument);
    status.status = TradingStatus::HALTED;
    strategy_->on_instrument_status(status);
    context_->poll(seen_);
    ASSERT_EQ(seen_.definitions.size(), 1u);
    EXPECT_EQ(copy_of(seen_.definitions[0].contract_multiplier), 50.0);
    ASSERT_EQ(seen_.statuses.size(), 1u);
    EXPECT_EQ(copy_of(seen_.statuses[0].status), TradingStatus::HALTED);
}

// ---------------------------------------------------------------------------
// Orders
// ---------------------------------------------------------------------------

TEST_F(ScriptStrategyTest, SubmitReachesTheOrderQueueWithTheScriptsId) {
    make();
    run();
    const auto id = context_->submit_order(kInstrument, BrokerId::COINBASE, Side::BUY, to_qty_t(0.01),
                                           OrderType::LIMIT, to_price_t(100.0), TimeInForce::GTC, true);
    ASSERT_FALSE(id.empty());
    ASSERT_NE(context_->get_order(id), nullptr);
    EXPECT_EQ(context_->get_order(id)->status, OrderStatus::PENDING_NEW) << "seen at once";
    EXPECT_TRUE(sent().empty()) << "nothing goes out until the worker polls";

    manager_.poll_strategies();
    const auto out = sent();
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].type, EventType::NEW_ORDER);
    EXPECT_EQ(out[0].client_id, id);
    EXPECT_TRUE(id.starts_with(std::string(kName) + "_")) << "owned by the strategy by prefix";
}

TEST_F(ScriptStrategyTest, OrderEventsReachTheScriptWithTheOrderAndPositionAfterThem) {
    make();
    run();
    const auto id = place_acked("oid-1", to_qty_t(2.0), to_price_t(100.0));
    ASSERT_EQ(seen_.acks.size(), 1u);
    ASSERT_NE(context_->get_order(id), nullptr);
    EXPECT_EQ(context_->get_order(id)->status, OrderStatus::ACKNOWLEDGED);
    EXPECT_STREQ(context_->get_order(id)->order_id, "oid-1");

    dispatch(make_fill(id, "oid-1", to_qty_t(0.5), to_price_t(100.0), to_qty_t(1.5)));
    context_->poll(seen_);
    ASSERT_EQ(seen_.fills.size(), 1u);
    EXPECT_EQ(context_->get_order(id)->status, OrderStatus::PARTIALLY_FILLED);
    EXPECT_EQ(copy_of(context_->get_order(id)->filled_qty), to_qty_t(0.5));
    const auto* position = context_->position(kInstrument);
    ASSERT_NE(position, nullptr);
    EXPECT_EQ(copy_of(position->quantity), to_qty_t(0.5)) << "booked by the worker, handed over";
    EXPECT_EQ(copy_of(positions_.get_position(kName, kInstrument).quantity), to_qty_t(0.5));
}

TEST_F(ScriptStrategyTest, ForeignOrderEventsNeverReachTheScript) {
    make();
    run();
    dispatch(make_ack("Other_123", "x1"));
    context_->poll(seen_);
    EXPECT_TRUE(seen_.acks.empty());
}

TEST_F(ScriptStrategyTest, RiskRefusalComesBackAsARejectNotAnOrder) {
    make();
    run();
    RiskLimits limits;
    limits.max_order_value = to_price_t(1.0);
    risk_.set_limits(kName, limits);
    const auto id = context_->submit_order(kInstrument, BrokerId::COINBASE, Side::BUY, to_qty_t(1.0),
                                           OrderType::LIMIT, to_price_t(100.0), TimeInForce::GTC, true);
    ASSERT_FALSE(id.empty());
    manager_.poll_strategies();
    EXPECT_TRUE(sent().empty());
    context_->poll(seen_);
    ASSERT_EQ(seen_.rejects.size(), 1u);
    EXPECT_NE(seen_.reject_reason(0).find("Order value limit"), std::string::npos);
    EXPECT_EQ(context_->get_order(id)->status, OrderStatus::REJECTED);
}

TEST_F(ScriptStrategyTest, SubmitIssuedBeforeAStopIsRefusedAfterIt) {
    make();
    run();
    const auto id = context_->submit_order(kInstrument, BrokerId::COINBASE, Side::BUY, to_qty_t(0.01),
                                           OrderType::LIMIT, to_price_t(100.0), TimeInForce::GTC, true);
    strategy_->stop();   // before the worker took the command
    manager_.poll_strategies();
    EXPECT_TRUE(sent().empty());
    context_->poll(seen_);
    ASSERT_EQ(seen_.rejects.size(), 1u);
    EXPECT_EQ(seen_.reject_reason(0), "Strategy stopped");
    EXPECT_EQ(context_->get_order(id)->status, OrderStatus::REJECTED);
}

TEST_F(ScriptStrategyTest, ModifyAndCancelNeedTheBrokersAck) {
    make();
    run();
    const auto unacked = context_->submit_order(kInstrument, BrokerId::COINBASE, Side::BUY, to_qty_t(0.01),
                                                OrderType::LIMIT, to_price_t(100.0), TimeInForce::GTC, true);
    manager_.poll_strategies();
    sent();
    context_->cancel_order(unacked);
    context_->modify_order(unacked, to_price_t(101.0), 0);
    manager_.poll_strategies();
    EXPECT_TRUE(sent().empty()) << "no broker order id yet";

    const auto live = place_acked("oid-2");
    context_->modify_order(live, to_price_t(101.0), 0);
    context_->cancel_order(live);
    manager_.poll_strategies();
    const auto out = sent();
    ASSERT_EQ(out.size(), 2u);
    EXPECT_EQ(out[0].type, EventType::MODIFY_ORDER);
    EXPECT_EQ(out[1].type, EventType::CANCEL_ORDER);
    EXPECT_EQ(out[1].order_id, "oid-2");
}

TEST_F(ScriptStrategyTest, CommandQueueFullIsAnEmptyIdNotABlock) {
    make();
    run();
    size_t taken = 0;
    for (size_t i = 0; i < ScriptBridge::COMMAND_CAPACITY + 10; ++i) {
        taken += context_->cancel_all_orders() ? 1 : 0;
    }
    EXPECT_LT(taken, ScriptBridge::COMMAND_CAPACITY + 10);
    EXPECT_TRUE(context_->submit_order(kInstrument, BrokerId::COINBASE, Side::BUY, to_qty_t(0.01),
                                       OrderType::LIMIT, to_price_t(100.0), TimeInForce::GTC, true).empty());
}

TEST_F(ScriptStrategyTest, PruneDropsDoneOrdersFromBothViews) {
    make();
    run();
    const auto id = place_acked("oid-3", to_qty_t(1.0));
    dispatch(make_fill(id, "oid-3", to_qty_t(1.0), to_price_t(100.0), 0));
    context_->poll(seen_);
    EXPECT_EQ(context_->get_order(id)->status, OrderStatus::FILLED);
    context_->prune_done_orders();
    EXPECT_EQ(context_->get_order(id), nullptr);
    manager_.poll_strategies();
    EXPECT_EQ(strategy_->get_order(id), nullptr);
}

TEST_F(ScriptStrategyTest, RejectOnAnotherThreadIsNotToldToTheScript) {
    make();
    run();
    RiskLimits limits;
    limits.max_order_value = to_price_t(1.0);
    risk_.set_limits(kName, limits);
    manager_.poll_strategies();   // this thread is the producer

    std::string refusal;
    std::thread web([&] {
        strategy_->submit_order(kInstrument, BrokerId::COINBASE, Side::BUY, to_qty_t(1.0), OrderType::LIMIT,
                                to_price_t(100.0), TimeInForce::GTC, true, &refusal);
    });
    web.join();
    EXPECT_FALSE(refusal.empty()) << "the caller has its answer";
    context_->poll(seen_);
    EXPECT_TRUE(seen_.rejects.empty());
}

// ---------------------------------------------------------------------------
// Close all
// ---------------------------------------------------------------------------

TEST_F(ScriptStrategyTest, CloseAllIsSlicedToTheOrderValueLimitAndCancelsFirst) {
    make();
    run();
    const auto working = place_acked("oid-4");
    positions_.on_fill(kName, make_fill("PyTest_x", "o9", to_qty_t(10.0), to_price_t(100.0), 0));
    RiskLimits limits;
    limits.max_order_value = to_price_t(250.0);
    limits.max_position_size = to_qty_t(100.0);
    risk_.set_limits(kName, limits);

    context_->close_all_positions();
    manager_.poll_strategies();
    const auto out = sent();
    ASSERT_GE(out.size(), 2u);
    EXPECT_EQ(out[0].type, EventType::CANCEL_ORDER);
    EXPECT_EQ(out[0].client_id, working);

    qty_t total = 0;
    size_t orders = 0;
    for (size_t i = 1; i < out.size(); ++i) {
        ASSERT_EQ(out[i].type, EventType::NEW_ORDER);
        EXPECT_EQ(out[i].tif, TimeInForce::IOC);
        EXPECT_LE(from_qty_t(out[i].quantity) * 90.0, 250.0 + 1e-6);
        total += out[i].quantity;
        ++orders;
    }
    EXPECT_EQ(total, to_qty_t(10.0));
    EXPECT_EQ(orders, 4u);
}

TEST_F(ScriptStrategyTest, CloseAllStopsAtTheFirstRefusalAndTheScriptHearsOfIt) {
    make();
    run();
    positions_.on_fill(kName, make_fill("PyTest_x", "o9", to_qty_t(10.0), to_price_t(100.0), 0));
    RiskLimits limits;
    limits.max_order_value = to_price_t(250.0);
    limits.max_position_size = to_qty_t(100.0);
    limits.max_orders_per_second = 2;
    risk_.set_limits(kName, limits);

    context_->close_all_positions();
    manager_.poll_strategies();
    const auto out = sent();
    EXPECT_EQ(out.size(), 2u);
    context_->poll(seen_);
    ASSERT_EQ(seen_.rejects.size(), 1u);
    EXPECT_NE(seen_.reject_reason(0).find("Rate limit"), std::string::npos);
}

// ---------------------------------------------------------------------------
// Failure
// ---------------------------------------------------------------------------

TEST_F(ScriptStrategyTest, HaltFromTheScriptHaltsStopsAndCancels) {
    make();
    run();
    const auto id = place_acked("oid-5");
    context_->halt("boom");
    manager_.poll_strategies();
    EXPECT_TRUE(risk_.is_halted(kName));
    EXPECT_NE(risk_.get_halt_reason(kName).find("boom"), std::string::npos);
    EXPECT_FALSE(strategy_->is_running());
    const auto out = sent();
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].type, EventType::CANCEL_ORDER);
    EXPECT_EQ(out[0].client_id, id);
    context_->poll(seen_);
    EXPECT_EQ(seen_.stops, 1);
}

TEST_F(ScriptStrategyTest, HaltGetsThroughWhenTheCommandQueueIsFull) {
    make();
    run();
    place_acked("oid-7");
    // The worker has not run: the queue is full, and a command cannot be sent.
    while (context_->cancel_all_orders()) {
    }
    EXPECT_FALSE(context_->cancel_all_orders());
    context_->halt("boom");
    manager_.poll_strategies();
    EXPECT_TRUE(risk_.is_halted(kName));
    EXPECT_NE(risk_.get_halt_reason(kName).find("boom"), std::string::npos);
    EXPECT_FALSE(strategy_->is_running());
    EXPECT_TRUE(std::ranges::any_of(sent(), [](const Sent& s) { return s.type == EventType::CANCEL_ORDER; }));
}

TEST_F(ScriptStrategyTest, ScriptThatLetsOrderEventsPileUpIsHaltedAndItsOrdersCancelled) {
    make();
    run();
    const auto id = place_acked("oid-6");
    for (uint32_t i = 0; i < ScriptBridge::CONTROL_CAPACITY + 8; ++i) {
        dispatch(make_ack(id, "oid-6"));   // one order acknowledged again and again: the cancel is one request
    }
    manager_.poll_strategies();
    EXPECT_TRUE(risk_.is_halted(kName));
    EXPECT_FALSE(strategy_->is_running());
    bool cancelled = false;
    for (const auto& s : sent()) {
        cancelled = cancelled || (s.type == EventType::CANCEL_ORDER && s.client_id == id);
    }
    EXPECT_TRUE(cancelled);
}

// ---------------------------------------------------------------------------
// Stopping
// ---------------------------------------------------------------------------

TEST_F(ScriptStrategyTest, StopReachesTheScriptAndItsCancelsRunAtShutdown) {
    make();
    run();
    const auto id = place_acked("oid-7");
    seen_.on_stop_hook = [&] { context_->cancel_all_orders(); };

    strategy_->stop();   // the worker is gone: nothing polls the strategy but drain()
    {
        ScriptThread script(*context_, seen_);
        strategy_->drain();
    }
    EXPECT_EQ(seen_.stops, 1);
    const auto out = sent();
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].type, EventType::CANCEL_ORDER);
    EXPECT_EQ(out[0].client_id, id);
}

TEST_F(ScriptStrategyTest, ScriptThatNeverAnswersAStopIsNotWaitedForPastTheTimeout) {
    make();
    run();
    place_acked("oid-8");
    strategy_->set_stop_timeout(50ms);
    strategy_->stop();

    const auto begin = std::chrono::steady_clock::now();
    strategy_->drain();   // no script thread: nobody answers
    const auto waited = std::chrono::steady_clock::now() - begin;
    EXPECT_GE(waited, 50ms);
    EXPECT_LT(waited, 5s);
    const auto out = sent();
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].type, EventType::CANCEL_ORDER) << "cancelled by the strategy itself";
}

TEST_F(ScriptStrategyTest, RuntimeStopNeverBlocksTheWorkerAndCancelsAtTheDeadline) {
    make();
    run();
    place_acked("oid-9");
    strategy_->set_stop_timeout(40ms);
    strategy_->stop();

    const auto begin = std::chrono::steady_clock::now();
    manager_.poll_strategies();
    EXPECT_LT(std::chrono::steady_clock::now() - begin, 30ms) << "poll() does not wait";
    EXPECT_TRUE(sent().empty()) << "not before the deadline";

    // Other strategies go on meanwhile.
    bool other_saw_quote = false;
    struct Other : StrategyBase {
        explicit Other(bool& flag) : StrategyBase("Other", "1"), flag_(flag) {}
        void on_quote(const QuoteEvent&) override { flag_ = true; }
        bool& flag_;
    };
    auto other = std::make_shared<Other>(other_saw_quote);
    add_strategy(other);
    dispatch(make_quote(to_price_t(100.0), to_price_t(101.0)));
    EXPECT_TRUE(other_saw_quote);

    std::this_thread::sleep_for(60ms);
    manager_.poll_strategies();
    const auto out = sent();
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].type, EventType::CANCEL_ORDER);
    manager_.poll_strategies();
    EXPECT_TRUE(sent().empty()) << "once";
}

TEST_F(ScriptStrategyTest, ACancelSentAfterTheStopStillGoes) {
    make();
    run();
    const auto id = place_acked("oid-10");
    strategy_->stop();
    context_->poll(seen_);   // sees the stop
    EXPECT_FALSE(context_->is_running());
    context_->cancel_order(id);
    manager_.poll_strategies();
    const auto out = sent();
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].type, EventType::CANCEL_ORDER);
}

TEST_F(ScriptStrategyTest, StartStopStartBetweenPollsIsToldInOrder) {
    make();
    strategy_->start();
    strategy_->stop();
    strategy_->start();
    context_->poll(seen_);
    EXPECT_EQ(seen_.starts, 2);
    EXPECT_EQ(seen_.stops, 1);
    EXPECT_TRUE(context_->is_running());
}

// ---------------------------------------------------------------------------
// Two threads
// ---------------------------------------------------------------------------

TEST_F(ScriptStrategyTest, WorkerAndScriptThreadsExchangeEverythingWithoutLoss) {
    make();
    strategy_->start();
    ScriptThread script(*context_, seen_);   // from here the context is the script thread's

    constexpr price_t LAST = 50000;
    for (price_t i = 1; i <= LAST; ++i) {
        dispatch(make_quote(i, i + 1));
        if (i % 100 == 0) {
            manager_.poll_strategies();
        }
    }
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (seen_.last_bid.load() != LAST && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::yield();
    }
    EXPECT_EQ(seen_.last_bid.load(), LAST) << "the newest quote always gets there";
    script.finish();
    EXPECT_EQ(seen_.starts, 1);
}

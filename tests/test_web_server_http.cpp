// The WebServer's HTTP answers, read off a raw socket. Unlike test_web_server_shutdown.cpp, these
// run on Windows too.

#include "strategy_manager_fixture.hpp"
#include <gtest/gtest.h>
#include <slick-trader/core/broker_status.hpp>
#include <slick-trader/events/event_serializer.hpp>
#include <slick-trader/events/ladder_subscription_event.hpp>
#include <slick-trader/events/level2_update_event.hpp>
#include <slick-trader/events/order_event.hpp>
#include <slick-trader/events/trade_event.hpp>
#include <slick-trader/strategy/manual_strategy.hpp>
#include <slick-trader/web/web_server.hpp>

#include "fake_sim.hpp"
#include "raw_client.hpp"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

using namespace slick::trader;
using test::FakeSim;
using test::free_port;
using test::RawClient;

namespace {

class WebServerHttpTest : public ::testing::Test {
protected:
    void SetUp() override {
        std::filesystem::create_directories(static_dir_);
        std::ofstream(static_dir_ / "index.html") << "<html></html>";
        // MANUAL, with risk limits, and a broker this engine built: no connector in this build makes
        // one. All before the server starts, as the engine has it: the server reads them from its
        // own thread.
        env_.add_strategy(manual_, nlohmann::json{{"instruments", {"Z*"}}});
        RiskLimits limits;
        limits.max_position_size = to_qty_t(1.0);
        env_.risk_.set_limits(ManualStrategy::ID, limits);
        BrokerStatusRegistry::instance().set_name(BROKER, "Alpaca");
        producer_ = env_.mux_.add_producer(env_.mux_.producer_count(), 1u << 16, 4096);
        ASSERT_NO_FATAL_FAILURE(free_port(port_));
        ASSERT_TRUE(server_.initialize(nlohmann::json{{"web_server_port", port_},
                                                      {"web_server_static_path", static_dir_.string()},
                                                      {"web_server_ladder_release_ms", release_ms_},
                                                      {"web_server_workspaces_file", (static_dir_ / "workspaces.json").string()}},
                                       environment_, sim_control_));
        server_.start();
        ASSERT_TRUE(wait_until_listening());
    }

    void TearDown() override {
        server_.stop();
        auto& brokers = BrokerStatusRegistry::instance();
        brokers.set_order_connected(BROKER, false);
        brokers.set_order_enabled(BROKER, false);
        brokers.set_md_connected(BROKER, false);
        brokers.set_md_enabled(BROKER, false);
        brokers.set_name(BROKER, "");
        std::error_code ignored;
        std::filesystem::remove_all(static_dir_, ignored);
    }

    bool wait_until_listening() const {
        for (int i = 0; i < 100; ++i) {
            if (RawClient(port_).connected()) {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        return false;
    }

    static constexpr BrokerId BROKER = BrokerId::ALPACA;
    static std::string order(double quantity) {
        return R"({"instrument":"ZNZ6","broker_id":)" + std::to_string(static_cast<int>(BROKER)) +
               R"(,"side":"buy","type":"limit","price":110.5,"quantity":)" + std::to_string(quantity) + "}";
    }

    static constexpr std::string_view SUBSCRIBE_ZNZ6 = R"({"type":"subscribe","channel":"level2","instrument":"ZNZ6"})";
    static constexpr std::string_view UNSUBSCRIBE_ZNZ6 = R"({"type":"unsubscribe","channel":"level2","instrument":"ZNZ6"})";
    static constexpr std::string_view SUBSCRIBE_INSTRUMENTS = R"({"type":"subscribe","channel":"instruments"})";

    // The next message `browser` reads, or null.
    static nlohmann::json next(RawClient& browser) {
        const auto text = browser.read_text(std::chrono::seconds(5));
        return text ? nlohmann::json::parse(*text) : nlohmann::json();
    }

    // Whether nothing reached `browser` in between: a ping's pong is the next message.
    static bool nothing_came(RawClient& browser) {
        if (!browser.send_text(R"({"type":"ping"})")) {
            return false;
        }
        const auto message = next(browser);
        return message.is_object() && message.value("type", "") == "pong";
    }

    // BROKER's ack of a ZNZ6 buy. With no `cid`, it names the order by `oid` alone.
    void publish_ack(const std::string& cid, const std::string& oid, OrderStatus status, double price, double quantity) {
        EventSerializer::publish<OrderAckEvent>(*producer_, [&](OrderAckEvent& event) {
            event.broker_id = BROKER;
            event.set_instrument("ZNZ6");
            event.set_client_order_id(cid.c_str());
            event.set_order_id(oid.c_str());
            event.side = Side::BUY;
            event.price = to_price_t(price);
            event.quantity = to_qty_t(quantity);
            event.status = status;
        });
    }

    // The order_update messages `browser` is sent: `count` of them, then any more before a ping's
    // pong. The server reads the bus in order, so what was published ahead of the last one counted
    // has been read.
    static std::vector<nlohmann::json> order_updates(RawClient& browser, size_t count) {
        std::vector<nlohmann::json> sent;
        while (sent.size() < count) {
            const auto message = next(browser);
            if (!message.is_object()) {
                break;
            }
            if (message["type"] == "order_update") {
                sent.push_back(message);
            }
        }
        EXPECT_TRUE(browser.send_text(R"({"type":"ping"})"));
        for (auto message = next(browser); message.is_object() && message["type"] != "pong"; message = next(browser)) {
            if (message["type"] == "order_update") {
                sent.push_back(message);
            }
        }
        return sent;
    }

    // What /api/orders lists.
    nlohmann::json open_orders() const {
        RawClient client(port_);
        EXPECT_TRUE(client.get("/api/orders", "HTTP/1.1 200 OK\r\n")) << client.head();
        return nlohmann::json::parse(client.body());
    }

    // The next hold or release the server put on the bus within `timeout`, read from `cursor_`.
    std::optional<LadderSubscriptionEvent> next_ladder_event(std::chrono::milliseconds timeout) {
        for (const auto deadline = std::chrono::steady_clock::now() + timeout;
             std::chrono::steady_clock::now() < deadline;) {
            if (auto record = env_.mux_.read(cursor_)) {
                const auto* event = reinterpret_cast<const Event*>(record.data);
                if (event->type == EventType::LADDER_SUBSCRIPTION) {
                    return *reinterpret_cast<const LadderSubscriptionEvent*>(event);
                }
            } else {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        }
        return std::nullopt;
    }

    // A snapshot of ZNZ6 from BROKER, `per_side` levels deep.
    void publish_znz6(uint16_t per_side) {
        EventSerializer::publish<Level2UpdateEvent>(
            *producer_, sizeof(Level2UpdateEvent) + 2 * per_side * sizeof(PriceLevel), [&](Level2UpdateEvent& event) {
                event.broker_id = BROKER;
                event.set_instrument("ZNZ6");
                event.is_snapshot = true;
                event.num_levels = static_cast<uint16_t>(2 * per_side);
                for (uint16_t i = 0; i < per_side; ++i) {
                    event.levels[2 * i] = PriceLevel(to_price_t(110.0 - i / 64.0), to_qty_t(1000.0 + i), Side::BUY);
                    event.levels[2 * i + 1] = PriceLevel(to_price_t(110.5 + i / 64.0), to_qty_t(1000.0 + i), Side::SELL);
                }
            });
    }

    // How many levels `browser` is sent as it subscribes to ZNZ6, or nothing.
    static std::optional<size_t> subscribed_levels(RawClient& browser) {
        if (!browser.send_text(SUBSCRIBE_ZNZ6)) {
            return std::nullopt;
        }
        while (const auto text = browser.read_text(std::chrono::seconds(2))) {
            const auto message = nlohmann::json::parse(*text);
            if (message["type"] == "level2") {
                return message["levels"].size();
            }
        }
        return std::nullopt;
    }

    // Subscribes `browser` to ZNZ6 until it is sent `levels`, once the server has read what was
    // published.
    static bool wait_for_levels(RawClient& browser, size_t levels) {
        for (const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
             std::chrono::steady_clock::now() < deadline;) {
            if (subscribed_levels(browser) == levels) {
                return true;
            }
        }
        return false;
    }

    uint16_t port_ = 0;
    uint64_t release_ms_ = 50;   // web_server_ladder_release_ms
    std::string environment_{PRODUCTION_ENVIRONMENT};   // the config's top-level "environment"
    SimControlConfig sim_control_;
    std::filesystem::path static_dir_ = std::filesystem::temp_directory_path() /
        ("slick-trader-http-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    test::StrategyManagerFixture env_;
    // A broker's end of the bus the server reads. Added before the server starts, as producers are.
    std::shared_ptr<slick::stream_buffer_multiplexer::producer_buffer> producer_;
    uint64_t cursor_ = env_.mux_.initial_reading_index();   // where next_ladder_event() reads the bus
    std::shared_ptr<ManualStrategy> manual_ = std::make_shared<ManualStrategy>();
    WebServer server_{"", env_.manager_, env_.positions_, env_.pnl_, env_.risk_, env_.mux_};
};

} // namespace

// Static files went out with max-age=3600, so a page reloaded after the engine was rebuilt ran
// the scripts the browser had kept.
TEST_F(WebServerHttpTest, StaticFilesAreNotKept) {
    RawClient browser(port_);
    ASSERT_TRUE(browser.get("/index.html", "HTTP/1.1 200")) << browser.head();
    EXPECT_NE(browser.head().find("Cache-Control: no-cache"), std::string::npos) << browser.head();
    EXPECT_EQ(browser.head().find("max-age"), std::string::npos) << browser.head();
}

// The app's helper grouped windows by the browser's name for them, which came from the host alone,
// so two dashboards' windows came to the front together. Each now opens at a path of its own,
// which the browser names its windows after.
TEST_F(WebServerHttpTest, AnAppPathOpensTheDashboardGrouped) {
    RawClient browser(port_);
    ASSERT_TRUE(browser.get("/app/0123abcd/", "HTTP/1.1 302")) << browser.head();
    EXPECT_NE(browser.head().find("Location: /?grouped"), std::string::npos) << browser.head();
}

// An API error went out as 200 OK: send_json_response() wrote the CORS headers before the
// status, and uWS sends 200 with the first header written ahead of one. The dashboard took an
// order the server refused for one it had sent. Then its status line had no reason phrase.
TEST_F(WebServerHttpTest, AnApiErrorKeepsItsStatus) {
    RawClient client(port_);
    EXPECT_TRUE(client.post("/api/orders", R"({"instrument":"ZNZ6","broker_id":0,"side":"buy","quantity":1})",
                            "HTTP/1.1 400 Bad Request\r\n"))
        << client.head();
}

// broker_id was read into a byte, so an order for broker 256 + n went to broker n.
TEST_F(WebServerHttpTest, ABrokerIdPastAByteNamesNoBroker) {
    RawClient client(port_);
    const std::string order = R"({"instrument":"ZNZ6","broker_id":)" + std::to_string(256 + static_cast<int>(BROKER)) +
                              R"(,"side":"buy","quantity":1})";
    EXPECT_TRUE(client.post("/api/orders", order, "HTTP/1.1 400 Bad Request\r\n")) << client.head();
}

// An order for a broker that cannot take one now is turned down with why, as unavailable.
TEST_F(WebServerHttpTest, AnOrderForABrokerThatTakesNoneNowIs503) {
    RawClient client(port_);
    EXPECT_TRUE(client.post("/api/orders", order(1), "HTTP/1.1 503 Service Unavailable\r\n")) << client.head();
}

// An order MANUAL's risk limits turned down was answered 202 "Order submitted successfully", and
// the dashboard showed it sent. It is now refused, with the reason.
TEST_F(WebServerHttpTest, AnOrderTurnedDownBeforeItLeavesIs422) {
    auto& brokers = BrokerStatusRegistry::instance();
    brokers.set_order_enabled(BROKER, true);
    brokers.set_order_connected(BROKER, true);

    RawClient refused(port_);
    EXPECT_TRUE(refused.post("/api/orders", order(5), "HTTP/1.1 422 Unprocessable Content\r\n")) << refused.head();
    RawClient sent(port_);
    EXPECT_TRUE(sent.post("/api/orders", order(1), "HTTP/1.1 202 Accepted\r\n")) << sent.head();
}

// Each time MANUAL listed instruments, every dashboard refetched every strategy, each with every
// instrument it held: a channel's worth, again and again. The ladder's list now comes over the
// WebSocket to a page that asks, all of it and then what MANUAL lists since, each with its broker
// tick and smallest order, and /api/strategies leaves it out. It names MANUAL "builtin", as it is no plugin.
TEST_F(WebServerHttpTest, TheLadderListComesWholeWhenAskedThenWhatIsNew) {
    // From this thread, as the StrategyManager's worker lists while the server reads.
    ASSERT_TRUE(manual_->add_listing(BrokerId::CME, "ZNZ6", to_price_t(0.015625), to_qty_t(1)));
    const int cme = static_cast<int>(BrokerId::CME);
    const int ice = static_cast<int>(BrokerId::ICE);

    RawClient browser(port_);
    ASSERT_TRUE(browser.upgrade());
    EXPECT_EQ(next(browser)["type"], "welcome");
    ASSERT_TRUE(browser.send_text(SUBSCRIBE_INSTRUMENTS));
    EXPECT_EQ(next(browser), (nlohmann::json{{"type", "instruments"}, {"instruments", {{"ZNZ6", {cme, 0.015625, 1}}}}}));

    ASSERT_TRUE(manual_->add_listing(BrokerId::ICE, "ZBZ6", to_price_t(0.01), to_qty_t(0.5)));
    // ZNZ6 may come again, listed before the server last told its dashboards: one that asked
    // since gets it twice, and the ladder takes it once.
    nlohmann::json added = nlohmann::json::object();
    while (!added.contains("ZBZ6")) {
        auto message = next(browser);
        ASSERT_EQ(message["type"], "instruments_added") << message.dump();
        added.update(message["instruments"]);
    }
    EXPECT_EQ(added["ZBZ6"], (nlohmann::json{ice, 0.01, 0.5}));
    added.erase("ZNZ6");
    EXPECT_EQ(added.size(), 1u) << added.dump();

    RawClient client(port_);
    ASSERT_TRUE(client.get("/api/strategies", "HTTP/1.1 200 OK\r\n")) << client.head();
    const auto strategies = nlohmann::json::parse(client.body());
    ASSERT_EQ(strategies.size(), 1u) << client.body();
    EXPECT_EQ(strategies[0].value("type", ""), "builtin");
    EXPECT_FALSE(strategies[0].contains("instruments"));
    EXPECT_FALSE(strategies[0].contains("instrument_brokers"));
}


// The list runs to megabytes with MANUAL on "*", and went to every window as it connected: an
// Orders or Fills window has no ladder. It goes only to a page that asks.
TEST_F(WebServerHttpTest, AClientNotAskingGetsNoInstruments) {
    ASSERT_TRUE(manual_->add_listing(BrokerId::CME, "ZNZ6"));
    RawClient browser(port_);
    ASSERT_TRUE(browser.upgrade());
    EXPECT_EQ(next(browser)["type"], "welcome");
    EXPECT_TRUE(nothing_came(browser));

    ASSERT_TRUE(manual_->add_listing(BrokerId::CME, "ZBZ6"));
    std::this_thread::sleep_for(std::chrono::milliseconds(400));   // past the 250 ms instruments_added wait
    EXPECT_TRUE(nothing_came(browser));
}

// MANUAL subscribed every instrument it took on, with no ladder showing any. The first ladder on
// one of MANUAL's has it held at its broker now, and the last letting go has it released, after
// web_server_ladder_release_ms. A second ladder, and the first one's going, ask for nothing.
TEST_F(WebServerHttpTest, ALadderOnAListedInstrumentHoldsItAndReleasesItAfterTheGrace) {
    ASSERT_TRUE(manual_->add_listing(BrokerId::CME, "ZNZ6"));
    RawClient first(port_);
    RawClient second(port_);
    ASSERT_TRUE(first.upgrade());
    ASSERT_TRUE(second.upgrade());
    ASSERT_EQ(subscribed_levels(first), 0u);

    const auto held = next_ladder_event(std::chrono::seconds(5));
    ASSERT_TRUE(held) << "no hold was asked for";
    EXPECT_TRUE(held->subscribe);
    EXPECT_EQ(held->broker_id, BrokerId::CME);
    EXPECT_EQ(std::string_view(held->instrument), "ZNZ6");

    ASSERT_EQ(subscribed_levels(second), 0u);
    first.close();
    EXPECT_FALSE(next_ladder_event(std::chrono::milliseconds(300))) << "released while a ladder showed it";

    ASSERT_TRUE(second.send_text(UNSUBSCRIBE_ZNZ6));
    const auto released = next_ladder_event(std::chrono::seconds(5));
    ASSERT_TRUE(released) << "never released";
    EXPECT_FALSE(released->subscribe);
    EXPECT_EQ(std::string_view(released->instrument), "ZNZ6");
    EXPECT_FALSE(next_ladder_event(std::chrono::milliseconds(300)));
}

// A strategy's instrument, and one nobody lists, stream without a hold.
TEST_F(WebServerHttpTest, AnInstrumentMANUALDoesNotListIsWatchedAlone) {
    RawClient browser(port_);
    ASSERT_TRUE(browser.upgrade());
    ASSERT_EQ(subscribed_levels(browser), 0u);
    EXPECT_FALSE(next_ladder_event(std::chrono::milliseconds(300)));
}

namespace {

// Holds for longer than the test runs.
class WebServerLongGraceTest : public WebServerHttpTest {
protected:
    WebServerLongGraceTest() { release_ms_ = 60'000; }
};

} // namespace

// A ladder reloaded, or switched back, within the grace finds its instrument still held: nothing is
// asked of its broker again.
TEST_F(WebServerLongGraceTest, AReturnWithinTheGraceKeepsTheHold) {
    ASSERT_TRUE(manual_->add_listing(BrokerId::CME, "ZNZ6"));
    RawClient browser(port_);
    ASSERT_TRUE(browser.upgrade());
    ASSERT_EQ(subscribed_levels(browser), 0u);
    ASSERT_TRUE(next_ladder_event(std::chrono::seconds(5)));

    ASSERT_TRUE(browser.send_text(UNSUBSCRIBE_ZNZ6));
    ASSERT_EQ(subscribed_levels(browser), 0u);
    browser.close();
    RawClient reloaded(port_);
    ASSERT_TRUE(reloaded.upgrade());
    ASSERT_EQ(subscribed_levels(reloaded), 0u);
    EXPECT_FALSE(next_ladder_event(std::chrono::milliseconds(300))) << "held or released again";
}

// The dashboard shows the engine's version, read from /api/health.
TEST_F(WebServerHttpTest, HealthNamesTheVersion) {
    RawClient client(port_);
    ASSERT_TRUE(client.get("/api/health", "HTTP/1.1 200")) << client.head();
    EXPECT_EQ(nlohmann::json::parse(client.body()),
              (nlohmann::json{{"status", "ok"},
                              {"version", SLICK_TRADER_VERSION},
                              {"environment", "Production"},
                              {"production", true}}));
}

namespace {

class WebServerSimTest : public WebServerHttpTest {
protected:
    WebServerSimTest() { environment_ = "Sim"; }
};

} // namespace

// Off production, every dashboard window shows a bar naming the environment, read from /api/health.
TEST_F(WebServerSimTest, HealthNamesAnEnvironmentThatIsNotProduction) {
    RawClient client(port_);
    ASSERT_TRUE(client.get("/api/health", "HTTP/1.1 200")) << client.head();
    const auto health = nlohmann::json::parse(client.body());
    EXPECT_EQ(health.value("environment", ""), "Sim");
    EXPECT_EQ(health.value("production", true), false);
}

namespace {

constexpr const char* FEED_READY =
    "pcap/cme/310: READY 0.0%, capture 2026-11-06T00:30:00.000Z, window 2026-11-06T00:30:00.000Z.."
    "2026-11-06T01:30:00.000Z, speed 1";

// FEED_READY in another state.
std::string feed_in(std::string_view state) {
    std::string feed(FEED_READY);
    return feed.replace(feed.find("READY"), 5, state);
}

// In Sim, with slick-sim's CLI port at sim_port_: nothing is on it until a test makes sim_.
class WebServerSimControlTest : public WebServerSimTest {
protected:
    void SetUp() override {
        ASSERT_NO_FATAL_FAILURE(free_port(sim_port_));
        sim_control_ = {"127.0.0.1", sim_port_};
        start_sim();
        WebServerSimTest::SetUp();
    }
    virtual void start_sim() { sim_.emplace(sim_port_); }

    nlohmann::json get(const std::string& path) const {
        RawClient client(port_);
        EXPECT_TRUE(client.get(path, "HTTP/1.1 200")) << client.head();
        return nlohmann::json::parse(client.body());
    }
    // POSTs a start, and returns the status line's code.
    std::string post_replay() const {
        RawClient client(port_);
        (void)client.post("/api/sim/replay", "{}", "");
        return client.head().substr(0, std::string_view("HTTP/1.1 200").size());
    }
    // /api/sim, once `done` of it, or as it is after 10 s: one that came before the server's first
    // connection, or the link's retry, takes a while.
    template <typename Done>
    nlohmann::json wait_for(Done&& done) const {
        auto sim = get("/api/sim");
        for (int i = 0; i < 200 && !done(sim); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            sim = get("/api/sim");
        }
        return sim;
    }
    nlohmann::json wait_connected() const {
        return wait_for([](const auto& sim) { return sim["connected"] == true; });
    }
    nlohmann::json wait_state(const char* state) const {
        return wait_for([&](const auto& sim) { return !sim["feeds"].empty() && sim["feeds"][0]["state"] == state; });
    }
    // The next message of `type` `browser` is sent, or null.
    static nlohmann::json next_of(RawClient& browser, const char* type) {
        auto message = next(browser);
        while (message.is_object() && message["type"] != type) {
            message = next(browser);
        }
        return message;
    }

    uint16_t sim_port_ = 0;
    std::optional<FakeSim> sim_;
};

class WebServerSimVersionTest : public WebServerSimControlTest {
protected:
    void start_sim() override {
        WebServerSimControlTest::start_sim();
        sim_->set_version("0.11.0");
    }
};

class WebServerNoSimTest : public WebServerSimControlTest {
protected:
    void start_sim() override {}
};

} // namespace

// slick-sim with no feed is a plain Sim.
TEST_F(WebServerSimControlTest, WithNoFeedItStaysSim) {
    const auto sim = wait_connected();
    EXPECT_EQ(sim["enabled"], true);
    EXPECT_EQ(sim["connected"], true);
    EXPECT_EQ(sim["version"], "");   // too old to say
    EXPECT_EQ(sim["pcap"], false);
    EXPECT_TRUE(sim["live_feeds"].empty());
    EXPECT_EQ(sim["can_start"], false);
    EXPECT_EQ(sim["environment"], "Sim");
    EXPECT_EQ(sim["address"], "127.0.0.1:" + std::to_string(sim_port_));
    EXPECT_EQ(get("/api/health")["environment"], "Sim");
    EXPECT_EQ(post_replay(), "HTTP/1.1 409");
    EXPECT_EQ(sim_->starts(), 0);
}

// Once it has one, the environment is Historical Sim, and every window hears.
TEST_F(WebServerSimControlTest, PcapFeedsMakeItHistoricalSim) {
    ASSERT_EQ(wait_connected()["connected"], true);
    RawClient browser(port_);
    ASSERT_TRUE(browser.upgrade());
    EXPECT_EQ(next_of(browser, "sim_status")["environment"], "Sim");   // as it connects

    sim_->set_status(true, FEED_READY);
    auto status = next_of(browser, "sim_status");
    ASSERT_TRUE(status.is_object());
    EXPECT_EQ(status["environment"], "Historical Sim");   // from the list on, a round trip before the status
    if (status["feeds"].empty()) {
        status = next_of(browser, "sim_status");
        ASSERT_TRUE(status.is_object());
        EXPECT_EQ(status["environment"], "Historical Sim");
    }
    EXPECT_EQ(status["can_start"], true);
    ASSERT_EQ(status["feeds"].size(), 1u);
    EXPECT_EQ(status["feeds"][0]["name"], "cme/310");
    EXPECT_EQ(status["feeds"][0]["state"], "READY");
    const auto health = get("/api/health");
    EXPECT_EQ(health["environment"], "Historical Sim");
    EXPECT_EQ(health["production"], false);
}

// A live feed makes it Live Sim, which another exchange's pcap feeds don't change: they still replay.
TEST_F(WebServerSimControlTest, LiveFeedsMakeItLiveSim) {
    ASSERT_EQ(wait_connected()["connected"], true);
    sim_->set_live("live coinbase\nlive cme/equity\nlive cme/equity");
    const auto live = wait_for([](const auto& sim) { return sim["environment"] != "Sim"; });
    EXPECT_EQ(live["environment"], "Live Sim");
    EXPECT_EQ(live["live_feeds"], (nlohmann::json{"coinbase", "cme/equity"}));
    EXPECT_EQ(live["pcap"], false);
    EXPECT_EQ(get("/api/health")["environment"], "Live Sim");
    EXPECT_EQ(get("/api/health")["production"], false);
    EXPECT_EQ(post_replay(), "HTTP/1.1 409");

    sim_->set_status(true, FEED_READY);
    const auto both = wait_state("READY");
    EXPECT_EQ(both["environment"], "Live Sim");
    EXPECT_EQ(both["pcap"], true);
    EXPECT_EQ(post_replay(), "HTTP/1.1 202");
}

TEST_F(WebServerSimVersionTest, ServesSlickSimsVersion) {
    EXPECT_EQ(wait_connected()["version"], "0.11.0");
    RawClient browser(port_);
    ASSERT_TRUE(browser.upgrade());
    EXPECT_EQ(next_of(browser, "sim_status")["version"], "0.11.0");
}

// With no pcap feed it's asked once a connection. A link slick-sim closes for its silence is made again
// at once, so no window hears of it; one that can't be is shown as dropped.
TEST_F(WebServerSimVersionTest, WithNoPcapFeedItIsAskedOnce) {
    sim_->set_live("live coinbase");
    const auto live = wait_for([](const auto& sim) { return sim["environment"] == "Live Sim"; });
    ASSERT_EQ(live["connected"], true);
    EXPECT_EQ(live["version"], "0.11.0");
    const int lists = sim_->lists();
    const int connections = sim_->connections();
    std::this_thread::sleep_for(std::chrono::milliseconds(2500));
    EXPECT_EQ(sim_->lists(), lists);
    EXPECT_EQ(sim_->statuses(), 0);

    RawClient browser(port_);
    ASSERT_TRUE(browser.upgrade());
    EXPECT_EQ(next_of(browser, "sim_status")["connected"], true);
    sim_->drop_client();
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);   // before a paced retry
    while (sim_->lists() == lists && std::chrono::steady_clock::now() < deadline) {
        EXPECT_EQ(get("/api/sim")["connected"], true);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_EQ(sim_->lists(), lists + 1);
    EXPECT_EQ(sim_->connections(), connections + 1);
    // The version's and the list's, with no drop before them: one sim_status when both replies come in
    // one read, two when they don't, as on Windows.
    const auto back = next_of(browser, "sim_status");
    ASSERT_TRUE(back.is_object());
    EXPECT_EQ(back["connected"], true);
    EXPECT_EQ(back["version"], "0.11.0");

    sim_.reset();
    auto gone = next_of(browser, "sim_status");
    if (gone.is_object() && gone["connected"] == true) {   // the list's, after the version's
        EXPECT_EQ(gone["version"], "0.11.0");
        gone = next_of(browser, "sim_status");
    }
    ASSERT_TRUE(gone.is_object());
    EXPECT_EQ(gone["connected"], false);
    EXPECT_EQ(gone["version"], "");
    EXPECT_EQ(gone["environment"], "Live Sim");
    sim_.emplace(sim_port_);
    EXPECT_EQ(wait_connected()["environment"], "Sim");
}

// With pcap feeds it watches them: the status isn't asked for, and each change slick-sim sends reaches
// the windows.
TEST_F(WebServerSimControlTest, WithPcapFeedsItWatchesThem) {
    sim_->set_status(true, FEED_READY);
    ASSERT_EQ(wait_state("READY")["connected"], true);
    const int watches = sim_->watches();
    const int lists = sim_->lists();
    EXPECT_GE(watches, 1);
    RawClient browser(port_);
    ASSERT_TRUE(browser.upgrade());
    EXPECT_EQ(next_of(browser, "sim_status")["feeds"][0]["state"], "READY");   // as it connects
    std::this_thread::sleep_for(std::chrono::milliseconds(2500));
    EXPECT_EQ(sim_->statuses(), 0);
    EXPECT_EQ(sim_->watches(), watches);
    EXPECT_EQ(sim_->lists(), lists);

    sim_->set_status(true, feed_in("FINISHED"));
    const auto status = next_of(browser, "sim_status");
    ASSERT_TRUE(status.is_object());
    EXPECT_EQ(status["feeds"][0]["state"], "FINISHED");
}

TEST_F(WebServerSimControlTest, ASlickSimTooOldToWatchIsAskedEachSecond) {
    sim_->set_no_watch();
    sim_->set_status(true, FEED_READY);
    EXPECT_EQ(wait_state("READY")["error"], "");
    sim_->set_status(true, feed_in("FINISHED"));
    EXPECT_EQ(wait_state("FINISHED")["feeds"][0]["state"], "FINISHED");
    EXPECT_GT(sim_->statuses(), 0);
}

TEST_F(WebServerSimControlTest, ASlickSimTooOldToListItsFeedsSaysSo) {
    sim_->set_too_old();
    const auto sim = wait_for([](const auto& sim) { return sim.value("error", "") != ""; });
    EXPECT_EQ(sim["error"], "too old to list its feeds, update it");
    EXPECT_EQ(sim["environment"], "Sim");
    EXPECT_EQ(post_replay(), "HTTP/1.1 409");
}

TEST_F(WebServerSimControlTest, TheReplayStartsOnceAndEveryWindowHears) {
    sim_->set_status(true, FEED_READY);
    ASSERT_EQ(wait_state("READY")["can_start"], true);
    RawClient browser(port_);
    ASSERT_TRUE(browser.upgrade());
    EXPECT_EQ(post_replay(), "HTTP/1.1 202");
    EXPECT_EQ(post_replay(), "HTTP/1.1 409");   // a double click
    const auto answer = next_of(browser, "sim_replay");
    ASSERT_TRUE(answer.is_object());
    EXPECT_EQ(answer["ok"], true);
    const auto sim = wait_state("REPLAYING");
    EXPECT_EQ(sim["feeds"][0]["state"], "REPLAYING");
    EXPECT_EQ(sim["start_blocked"], "Replaying");
    EXPECT_EQ(sim_->starts(), 1);
}

TEST_F(WebServerSimControlTest, AFeedNotReadyRefusesTheStart) {
    std::string loading = feed_in("SYNCING");
    sim_->set_status(true, std::string(FEED_READY) + "\n" + loading.replace(loading.find("310"), 3, "320"));
    ASSERT_EQ(wait_state("READY")["start_blocked"], "1 of 2 feeds ready");
    EXPECT_EQ(post_replay(), "HTTP/1.1 409");
    EXPECT_EQ(sim_->starts(), 0);
}

// slick-sim cuts a long answer at a byte count, inside a character when one is there: dump() threw
// on it in a uWS callback, where nothing catches.
TEST_F(WebServerSimControlTest, AnAnswerCutInsideACharacterIsServed) {
    sim_->set_status(true, std::string(FEED_READY) + " - caf\xC3");
    EXPECT_EQ(wait_state("READY")["feeds"][0]["message"], "caf\xEF\xBF\xBD");
    sim_->set_status(false, "broken \xC3");
    EXPECT_EQ(wait_for([](const auto& sim) { return sim["error"] != ""; })["error"], "broken \xEF\xBF\xBD");
    EXPECT_EQ(post_replay(), "HTTP/1.1 409");
}

// A slick-sim that goes keeps the environment it made, and one that comes back is found again.
TEST_F(WebServerSimControlTest, TheLinkComesBackAfterSlickSimDoes) {
    sim_->set_status(true, FEED_READY);
    ASSERT_EQ(wait_state("READY")["connected"], true);
    sim_.reset();
    const auto gone = wait_for([](const auto& sim) { return sim["connected"] == false; });
    EXPECT_EQ(gone["connected"], false);
    EXPECT_TRUE(gone["feeds"].empty());
    EXPECT_EQ(gone["environment"], "Historical Sim");
    EXPECT_EQ(post_replay(), "HTTP/1.1 503");

    sim_.emplace(sim_port_);   // with no feed this time
    const auto back = wait_for([](const auto& sim) { return sim["connected"] == true; });
    EXPECT_EQ(back["connected"], true);
    EXPECT_EQ(back["environment"], "Sim");
    EXPECT_EQ(get("/api/health")["environment"], "Sim");
}

TEST_F(WebServerNoSimTest, WithNoSlickSimThereItServesAndStops) {
    const auto sim = get("/api/sim");
    EXPECT_EQ(sim["enabled"], true);
    EXPECT_EQ(sim["connected"], false);
    EXPECT_EQ(get("/api/health")["environment"], "Sim");
    EXPECT_EQ(post_replay(), "HTTP/1.1 503");
    server_.stop();
    EXPECT_FALSE(server_.is_running());
}

// Off Sim there is no link: nothing to show, and nothing to start.
TEST_F(WebServerHttpTest, OffSimThereIsNoSimControl) {
    RawClient client(port_);
    ASSERT_TRUE(client.get("/api/sim", "HTTP/1.1 200")) << client.head();
    EXPECT_EQ(nlohmann::json::parse(client.body()),
              (nlohmann::json{{"enabled", false}, {"environment", "Production"}}));
    EXPECT_TRUE(client.post("/api/sim/replay", "{}", "HTTP/1.1 404")) << client.head();
}

// A broker's reason is cut at a byte count, and may not be UTF-8 at all: dump() threw on it, which ended
// the server's thread, and the process in a debug build.
TEST_F(WebServerHttpTest, ARejectReasonThatIsNotUtf8ReachesTheBrowser) {
    RawClient browser(port_);
    ASSERT_TRUE(browser.upgrade());
    EventSerializer::publish<OrderRejectEvent>(*producer_, [](OrderRejectEvent& event) {
        event.broker_id = BROKER;
        event.set_client_order_id("r1");
        event.set_reason("caf\xC3");
    });
    const auto updates = order_updates(browser, 1);
    ASSERT_EQ(updates.size(), 1u);
    EXPECT_EQ(updates[0]["event"], "reject");
    EXPECT_EQ(updates[0]["reason"], "caf\xEF\xBF\xBD");
}

// The dashboard saves, lists, opens and deletes workspaces by name, and each change reaches the file.
TEST_F(WebServerHttpTest, WorkspacesAreSavedListedAndDeleted) {
    const nlohmann::json windows = {{{"tool", "ladder"}, {"left", -1280}, {"top", 40}, {"width", 360}, {"height", 720},
                                     {"params", {{"instrument", "ZNZ6"}}}}};
    {
        RawClient client(port_);
        ASSERT_TRUE(client.put("/api/workspaces", nlohmann::json{{"name", "Morning"}, {"windows", windows}}.dump(),
                               "HTTP/1.1 200")) << client.head() << client.body();
    }
    {
        RawClient client(port_);
        ASSERT_TRUE(client.get("/api/workspaces", "HTTP/1.1 200")) << client.head();
        const auto doc = nlohmann::json::parse(client.body());
        EXPECT_EQ(doc["last"], "Morning");
        EXPECT_EQ(doc["workspaces"]["Morning"]["windows"], windows);
        EXPECT_EQ(doc["workspaces"]["Default"]["windows"], nlohmann::json::array());
    }
    {
        RawClient client(port_);
        ASSERT_TRUE(client.put("/api/workspaces/last", R"({"name":"Default"})", "HTTP/1.1 200")) << client.body();
    }
    {
        RawClient client(port_);
        EXPECT_TRUE(client.put("/api/workspaces/last", R"({"name":"Nope"})", "HTTP/1.1 404")) << client.head();
    }
    {
        RawClient client(port_);
        EXPECT_TRUE(client.del("/api/workspaces", R"({"name":"Default"})", "HTTP/1.1 400")) << client.head();
    }
    {
        RawClient client(port_);
        EXPECT_TRUE(client.put("/api/workspaces", R"({"name":"Bad","windows":[{"tool":"ladder"}]})", "HTTP/1.1 400"))
            << client.head();
    }
    {
        RawClient client(port_);
        ASSERT_TRUE(client.del("/api/workspaces", R"({"name":"Morning"})", "HTTP/1.1 200")) << client.body();
    }
    std::ifstream in(static_dir_ / "workspaces.json");
    const auto file = nlohmann::json::parse(in);
    EXPECT_EQ(file["last"], "Default");
    EXPECT_FALSE(file["workspaces"].contains("Morning"));
}

// A Fills window opened late had nothing to show: fills went out over the WebSocket alone, and named
// no strategy. The server keeps the last ones for /api/fills, each with the seq it was sent with.
TEST_F(WebServerHttpTest, AFillIsListedAndBroadcastWithItsSeq) {
    RawClient browser(port_);
    ASSERT_TRUE(browser.upgrade());
    EXPECT_EQ(next(browser)["type"], "welcome");

    EventSerializer::publish<OrderAckEvent>(*producer_, [](OrderAckEvent& ack) {
        ack.broker_id = BROKER;
        ack.set_instrument("ZNZ6");
        ack.set_client_order_id("MANUAL_1");
        ack.set_order_id("OID1");
        ack.side = Side::BUY;
        ack.price = to_price_t(110.5);
        ack.quantity = to_qty_t(2.0);
    });
    EventSerializer::publish<OrderFillEvent>(*producer_, [](OrderFillEvent& fill) {
        fill.broker_id = BROKER;
        fill.set_instrument("ZNZ6");
        fill.set_client_order_id("MANUAL_1");
        fill.set_order_id("OID1");
        fill.set_fill_id("F1");
        fill.side = Side::BUY;
        fill.fill_price = to_price_t(110.5);
        fill.fill_quantity = to_qty_t(1.0);
        fill.remaining_quantity = to_qty_t(1.0);
    });

    nlohmann::json sent = nlohmann::json::object();
    for (int i = 0; i < 10 && sent.is_object() && sent.value("event", "") != "fill"; ++i) {
        sent = next(browser);
    }
    ASSERT_TRUE(sent.is_object());
    ASSERT_EQ(sent.value("event", ""), "fill") << sent.dump();
    EXPECT_EQ(sent["seq"], 1);
    EXPECT_EQ(sent["strategy_id"], "MANUAL");
    EXPECT_EQ(sent["client_order_id"], "MANUAL_1");
    EXPECT_EQ(sent["instrument"], "ZNZ6");
    EXPECT_EQ(sent["fill_id"], "F1");
    EXPECT_EQ(sent["fill_qty"], 1.0);

    RawClient client(port_);
    ASSERT_TRUE(client.get("/api/fills", "HTTP/1.1 200 OK\r\n")) << client.head();
    EXPECT_EQ(nlohmann::json::parse(client.body()), nlohmann::json::array({sent}));
}

// A broker repeating itself reached every Log window: a pending ack again with qty 0, an open ack
// with qty 0, and a cancel per report, each after the first as "CANCELLED 0@0". A cancel asked for
// here went out at once too, as "CANCELLED @", and dropped the order, so the broker's cancels that
// followed had nothing to name it with. What a browser gets now is one message per change, each
// with the order's price and qty.
TEST_F(WebServerHttpTest, AnOrderUpdateGoesOutOncePerChange) {
    RawClient browser(port_);
    ASSERT_TRUE(browser.upgrade());
    EXPECT_EQ(next(browser)["type"], "welcome");

    const auto ack = [&](const char* id, OrderStatus status, double quantity) {
        publish_ack(std::string("MANUAL_") + id, std::string("OID") + id, status, 110.5, quantity);
    };
    const auto cancel = [&] {
        EventSerializer::publish<OrderCancelEvent>(*producer_, [](OrderCancelEvent& cancel) {
            cancel.broker_id = BROKER;
            cancel.set_order_id("OID1");
            cancel.set_client_order_id("MANUAL_1");
        });
    };
    const auto updates = [&](size_t count) { return order_updates(browser, count); };

    ack("1", OrderStatus::PENDING_NEW, 2.0);
    ack("1", OrderStatus::PENDING_NEW, 0.0);
    ack("1", OrderStatus::ACKNOWLEDGED, 0.0);
    auto sent = updates(2);
    ASSERT_EQ(sent.size(), 2u) << nlohmann::json(sent).dump();
    EXPECT_EQ(sent[0]["status"], "PENDING_NEW");
    EXPECT_EQ(sent[0]["qty"], 2.0);
    EXPECT_EQ(sent[1]["status"], "ACKNOWLEDGED");
    EXPECT_EQ(sent[1]["qty"], 2.0) << "an ack's unknown qty goes out as the one known";
    EXPECT_EQ(sent[1]["price"], 110.5);

    // Asked to cancel: nothing goes out, and the order stays listed, until the broker says.
    {
        RawClient client(port_);
        ASSERT_TRUE(client.del("/api/orders/MANUAL/OID1", R"({"client_order_id":"MANUAL_1"})", "HTTP/1.1 202"))
            << client.body();
    }
    EXPECT_TRUE(updates(0).empty());
    auto orders = open_orders();
    ASSERT_EQ(orders.size(), 1u) << orders.dump();
    EXPECT_EQ(orders[0]["status"], "ACKNOWLEDGED");

    // The broker's cancel three times, then another order's ack to show they were all read.
    cancel();
    cancel();
    cancel();
    ack("2", OrderStatus::ACKNOWLEDGED, 1.0);
    sent = updates(2);
    ASSERT_EQ(sent.size(), 2u) << nlohmann::json(sent).dump();
    EXPECT_EQ(sent[0]["event"], "cancel");
    EXPECT_EQ(sent[0]["instrument"], "ZNZ6");
    EXPECT_EQ(sent[0]["side"], "buy");
    EXPECT_EQ(sent[0]["price"], 110.5);
    EXPECT_EQ(sent[0]["qty"], 2.0);
    EXPECT_EQ(sent[1]["order_id"], "OID2");
    orders = open_orders();
    ASSERT_EQ(orders.size(), 1u) << orders.dump();
    EXPECT_EQ(orders[0]["order_id"], "OID2");
}

// Coinbase's open ack can come without the client_order_id. It was dropped as noise, so an order
// its REST response had acked pending stayed pending in /api/orders. Its order_id names it now.
TEST_F(WebServerHttpTest, AnAckWithoutAClientOrderIdUpdatesItsOrder) {
    RawClient browser(port_);
    ASSERT_TRUE(browser.upgrade());
    EXPECT_EQ(next(browser)["type"], "welcome");

    publish_ack("MANUAL_1", "OID1", OrderStatus::PENDING_NEW, 110.5, 2.0);
    publish_ack("", "OID1", OrderStatus::ACKNOWLEDGED, 0.0, 0.0);
    publish_ack("", "OID9", OrderStatus::ACKNOWLEDGED, 110.5, 1.0);   // no order here: dropped
    publish_ack("MANUAL_2", "OID2", OrderStatus::ACKNOWLEDGED, 110.5, 1.0);   // shows the rest were read
    const auto sent = order_updates(browser, 3);
    ASSERT_EQ(sent.size(), 3u) << nlohmann::json(sent).dump();
    EXPECT_EQ(sent[1]["order_id"], "OID1");
    EXPECT_EQ(sent[1]["status"], "ACKNOWLEDGED");
    EXPECT_EQ(sent[1]["price"], 110.5);
    EXPECT_EQ(sent[1]["qty"], 2.0);
    EXPECT_EQ(sent[2]["order_id"], "OID2");

    const auto orders = open_orders();
    ASSERT_EQ(orders.size(), 2u) << orders.dump();
    for (const auto& order : orders) {
        EXPECT_EQ(order["status"], "ACKNOWLEDGED") << order.dump();
    }
}

// uWS drops a message for a client too far behind, and what send() said went unread: that
// client's ladder stayed short of the update for good, or its list short of an instrument. It is
// closed now, and reconnects to both whole.
//
// It was closed only once the server had answered every ask uWS had read in, each answer then
// dropped: with a deep book, 20 s and more past the drop.
TEST_F(WebServerHttpTest, AClientTooFarBehindIsClosed) {
    publish_znz6(1024);   // each subscribe is answered with 2048 levels, about 40 KB
    RawClient reader(port_);
    ASSERT_TRUE(reader.upgrade());
    ASSERT_TRUE(wait_for_levels(reader, 2048));

    // A browser that asks and asks and reads nothing, not even to see the close: reading took in
    // what the server held for it, so on a slow run it never got 16 MB behind.
    RawClient slow(port_, 4096);
    ASSERT_TRUE(slow.upgrade());
    constexpr auto CLOSED_WITHIN = std::chrono::seconds(15);
    const auto start = std::chrono::steady_clock::now();
    bool closed = false;
    while (!closed && std::chrono::steady_clock::now() - start < CLOSED_WITHIN) {
        closed = !slow.send_text(SUBSCRIBE_ZNZ6);
    }
    // A send blocked while the server is busy can fail past the limit.
    const auto took = std::chrono::steady_clock::now() - start;
    EXPECT_TRUE(closed) << "kept open, missing what uWS dropped";
    EXPECT_LT(took, CLOSED_WITHIN) << "closed only after answering what it asked past the drop";
}

// The list a dashboard gets on connect runs to megabytes with MANUAL on "*", past uWS's 64 KB
// default. A browser on a slow link still taking it in had its next message dropped and was
// closed, and got the whole list again as it reconnected, over and over. A browser megabytes
// behind is kept now. Here they are snapshots: Windows takes one big message into the socket
// whole, where a slow link would not.
TEST_F(WebServerHttpTest, ABrowserMegabytesBehindIsKept) {
    publish_znz6(256);
    RawClient reader(port_);
    ASSERT_TRUE(reader.upgrade());
    ASSERT_TRUE(wait_for_levels(reader, 512));

    RawClient slow(port_, 4096);
    ASSERT_TRUE(slow.upgrade());
    constexpr int ASKED = 300;   // about 3 MB of snapshots
    for (int i = 0; i < ASKED; ++i) {
        ASSERT_TRUE(slow.send_text(SUBSCRIBE_ZNZ6));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(500));   // answered, and none read yet
    for (int snapshots = 0; snapshots < ASKED;) {
        const auto text = slow.read_text(std::chrono::seconds(5));
        ASSERT_TRUE(text) << "closed after " << snapshots << " snapshot(s)";
        snapshots += text->starts_with(R"({"type":"level2")") ? 1 : 0;
    }
}

// A book whose broker's feed was down went to a new subscriber as a fresh snapshot, though it was
// as the feed left it. It goes out empty until the feed is back.
TEST_F(WebServerHttpTest, ABookWhoseFeedIsDownIsSentEmpty) {
    auto& brokers = BrokerStatusRegistry::instance();
    brokers.set_md_enabled(BROKER, true);
    brokers.set_md_connected(BROKER, true);
    publish_znz6(2);
    RawClient browser(port_);
    ASSERT_TRUE(browser.upgrade());
    ASSERT_TRUE(wait_for_levels(browser, 4));

    brokers.set_md_connected(BROKER, false);
    EXPECT_EQ(subscribed_levels(browser), 0u) << "sent the book as the feed left it";
    brokers.set_md_connected(BROKER, true);
    EXPECT_EQ(subscribed_levels(browser), 4u);
}

// A ladder's LTQ column: the trades of the instrument a browser watches go to it, and to it alone,
// and a ladder opened later starts from the last one, right after its book.
TEST_F(WebServerHttpTest, ATradeGoesToItsLaddersAndALaterOneStartsFromIt) {
    const auto publish_trade = [&](const char* instrument, double price, double qty, Side aggressor) {
        EventSerializer::publish<TradeEvent>(*producer_, [&](TradeEvent& event) {
            event.broker_id = BROKER;
            event.set_instrument(instrument);
            event.price = to_price_t(price);
            event.quantity = to_qty_t(qty);
            event.side = aggressor;
        });
    };
    RawClient watcher(port_);
    RawClient other(port_);
    ASSERT_TRUE(watcher.upgrade());
    ASSERT_TRUE(other.upgrade());
    EXPECT_EQ(next(other)["type"], "welcome");
    ASSERT_EQ(subscribed_levels(watcher), 0u);

    publish_trade("ESZ6", 5000.0, 1.0, Side::BUY);   // nobody watches it
    publish_trade("ZNZ6", 110.5, 3.0, Side::SELL);
    const auto trade = next(watcher);
    EXPECT_EQ(trade["type"], "trade");
    EXPECT_EQ(trade["instrument"], "ZNZ6");
    EXPECT_EQ(trade["price"], 110.5);
    EXPECT_EQ(trade["qty"], 3.0);
    EXPECT_EQ(trade["side"], 1);
    EXPECT_TRUE(nothing_came(watcher)) << "a trade of ESZ6, which it doesn't watch, went to it";
    EXPECT_TRUE(nothing_came(other)) << "a trade went to a browser with no ladder on it";

    ASSERT_EQ(subscribed_levels(other), 0u);
    const auto last = next(other);
    EXPECT_EQ(last["type"], "trade") << "a ladder opened after the trade had no LTQ";
    EXPECT_EQ(last["price"], 110.5);
    EXPECT_EQ(last["qty"], 3.0);
}

// A ladder's Work column shows MANUAL's orders and cancels them, which takes the strategy and the
// client order ID. An ack carries both, and what is left of the order.
TEST_F(WebServerHttpTest, AnAckNamesWhatACancelOfItTakes) {
    RawClient browser(port_);
    ASSERT_TRUE(browser.upgrade());
    EXPECT_EQ(next(browser)["type"], "welcome");

    publish_ack("MANUAL_1", "OID1", OrderStatus::ACKNOWLEDGED, 110.5, 2.0);    // new here
    publish_ack("MANUAL_1", "OID1", OrderStatus::ACKNOWLEDGED, 110.25, 0.0);   // its price modified
    const auto sent = order_updates(browser, 2);
    ASSERT_EQ(sent.size(), 2u) << nlohmann::json(sent).dump();
    for (const auto& ack : sent) {
        EXPECT_EQ(ack["strategy_id"], "MANUAL");
        EXPECT_EQ(ack["client_order_id"], "MANUAL_1");
        EXPECT_EQ(ack["remaining_qty"], 2.0);
    }
    EXPECT_EQ(sent[1]["price"], 110.25);
}

// A request's body reached its handler as the last chunk uWS read, alone: one that came in more
// than one, as a long MANUAL "instruments" list does, was parsed from its middle and refused.
TEST_F(WebServerHttpTest, ABodyInMoreThanOneChunkIsReadWhole) {
    auto& brokers = BrokerStatusRegistry::instance();
    brokers.set_order_enabled(BROKER, true);
    brokers.set_order_connected(BROKER, true);

    RawClient client(port_);
    EXPECT_TRUE(client.post_in_two("/api/orders", order(1), "HTTP/1.1 202 Accepted\r\n"))
        << client.head() << client.body();
}

namespace {

// Subscribes ZBZ6 at CME, and says whether that was asked of it off the thread that made it.
class ThreadBoundStrategy : public StrategyBase {
public:
    ThreadBoundStrategy() : StrategyBase("ThreadBound", "1.0.0") {}

    std::vector<SubscriptionRequest> get_subscriptions() const override {
        if (std::this_thread::get_id() != owner_) {
            asked_off_thread.store(true, std::memory_order_relaxed);
        }
        return {SubscriptionRequest(BrokerId::CME, SubscriptionType::LEVEL2, {"ZBZ6"})};
    }

    mutable std::atomic<bool> asked_off_thread{false};

private:
    const std::thread::id owner_ = std::this_thread::get_id();
};

class WebServerWithAStrategyTest : public WebServerHttpTest {
protected:
    void SetUp() override {
        env_.add_strategy(strategy_);
        WebServerHttpTest::SetUp();
    }

    std::shared_ptr<ThreadBoundStrategy> strategy_ = std::make_shared<ThreadBoundStrategy>();
};

} // namespace

namespace {

// Subscribes ZNZ6 at CME as each of `types`.
class ZNZ6Strategy : public StrategyBase {
public:
    explicit ZNZ6Strategy(std::vector<SubscriptionType> types)
        : StrategyBase("ZNZ6", "1.0.0"), types_(std::move(types)) {}

    std::vector<SubscriptionRequest> get_subscriptions() const override {
        std::vector<SubscriptionRequest> subs;
        for (const auto type : types_) {
            subs.emplace_back(BrokerId::CME, type, std::vector<std::string>{"ZNZ6"});
        }
        return subs;
    }

private:
    std::vector<SubscriptionType> types_;
};

template <SubscriptionType... TYPES>
class WebServerWithAZNZ6StrategyTest : public WebServerHttpTest {
protected:
    void SetUp() override {
        env_.add_strategy(std::make_shared<ZNZ6Strategy>(std::vector<SubscriptionType>{TYPES...}));
        WebServerHttpTest::SetUp();
    }
};

using WebServerWithAQuotingStrategyTest = WebServerWithAZNZ6StrategyTest<SubscriptionType::QUOTE>;
using WebServerWithAnOrderBookStrategyTest = WebServerWithAZNZ6StrategyTest<SubscriptionType::ORDER_BOOK>;
using WebServerWithABookAndTradesStrategyTest =
    WebServerWithAZNZ6StrategyTest<SubscriptionType::ORDER_BOOK, SubscriptionType::TRADE>;

} // namespace

// A ladder on any strategy's instrument was taken for streamed, so one a strategy only quoted got
// no book: quotes and trades stream no level 2. MANUAL holds it now, as it does any other.
TEST_F(WebServerWithAQuotingStrategyTest, ALadderHoldsTheBookOfAnInstrumentAStrategyOnlyQuotes) {
    RawClient browser(port_);
    ASSERT_TRUE(browser.upgrade());
    ASSERT_EQ(subscribed_levels(browser), 0u);

    const auto held = next_ladder_event(std::chrono::seconds(5));
    ASSERT_TRUE(held) << "no hold was asked for";
    EXPECT_TRUE(held->subscribe);
    EXPECT_EQ(held->broker_id, BrokerId::CME);
    EXPECT_EQ(std::string_view(held->instrument), "ZNZ6");
    EXPECT_EQ(held->feeds, LADDER_ALL) << "its book and its trades";
}

// A ladder on what a strategy streams as ORDER_BOOK had MANUAL hold its LEVEL2 as well. Coinbase
// serves both on one channel, so the hold's release unsubscribed the running strategy's book.
// ORDER_BOOK feeds a ladder as LEVEL2 does: the book is not held, only the trades for its LTQ.
TEST_F(WebServerWithAnOrderBookStrategyTest, ALadderOnWhatAStrategyStreamsAsAnOrderBookHoldsItsTradesAlone) {
    RawClient browser(port_);
    ASSERT_TRUE(browser.upgrade());
    ASSERT_EQ(subscribed_levels(browser), 0u);
    const auto held = next_ladder_event(std::chrono::seconds(5));
    ASSERT_TRUE(held) << "the ladder's trades were not asked for";
    EXPECT_TRUE(held->subscribe);
    EXPECT_EQ(held->feeds, LADDER_TRADES) << "MANUAL held a book a strategy streams";
}

// A strategy streaming the book and the trades leaves nothing for a ladder to hold.
TEST_F(WebServerWithABookAndTradesStrategyTest, ALadderOnWhatAStrategyStreamsWhollyHoldsNothing) {
    RawClient browser(port_);
    ASSERT_TRUE(browser.upgrade());
    ASSERT_EQ(subscribed_levels(browser), 0u);
    EXPECT_FALSE(next_ladder_event(std::chrono::milliseconds(300))) << "MANUAL held what a strategy streams";
}

// A dashboard connecting had the server call each strategy's get_subscriptions() on its own
// thread, while the StrategyManager's could be writing the same state in the strategy's
// on_config(). What they subscribe is taken once, before either thread runs.
TEST_F(WebServerWithAStrategyTest, AStrategysInstrumentsAreListedWithNoCallOffItsThread) {
    RawClient browser(port_);
    ASSERT_TRUE(browser.upgrade());
    EXPECT_EQ(next(browser)["type"], "welcome");
    ASSERT_TRUE(browser.send_text(SUBSCRIBE_INSTRUMENTS));
    EXPECT_EQ(next(browser), (nlohmann::json{{"type", "instruments"},
                                             {"instruments", {{"ZBZ6", {static_cast<int>(BrokerId::CME), 0, 0}}}}}));
    EXPECT_FALSE(strategy_->asked_off_thread.load(std::memory_order_relaxed));

    // A ladder on it streams the book the strategy subscribed, so MANUAL holds only the trades.
    ASSERT_TRUE(browser.send_text(R"({"type":"subscribe","channel":"level2","instrument":"ZBZ6"})"));
    const auto held = next_ladder_event(std::chrono::seconds(5));
    ASSERT_TRUE(held);
    EXPECT_EQ(held->feeds, LADDER_TRADES);
}

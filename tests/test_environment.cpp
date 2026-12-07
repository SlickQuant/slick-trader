// The config's environment: what counts as production, so the dashboard flags everything else.

#include <gtest/gtest.h>
#include <slick-trader/core/environment.hpp>
#include <string>

using namespace slick::trader;
using json = nlohmann::json;

TEST(EnvironmentTest, AConfigWithoutOneIsProduction) {
    std::string env = "stale";
    ASSERT_TRUE(read_environment(json::object(), env));
    EXPECT_EQ(env, PRODUCTION_ENVIRONMENT);
    ASSERT_TRUE(read_environment(json{{"environment", "Sim"}}, env));
    EXPECT_EQ(env, "Sim");
}

// "environment": 1 threw json::type_error out of TradingEngine::initialize(), which nothing caught.
// Now it stops the start with an error, rather than run as production with no bar.
TEST(EnvironmentTest, OneThatIsNotAStringIsRefused) {
    for (const auto& value : {json(1), json(true), json(nullptr), json::array({"Sim"}), json{{"name", "Sim"}}}) {
        std::string env = "untouched";
        EXPECT_FALSE(read_environment(json{{"environment", value}}, env)) << value.dump();
        EXPECT_EQ(env, "untouched");
    }
}

TEST(EnvironmentTest, ProductionIsUnflaggedInAnyCase) {
    EXPECT_TRUE(is_production_environment(PRODUCTION_ENVIRONMENT));
    EXPECT_TRUE(is_production_environment("production"));
    EXPECT_TRUE(is_production_environment("prod"));
    EXPECT_TRUE(is_production_environment("PROD"));
    EXPECT_TRUE(is_production_environment(""));   // "environment": "" is the same as none
}

// A misspelling shows the bar: hiding a sim or cert session is the worse mistake.
TEST(EnvironmentTest, AnythingElseIsFlagged) {
    for (const char* env : {"Sim", "Cert", "NewRelease", "UAT", "Prodution", "production ", "products"}) {
        EXPECT_FALSE(is_production_environment(env)) << env;
    }
}

TEST(EnvironmentTest, SimIsMatchedInAnyCase) {
    EXPECT_TRUE(is_sim_environment("Sim"));
    EXPECT_TRUE(is_sim_environment("sim"));
    EXPECT_TRUE(is_sim_environment("SIM"));
    for (const char* env : {"", "Production", "Cert", "Simulator", "Sim ", "Historical Sim"}) {
        EXPECT_FALSE(is_sim_environment(env)) << env;
    }
}

TEST(EnvironmentTest, SimTakesBothControlKeys) {
    SimControlConfig sim;
    std::string error;
    EXPECT_FALSE(sim.enabled());
    ASSERT_TRUE(read_sim_control(json{{"sim_control_addr", "10.0.0.5"}, {"sim_control_port", 17400}}, sim, error));
    EXPECT_TRUE(sim.enabled());
    EXPECT_EQ(sim.addr, "10.0.0.5");
    EXPECT_EQ(sim.port, 17400);
    EXPECT_TRUE(read_sim_control(json{{"sim_control_addr", "a"}, {"sim_control_port", 65535}}, sim, error));
}

TEST(EnvironmentTest, BacktestIsAnOptionalBoolOffByDefault) {
    SimControlConfig sim;
    std::string error;
    json config{{"sim_control_addr", "10.0.0.5"}, {"sim_control_port", 17400}};
    ASSERT_TRUE(read_sim_control(config, sim, error));
    EXPECT_FALSE(sim.backtest);
    config["sim_backtest"] = true;
    ASSERT_TRUE(read_sim_control(config, sim, error));
    EXPECT_TRUE(sim.backtest);
    config["sim_backtest"] = false;
    ASSERT_TRUE(read_sim_control(config, sim, error));
    EXPECT_FALSE(sim.backtest);
    for (const auto& bad : {json("true"), json(1), json(nullptr)}) {
        config["sim_backtest"] = bad;
        EXPECT_FALSE(read_sim_control(config, sim, error)) << bad;
        EXPECT_NE(error.find("sim_backtest"), std::string::npos);
    }
}

// No defaults: a Sim engine that guessed wrong would miss the pcap feeds and never say so.
TEST(EnvironmentTest, AControlKeyMissingOrWrongIsRefusedByName) {
    SimControlConfig sim;
    std::string error;
    for (const auto& addr : {json(""), json(1), json(nullptr), json::array({"127.0.0.1"})}) {
        EXPECT_FALSE(read_sim_control(json{{"sim_control_addr", addr}, {"sim_control_port", 17400}}, sim, error)) << addr;
        EXPECT_NE(error.find("sim_control_addr"), std::string::npos);
    }
    EXPECT_FALSE(read_sim_control(json{{"sim_control_port", 17400}}, sim, error));
    EXPECT_NE(error.find("sim_control_addr"), std::string::npos);

    for (const auto& port : {json(0), json(-1), json(65536), json(17400.0), json("17400"), json(true), json(UINT64_MAX)}) {
        EXPECT_FALSE(read_sim_control(json{{"sim_control_addr", "127.0.0.1"}, {"sim_control_port", port}}, sim, error)) << port;
        EXPECT_NE(error.find("sim_control_port"), std::string::npos);
    }
    EXPECT_FALSE(read_sim_control(json{{"sim_control_addr", "127.0.0.1"}}, sim, error));
    EXPECT_NE(error.find("sim_control_port"), std::string::npos);
    EXPECT_FALSE(sim.enabled());
}

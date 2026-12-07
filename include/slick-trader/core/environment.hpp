#pragma once

#include <nlohmann/json.hpp>
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <string>
#include <string_view>

namespace slick::trader {

// The venue environment the config's top-level "environment" names. Venues don't say which one
// a session is on, so the config does, and the dashboard flags anything that isn't production.
inline constexpr std::string_view PRODUCTION_ENVIRONMENT = "Production";

// What a Sim environment is while its slick-sim has a live feed or, with none, a pcap feed. Found out
// over the control link, never configured.
inline constexpr std::string_view LIVE_SIM_ENVIRONMENT = "Live Sim";
inline constexpr std::string_view HISTORICAL_SIM_ENVIRONMENT = "Historical Sim";

// `env` is `word`, given in lower case, in any case.
inline bool environment_is(std::string_view env, std::string_view word) noexcept {
    return env.size() == word.size() &&
           std::equal(env.begin(), env.end(), word.begin(), [](char a, char b) {
               return std::tolower(static_cast<unsigned char>(a)) == b;
           });
}

// Empty, "production" or "prod", in any case. Anything else, a misspelling included, is not:
// the dashboard then shows its bar rather than hiding a sim or cert session.
inline bool is_production_environment(std::string_view env) noexcept {
    return env.empty() || environment_is(env, "production") || environment_is(env, "prod");
}

// "Sim", in any case: the venues are slick-sim's, and the engine keeps a control link to it.
inline bool is_sim_environment(std::string_view env) noexcept {
    return environment_is(env, "sim");
}

// The config's "environment" into `env`, PRODUCTION_ENVIRONMENT when it has none. False when it is
// there but not a string: a mistake, and reading it as production would hide the bar.
inline bool read_environment(const nlohmann::json& config, std::string& env) {
    const auto it = config.find("environment");
    if (it == config.end()) {
        env = PRODUCTION_ENVIRONMENT;
        return true;
    }
    if (!it->is_string()) {
        return false;
    }
    env = it->get<std::string>();
    return true;
}

// Where slick-sim's CLI port is. Port 0 is no control link.
struct SimControlConfig {
    static constexpr const char* ADDR_KEY = "sim_control_addr";
    static constexpr const char* PORT_KEY = "sim_control_port";
    static constexpr const char* BACKTEST_KEY = "sim_backtest";

    std::string addr;
    uint16_t port{0};
    // Historical Sim only: start the replay unpaced (speed 0) once every pcap feed is ready.
    bool backtest{false};

    bool enabled() const noexcept { return port != 0; }
};

// The config's "sim_control_addr" and "sim_control_port", both required in Sim, and the optional
// "sim_backtest" (a bool, false when absent), into `sim`. False, with `error` naming the key, when one
// is missing or wrong.
inline bool read_sim_control(const nlohmann::json& config, SimControlConfig& sim, std::string& error) {
    const auto addr = config.find(SimControlConfig::ADDR_KEY);
    if (addr == config.end() || !addr->is_string() || addr->get_ref<const std::string&>().empty()) {
        error = std::string("'") + SimControlConfig::ADDR_KEY + "' must be slick-sim's address, such as \"127.0.0.1\"";
        return false;
    }
    const auto port = config.find(SimControlConfig::PORT_KEY);
    const int64_t number = port != config.end() && port->is_number_integer() ? port->get<int64_t>() : 0;
    if (number < 1 || number > UINT16_MAX) {
        error = std::string("'") + SimControlConfig::PORT_KEY + "' must be slick-sim's cli.port, 1 to 65535";
        return false;
    }
    const auto backtest = config.find(SimControlConfig::BACKTEST_KEY);
    if (backtest != config.end() && !backtest->is_boolean()) {
        error = std::string("'") + SimControlConfig::BACKTEST_KEY + "' must be true or false";
        return false;
    }
    sim.addr = addr->get<std::string>();
    sim.port = static_cast<uint16_t>(number);
    sim.backtest = backtest != config.end() && backtest->get<bool>();
    return true;
}

} // namespace slick::trader

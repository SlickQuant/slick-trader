// What the engine's StrategyLoader::load_script() finds in this module.

#include "python_runtime.hpp"
#include <slick-trader/strategy/script/script_strategy.hpp>
#include <slick-trader/strategy/strategy_export.hpp>
#include <cstring>

using namespace slick::trader;

namespace {

void report(char* error, size_t error_size, const std::string& text) {
    if (error != nullptr && error_size > 0) {
        const size_t length = std::min(text.size(), error_size - 1);
        std::memcpy(error, text.data(), length);
        error[length] = '\0';
    }
}

} // namespace

extern "C" {

SLICK_TRADER_EXPORT_HOST_HOOKS()

// `host_config`: the strategies.python block as JSON, plus "plugins_folder" and the script's "sha256".
SLICK_TRADER_EXPORT IStrategy* create_script_strategy(const char* script, const char* host_config, char* error,
                                                      size_t error_size) {
    try {
        auto config = nlohmann::json::parse(host_config != nullptr ? host_config : "{}", nullptr, false);
        if (!config.is_object()) {
            config = nlohmann::json::object();
        }
        std::string load_error;
        auto handle = python::load_script(script, config, load_error);
        if (!handle) {
            report(error, error_size, load_error);
            return nullptr;
        }
        auto* strategy = new ScriptStrategy(handle->name(), handle->version(), handle->bridge(), handle);
        strategy->set_stop_timeout(
            std::chrono::milliseconds(config.value("stop_timeout_ms", ScriptStrategy::DEFAULT_STOP_TIMEOUT.count())));
        return strategy;
    } catch (const std::exception& e) {
        report(error, error_size, e.what());
        return nullptr;
    }
}

// The script is let go after the strategy, which is the last to use its bridge from the engine's side.
SLICK_TRADER_EXPORT void destroy_strategy(IStrategy* strategy) {
    std::shared_ptr<python::ScriptHandle> handle;
    if (auto* script_strategy = dynamic_cast<ScriptStrategy*>(strategy)) {
        handle = std::static_pointer_cast<python::ScriptHandle>(script_strategy->host());
    }
    delete strategy;
    if (handle) {
        python::unload_script(std::move(handle));
    }
}

}

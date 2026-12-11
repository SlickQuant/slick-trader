#pragma once

#include <slick-trader/strategy/istrategy.hpp>
#include <memory>
#include <string>

// #ifdef _WIN32
//     #define SLICK_TRADER_EXPORT __declspec(dllexport)
//     #define SLICK_TRADER_IMPORT __declspec(dllimport)
// #else
//     #define SLICK_TRADER_EXPORT __attribute__((visibility("default")))
//     #define SLICK_TRADER_IMPORT
// #endif

// // Macro for strategy plugin authors to export their strategy
// // Usage in strategy .cpp:
// //   SLICK_TRADER_EXPORT_STRATEGY(MyStrategy)
// #define SLICK_TRADER_EXPORT_STRATEGY(StrategyClass) \
//     extern "C" { \
//         SLICK_TRADER_EXPORT slick::trader::IStrategy* create_strategy() { \
//             return new StrategyClass(); \
//         } \
//         SLICK_TRADER_EXPORT void destroy_strategy(slick::trader::IStrategy* strategy) { \
//             delete strategy; \
//         } \
//         SLICK_TRADER_EXPORT const char* get_strategy_name() { \
//             static StrategyClass instance; \
//             return instance.name(); \
//         } \
//         SLICK_TRADER_EXPORT const char* get_strategy_version() { \
//             static StrategyClass instance; \
//             return instance.version(); \
//         } \
//     }

namespace slick::logger {
    class Logger;
}

namespace slick::trader {

class BrokerStatusRegistry;

// Strategy loader for dynamic library loading
// Loads .so/.dll strategy plugins at runtime
class StrategyLoader {
public:
    StrategyLoader() = default;
    ~StrategyLoader();

    // Non-copyable, non-movable
    StrategyLoader(const StrategyLoader&) = delete;
    StrategyLoader& operator=(const StrategyLoader&) = delete;
    StrategyLoader(StrategyLoader&&) = delete;
    StrategyLoader& operator=(StrategyLoader&&) = delete;

    // Load strategy from shared library
    // Returns nullptr on failure
    std::shared_ptr<IStrategy> load(const std::string& library_path);

    // Load a Python script through the script host module (slick_trader_python).
    // host_config is the module's JSON settings. dll_directory, on Windows, is where it finds the
    // python3xx.dll the module needs when that is not on PATH. Returns nullptr on failure.
    std::shared_ptr<IStrategy> load_script(const std::string& host_library, const std::string& script,
                                           const std::string& host_config, const std::string& dll_directory = {});

    // The script host module next to the executable, e.g. <exe dir>/slick_trader_python.dll
    static std::string default_script_host_library();

    // Unload a previously loaded strategy
    void unload();

    // Check if a strategy is currently loaded
    bool is_loaded() const { return handle_ != nullptr; }

    // Get library path
    const std::string& get_library_path() const { return library_path_; }

    // Get last error message
    const std::string& get_last_error() const { return last_error_; }

private:
    using GetApiVersionFunc = uint32_t (*)();
    using CreateStrategyFunc = IStrategy* (*)();
    using DestroyStrategyFunc = void (*)(IStrategy*);
    using GetNameFunc = const char* (*)();
    using GetVersionFunc = const char* (*)();
    using SetLoggerFunc = void (*)(slick::logger::Logger*);
    using SetBrokerStatusFunc = void (*)(BrokerStatusRegistry*);
    using CreateScriptFunc = IStrategy* (*)(const char* script, const char* host_config, char* error, size_t error_size);

    // Open the library, find the exports, check the API version and point the plugin at the
    // host's logger and registry. False (with last_error_ set where useful) after unload() on failure.
    bool open_library(const std::string& library_path, const std::string& dll_directory = {});
    void* find_symbol(const char* name) const;
    // Wrap raw in a shared_ptr that destroys it through the library, which then stays loaded.
    std::shared_ptr<IStrategy> adopt(IStrategy* raw);

    void* handle_{nullptr};
    std::string library_path_;
    std::string last_error_;

    CreateStrategyFunc create_func_{nullptr};
    DestroyStrategyFunc destroy_func_{nullptr};

    // Custom deleter for shared_ptr that calls destroy_strategy()
    // Also keeps the DLL handle alive as long as the strategy exists
    struct StrategyDeleter {
        DestroyStrategyFunc destroy_func;
        void* dll_handle;  // Keep DLL loaded

        void operator()(IStrategy* strategy) const {
            if (destroy_func && strategy) {
                destroy_func(strategy);
            }
            // Note: We intentionally don't unload dll_handle here
            // The DLL will be unloaded when the process exits
            // This prevents crashes when destructors are called during program shutdown
        }
    };
};

} // namespace slick::trader

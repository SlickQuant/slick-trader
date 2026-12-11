#include <slick-trader/core/strategy_loader.hpp>
#include <slick-trader/core/broker_status.hpp>
#include <slick/logger.hpp>
#include <filesystem>
#include <format>

#ifdef _WIN32
    #include <windows.h>
#elif defined(__APPLE__)
    #include <dlfcn.h>
    #include <mach-o/dyld.h>
#else
    #include <dlfcn.h>
#endif

#ifdef _WIN32
    #define SCRIPT_HOST_LIBRARY_EXTENSION ".dll"
#elif defined(__APPLE__)
    #define SCRIPT_HOST_LIBRARY_EXTENSION ".dylib"
#else
    #define SCRIPT_HOST_LIBRARY_EXTENSION ".so"
#endif

namespace slick::trader {

StrategyLoader::~StrategyLoader() {
    unload();
}

void* StrategyLoader::find_symbol(const char* name) const {
#ifdef _WIN32
    return reinterpret_cast<void*>(GetProcAddress(static_cast<HMODULE>(handle_), name));
#else
    return dlsym(handle_, name);
#endif
}

bool StrategyLoader::open_library(const std::string& library_path, const std::string& dll_directory) {
    // Unload any existing strategy first
    if (is_loaded()) {
        LOG_WARN("StrategyLoader: Unloading existing strategy before loading new one");
        unload();
    }

    library_path_ = library_path;
    last_error_.clear();

#ifdef _WIN32
    if (!dll_directory.empty()) {
        SetDllDirectoryA(dll_directory.c_str());
    }
    handle_ = LoadLibrary(library_path.c_str());
    if (!dll_directory.empty()) {
        SetDllDirectoryA(nullptr);
    }
    if (!handle_) {
        DWORD error = GetLastError();
        last_error_ = "failed to load library (error: " + std::to_string(error) + ")";
        LOG_ERROR("StrategyLoader: Failed to load library: {} (error: {})", library_path, std::to_string(error));
        return false;
    }
#else
    (void)dll_directory;
    handle_ = dlopen(library_path.c_str(), RTLD_LAZY | RTLD_LOCAL);
    if (!handle_) {
        const char* error = dlerror();
        last_error_ = std::string("failed to load library: ") + (error ? error : "unknown error");
        LOG_ERROR("StrategyLoader: Failed to load library: {} (error: {})", library_path, std::string(error ? error : ""));
        return false;
    }

    // Clear any existing errors
    dlerror();
#endif

    destroy_func_ = reinterpret_cast<DestroyStrategyFunc>(find_symbol("destroy_strategy"));
    if (!destroy_func_) {
        last_error_ = "library missing destroy_strategy";
        LOG_ERROR("StrategyLoader: Library missing required functions (create_strategy/destroy_strategy)");
        unload();
        return false;
    }

    // Built against another interface, the plugin would call and index this host's types by its
    // own layout of them: refused here rather than crashing on the first call.
    auto get_api_version_func = reinterpret_cast<GetApiVersionFunc>(find_symbol("get_strategy_api_version"));
    const uint32_t api_version = get_api_version_func ? get_api_version_func() : 0;
    if (api_version != STRATEGY_API_VERSION) {
        last_error_ = api_version == 0
            ? std::format("built before plugins named their API version; this host takes version {}. "
                          "Rebuild it against this slick-trader", STRATEGY_API_VERSION)
            : std::format("built against strategy API version {}; this host takes version {}. "
                          "Rebuild it against this slick-trader", api_version, STRATEGY_API_VERSION);
        LOG_ERROR("StrategyLoader: {} {}", library_path, last_error_);
        unload();
        return false;
    }

    // Forward host logger to plugin so LOG_* macros in the plugin route to the
    // same initialized logger instance rather than the plugin-local singleton.
    if (auto set_logger_func = reinterpret_cast<SetLoggerFunc>(find_symbol("set_logger_instance"))) {
        set_logger_func(&slick::logger::Logger::instance());
    }

    // Same problem, same fix: the plugin statically links slick-trader-core and so owns
    // a private BrokerStatusRegistry that nothing writes. Without this the plugin reads
    // an all-false registry and silently skips every order it tries to submit.
    if (auto set_broker_status_func = reinterpret_cast<SetBrokerStatusFunc>(find_symbol("set_broker_status_registry"))) {
        set_broker_status_func(&BrokerStatusRegistry::instance());
    } else {
        LOG_WARN("StrategyLoader: {} exports no set_broker_status_registry() -- rebuild it against "
                 "SLICK_TRADER_EXPORT_STRATEGY; it will see all brokers as disconnected and place no orders",
                 library_path);
    }
    return true;
}

std::shared_ptr<IStrategy> StrategyLoader::adopt(IStrategy* raw) {
    // The deleter keeps a reference to the DLL handle to prevent premature unloading
    std::shared_ptr<IStrategy> strategy(raw, StrategyDeleter{destroy_func_, handle_});

    LOG_INFO("StrategyLoader: Successfully loaded strategy '{}' v{}", strategy->name(), strategy->version());

    // Clear handle_ so unload() won't free the library
    // The library will remain loaded until the process exits
    handle_ = nullptr;
    return strategy;
}

std::shared_ptr<IStrategy> StrategyLoader::load(const std::string& library_path) {
    if (!open_library(library_path)) {
        return nullptr;
    }

    create_func_ = reinterpret_cast<CreateStrategyFunc>(find_symbol("create_strategy"));
    if (!create_func_) {
        last_error_ = "library missing create_strategy";
        LOG_ERROR("StrategyLoader: Library missing required functions (create_strategy/destroy_strategy)");
        unload();
        return nullptr;
    }

    // Log strategy info if available
    auto get_name_func = reinterpret_cast<GetNameFunc>(find_symbol("get_strategy_name"));
    auto get_version_func = reinterpret_cast<GetVersionFunc>(find_symbol("get_strategy_version"));
    if (get_name_func && get_version_func) {
        LOG_INFO("StrategyLoader: Loading strategy '{}' v{} from {}",
                 get_name_func(), get_version_func(), library_path);
    } else {
        LOG_INFO("StrategyLoader: Loading strategy from {}", library_path);
    }

    // Create strategy instance
    IStrategy* raw_strategy = create_func_();
    if (!raw_strategy) {
        last_error_ = "create_strategy() returned nullptr";
        LOG_ERROR("StrategyLoader: {}", last_error_);
        unload();
        return nullptr;
    }
    return adopt(raw_strategy);
}

std::shared_ptr<IStrategy> StrategyLoader::load_script(const std::string& host_library, const std::string& script,
                                                       const std::string& host_config,
                                                       const std::string& dll_directory) {
    if (!open_library(host_library, dll_directory)) {
        return nullptr;
    }

    auto create_script = reinterpret_cast<CreateScriptFunc>(find_symbol("create_script_strategy"));
    if (!create_script) {
        last_error_ = "library missing create_script_strategy";
        LOG_ERROR("StrategyLoader: {} is not a script host module (no create_script_strategy)", host_library);
        unload();
        return nullptr;
    }

    LOG_INFO("StrategyLoader: Loading script {} through {}", script, host_library);
    char error[512] = {};
    IStrategy* raw_strategy = create_script(script.c_str(), host_config.c_str(), error, sizeof(error));
    if (!raw_strategy) {
        last_error_ = error[0] ? error : "create_script_strategy() returned nullptr";
        LOG_ERROR("StrategyLoader: {}: {}", script, last_error_);
        // The module stays loaded: its Python thread may be running by now, and freeing the
        // library under it would crash the engine.
        handle_ = nullptr;
        create_func_ = nullptr;
        destroy_func_ = nullptr;
        library_path_.clear();
        return nullptr;
    }
    return adopt(raw_strategy);
}

std::string StrategyLoader::default_script_host_library() {
    std::filesystem::path dir;
#ifdef _WIN32
    char buf[MAX_PATH * 4] = {};
    const DWORD n = GetModuleFileNameA(nullptr, buf, static_cast<DWORD>(sizeof(buf)));
    if (n > 0 && n < sizeof(buf)) {
        dir = std::filesystem::path(buf).parent_path();
    }
#elif defined(__APPLE__)
    char buf[4096] = {};
    uint32_t size = sizeof(buf);
    if (_NSGetExecutablePath(buf, &size) == 0) {
        dir = std::filesystem::path(buf).parent_path();
    }
#else
    std::error_code ec;
    const auto exe = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (!ec) {
        dir = exe.parent_path();
    }
#endif
    return (dir / (std::string("slick_trader_python") + SCRIPT_HOST_LIBRARY_EXTENSION)).string();
}

void StrategyLoader::unload() {
    if (!handle_) {
        return;
    }

    LOG_INFO("StrategyLoader: Releasing library handle for {}", library_path_);

    // Note: We only free the library if handle_ is still set
    // If a strategy was successfully loaded, handle_ is transferred to the deleter
#ifdef _WIN32
    FreeLibrary(static_cast<HMODULE>(handle_));
#else
    dlclose(handle_);
#endif

    handle_ = nullptr;
    create_func_ = nullptr;
    destroy_func_ = nullptr;
    library_path_.clear();
}

} // namespace slick::trader

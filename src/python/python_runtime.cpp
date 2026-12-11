#include "python_runtime.hpp"
#include "script_api.hpp"
#include <slick-trader/strategy/script/script_context.hpp>
#include <slick-trader/utils/sha256.hpp>
#include <slick/logger.hpp>
#include <pybind11/embed.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <mutex>
#include <thread>
#include <vector>

#if defined(__linux__)
    #include <dlfcn.h>
#endif

namespace py = pybind11;

namespace slick::trader::python {

namespace {

using Clock = std::chrono::steady_clock;

constexpr int64_t DEFAULT_CALLBACK_BUDGET_MS = 250;
constexpr int64_t DEFAULT_INIT_TIMEOUT_MS = 30000;
constexpr int64_t UNLOAD_TIMEOUT_MS = 5000;
constexpr int IDLE_LOOPS_BEFORE_GIL_RELEASE = 32;

// The first line of pybind11's error text is the exception itself ("ValueError: boom"); the traceback follows.
std::string first_line(const std::string& text) {
    const auto begin = text.find_first_not_of(" \r\n\t");
    if (begin == std::string::npos) {
        return {};
    }
    const auto end = text.find_first_of("\r\n", begin);
    return text.substr(begin, end == std::string::npos ? std::string::npos : end - begin);
}

// The callbacks a script can override, in the order of PyScript's table.
enum class Cb : size_t {
    CONFIG, START, STOP, SHUTDOWN, TRADE, QUOTE, BOOK, DEFINITION, STATUS, ACK, FILL, LEG_FILL, REJECT, CANCEL, COUNT
};
constexpr std::array<const char*, static_cast<size_t>(Cb::COUNT)> CALLBACK_NAMES = {
    "on_config", "on_start", "on_stop", "on_shutdown", "on_trade", "on_quote", "on_order_book",
    "on_instrument_definition", "on_instrument_status", "on_ack", "on_fill", "on_leg_fill", "on_reject", "on_cancel"};

// Everything a script holds in Python. Heap-allocated and let go only on the Python thread, under the
// GIL: a script that outlives a hung Python thread leaks it instead of releasing it from another.
struct ScriptState {
    py::object module;
    py::object instance;
    std::unique_ptr<ScriptApi> context;
    std::array<py::object, static_cast<size_t>(Cb::COUNT)> callbacks;
    py::object on_initialize;
    py::object get_subscriptions;
};

class Runtime;
Runtime& runtime();

class PyScript final : public ScriptHandle, public ScriptHandler, public std::enable_shared_from_this<PyScript> {
public:
    PyScript(std::string path, const nlohmann::json& config)
        : path_(std::move(path))
        , sha256_(config.value("sha256", ""))
        , budget_(std::chrono::milliseconds(config.value("callback_budget_ms", DEFAULT_CALLBACK_BUDGET_MS)))
        , init_timeout_(std::chrono::milliseconds(config.value("init_timeout_ms", DEFAULT_INIT_TIMEOUT_MS)))
        , bridge_(std::make_shared<ScriptBridge>()) {}

    // ---- ScriptHandle
    const std::string& name() const override { return name_; }
    const std::string& version() const override { return version_; }
    std::shared_ptr<ScriptBridge> bridge() const override { return bridge_; }
    bool initialize(const nlohmann::json& params, std::vector<SubscriptionRequest>& subscriptions) override;

    // ---- the Python thread
    std::string load();
    bool poll();
    void shutdown();

    std::chrono::milliseconds init_timeout() const noexcept { return init_timeout_; }

    // ---- ScriptHandler
    void on_start() override;
    void on_stop() override { dispatch(Cb::STOP, false); }
    void on_config(const nlohmann::json& params) override;
    void on_quote(const ScriptQuote& quote) override {
        dispatch(Cb::QUOTE, true, [&] { return py::cast(make_quote(quote)); });
    }
    void on_book(const ScriptBook& book) override {
        dispatch(Cb::BOOK, true, [&] { return py::cast(make_book(book)); });
    }
    void on_trade(const TradeEvent& trade) override {
        dispatch(Cb::TRADE, true, [&] { return py::cast(make_trade(trade)); });
    }
    void on_ack(const ScriptMsg& msg) override { dispatch_order_event(Cb::ACK, msg); }
    void on_fill(const ScriptMsg& msg) override { dispatch_order_event(Cb::FILL, msg); }
    void on_leg_fill(const ScriptMsg& msg) override { dispatch_order_event(Cb::LEG_FILL, msg); }
    void on_reject(const ScriptMsg& msg) override { dispatch_order_event(Cb::REJECT, msg); }
    void on_cancel(const ScriptMsg& msg) override { dispatch_order_event(Cb::CANCEL, msg); }
    void on_definition(const InstrumentDefinitionEvent& event) override {
        dispatch(Cb::DEFINITION, true, [&] { return py::cast(make_definition(event)); });
    }
    void on_status(const InstrumentStatusEvent& event) override {
        dispatch(Cb::STATUS, true, [&] { return py::cast(make_status(event)); });
    }

private:
    struct NoArg {};

    void dispatch_order_event(Cb cb, const ScriptMsg& msg) {
        dispatch(cb, true, [&] { return py::cast(make_order_event(msg)); });
    }

    // Calls the script's callback, if it has one, and halts the script when it raises or runs past
    // the budget. `budgeted`: an event callback; the lifecycle ones are let take their time.
    template <typename MakeArg = NoArg>
    void dispatch(Cb cb, bool budgeted, MakeArg&& make_arg = {}) {
        py::object& fn = py_->callbacks[static_cast<size_t>(cb)];
        if (fn.ptr() == nullptr || faulted_) {
            return;
        }
        const char* what = CALLBACK_NAMES[static_cast<size_t>(cb)];
        const auto begin = Clock::now();
        try {
            if constexpr (std::is_same_v<std::decay_t<MakeArg>, NoArg>) {
                fn();
            } else {
                fn(make_arg());
            }
        } catch (py::error_already_set& e) {
            fail(what, e.what());
            return;
        } catch (const std::exception& e) {
            fail(what, e.what());
            return;
        }
        if (budgeted && budget_.count() > 0 && Clock::now() - begin > budget_) {
            const auto took = std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - begin);
            fail(what, "ran " + std::to_string(took.count()) + " ms, over the " + std::to_string(budget_.count()) +
                           " ms callback budget");
        }
    }

    void fail(const char* what, const std::string& text) {
        faulted_ = true;
        LOG_ERROR("Python strategy {}: {} failed, halting it:\n{}", name_, what, text);
        py_->context->halt(std::string(what) + ": " + first_line(text));
    }

    bool initialize_on_thread(const nlohmann::json& params, std::vector<SubscriptionRequest>& subscriptions);

    std::string path_;
    std::string sha256_;
    std::chrono::milliseconds budget_;
    std::chrono::milliseconds init_timeout_;
    std::shared_ptr<ScriptBridge> bridge_;
    std::unique_ptr<ScriptContext> context_;
    ScriptState* py_{nullptr};   // deleted by shutdown(), on the Python thread, and otherwise left alone
    std::string name_, version_;
    bool faulted_{false};
};

// One Python thread for every script. The engine's threads hand it work through a one-slot mailbox
// (a load, an initialize, an unload: startup and shutdown only), and it polls each script's bridge.
class Runtime {
public:
    // The runtime lives as long as the process: a Python interpreter cannot be taken down and
    // brought up again, and a thread that is gone at exit leaves nothing to destroy.
    static Runtime& instance() {
        static Runtime* runtime = new Runtime();
        return *runtime;
    }

    // Starts the interpreter. Empty on success, else what went wrong.
    std::string start(const nlohmann::json& config) {
        std::call_once(started_, [&] {
            std::promise<std::string> ready;
            auto result = ready.get_future();
            thread_ = std::thread([this, config, ready = std::move(ready)]() mutable {
                std::string error = init_interpreter(config);
                ready.set_value(error);
                if (error.empty()) {
                    loop();
                }
            });
            start_error_ = result.get();
            thread_.detach();
        });
        return start_error_;
    }

    // Runs `work` on the Python thread and waits up to `timeout`, which counts from the call: the
    // wait for the mailbox's one slot is part of it. A timeout once the work is posted leaves it to
    // run later, so what it uses must outlive the caller.
    bool run(std::function<void()> work, std::chrono::milliseconds timeout, std::string& error) {
        const auto deadline = Clock::now() + timeout;
        const auto timed_out = [&] {
            error = "the Python thread did not answer in " + std::to_string(timeout.count()) + " ms";
            return false;
        };
        auto* request = new Request{std::move(work), {}};
        auto done = request->done.get_future();
        Request* expected = nullptr;
        while (!request_.compare_exchange_weak(expected, request, std::memory_order_acq_rel)) {
            expected = nullptr;
            if (Clock::now() >= deadline) {
                delete request;   // never posted: nothing else has it
                return timed_out();
            }
            std::this_thread::yield();
        }
        if (done.wait_until(deadline) != std::future_status::ready) {
            return timed_out();
        }
        try {
            done.get();
        } catch (const std::exception& e) {
            error = e.what();
            return false;
        }
        return true;
    }

    // Python thread only.
    void add(std::shared_ptr<PyScript> script) { scripts_.push_back(std::move(script)); }
    void remove(const PyScript* script) {
        std::erase_if(scripts_, [script](const auto& s) { return s.get() == script; });
    }

private:
    struct Request {
        std::function<void()> work;
        std::promise<void> done;
    };

    static std::string init_interpreter(const nlohmann::json& config) {
#if defined(__linux__)
        // Extension modules (numpy and others) resolve libpython's symbols from the process: a library
        // loaded RTLD_LOCAL, as the engine loads this module, hides them.
        Dl_info info;
        if (dladdr(reinterpret_cast<void*>(&Py_IsInitialized), &info) != 0 && info.dli_fname != nullptr) {
            dlopen(info.dli_fname, RTLD_NOW | RTLD_GLOBAL | RTLD_NOLOAD);
        }
#endif
        try {
            PyConfig python_config;
            PyConfig_InitPythonConfig(&python_config);
            python_config.install_signal_handlers = 0;
            python_config.parse_argv = 0;
#if PY_VERSION_HEX >= 0x030B0000
            python_config.safe_path = 1;   // no current directory on sys.path
#endif
            const auto set = [&](wchar_t** field, const char* key) -> std::string {
                const auto value = config.value(key, std::string());
                if (value.empty()) {
                    return {};
                }
                const auto status = PyConfig_SetBytesString(&python_config, field, value.c_str());
                return PyStatus_Exception(status) != 0 ? std::string("cannot set ") + key : std::string();
            };
            // "executable" is a venv's python: its pyvenv.cfg then finds the venv's packages.
            if (auto error = set(&python_config.executable, "executable"); !error.empty()) {
                PyConfig_Clear(&python_config);
                return error;
            }
            if (auto error = set(&python_config.home, "home"); !error.empty()) {
                PyConfig_Clear(&python_config);
                return error;
            }
            py::initialize_interpreter(&python_config, 0, nullptr, false);

            const auto plugins_folder = config.value("plugins_folder", std::string());
            if (!plugins_folder.empty()) {
                py::module_::import("sys").attr("path").attr("insert")(0, plugins_folder);
            }
            py::module_::import("slick_trader");
            LOG_INFO("Python {} started on its own thread", PY_VERSION);
        } catch (const std::exception& e) {
            return std::string("cannot start Python: ") + e.what();
        }
        return {};
    }

    // The thread owns the GIL. After a while with nothing to do it lets go of it between passes, so
    // threads a script started get theirs.
    void loop() {
        int idle = 0;
        for (;;) {
            bool busy = false;
            if (Request* request = request_.exchange(nullptr, std::memory_order_acq_rel)) {
                try {
                    request->work();
                    request->done.set_value();
                } catch (...) {
                    request->done.set_exception(std::current_exception());
                }
                delete request;
                busy = true;
            }
            for (size_t i = 0; i < scripts_.size(); ++i) {
                busy |= scripts_[i]->poll();
            }
            if (busy) {
                idle = 0;
                continue;
            }
            if (++idle < IDLE_LOOPS_BEFORE_GIL_RELEASE) {
                continue;
            }
            py::gil_scoped_release release;
            if (scripts_.empty()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            } else {
                std::this_thread::yield();
            }
        }
    }

    std::once_flag started_;
    std::string start_error_;
    std::thread thread_;
    std::atomic<Request*> request_{nullptr};
    std::vector<std::shared_ptr<PyScript>> scripts_;
};

Runtime& runtime() {
    return Runtime::instance();
}

// ---------------------------------------------------------------------------
// PyScript
// ---------------------------------------------------------------------------

std::string PyScript::load() {
    std::string source;
    {
        std::ifstream in(path_, std::ios::binary);
        if (!in.is_open()) {
            return "cannot read " + path_;
        }
        source.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    // The bytes compiled below are the ones hashed: the file cannot change in between.
    if (!sha256_.empty()) {
        const auto actual = Sha256::hash(source);
        if (!hex_equal(sha256_, actual)) {
            return "sha256 is " + actual + ", the config expects " + sha256_;
        }
    }

    auto state = std::make_unique<ScriptState>();
    try {
        const py::module_ api = py::module_::import("slick_trader");
        const py::object base = api.attr("Strategy");
        const py::module_ builtins = py::module_::import("builtins");

        // A module of its own in sys.modules, as an import would make, so dataclasses and pickle work.
        std::string module_name = "slick_script_" + std::filesystem::path(path_).stem().string();
        std::ranges::replace_if(module_name, [](char c) { return !std::isalnum(static_cast<unsigned char>(c)); }, '_');
        state->module = py::module_::import("types").attr("ModuleType")(module_name);
        state->module.attr("__file__") = path_;
        py::module_::import("sys").attr("modules")[py::str(module_name)] = state->module;
        const py::object code = builtins.attr("compile")(py::bytes(source), path_, "exec");
        builtins.attr("exec")(code, state->module.attr("__dict__"));

        // The one Strategy subclass the file defines.
        py::object strategy_class;
        int found = 0;
        for (const auto item : state->module.attr("__dict__").attr("values")()) {
            if (py::isinstance<py::type>(item) && item.attr("__module__").cast<std::string>() == module_name &&
                builtins.attr("issubclass")(item, base).cast<bool>() && !item.is(base)) {
                strategy_class = py::reinterpret_borrow<py::object>(item);
                ++found;
            }
        }
        if (found != 1) {
            return found == 0 ? "defines no slick_trader.Strategy subclass"
                              : "defines " + std::to_string(found) + " Strategy subclasses; one per file";
        }

        name_ = strategy_class.attr("name").cast<std::string>();
        version_ = strategy_class.attr("version").cast<std::string>();
        if (name_.empty()) {
            return "its Strategy class sets no `name`";
        }

        context_ = std::make_unique<ScriptContext>(bridge_, name_);
        state->context = std::make_unique<ScriptApi>(*context_);

        // The context is on the instance before its __init__ runs, so it may log and read config.
        state->instance = strategy_class.attr("__new__")(strategy_class);
        state->instance.attr("_ctx") = py::cast(state->context.get(), py::return_value_policy::reference);
        state->instance.attr("_params") = py::dict();
        state->instance.attr("__init__")();

        // Only what the script overrides is called: the others cost an event nothing.
        for (size_t i = 0; i < state->callbacks.size(); ++i) {
            const char* cb_name = CALLBACK_NAMES[i];
            if (!strategy_class.attr(cb_name).is(base.attr(cb_name))) {
                state->callbacks[i] = state->instance.attr(cb_name);
            }
        }
        if (!strategy_class.attr("on_initialize").is(base.attr("on_initialize"))) {
            state->on_initialize = state->instance.attr("on_initialize");
        }
        state->get_subscriptions = state->instance.attr("get_subscriptions");
    } catch (py::error_already_set& e) {
        const std::string text = e.what();
        state.reset();
        return text;
    } catch (const std::exception& e) {
        state.reset();
        return e.what();
    }
    py_ = state.release();
    return {};
}

bool PyScript::poll() {
    try {
        return context_->poll(*this);
    } catch (const std::exception& e) {
        LOG_ERROR("Python strategy {}: {}", name_, e.what());
        faulted_ = true;
        return true;
    }
}

void PyScript::on_start() {
    faulted_ = false;   // a start is the fresh chance a resume gives
    dispatch(Cb::START, false);
}

void PyScript::on_config(const nlohmann::json& params) {
    try {
        py_->instance.attr("_params") = json_to_py(params);
    } catch (const std::exception& e) {
        fail("on_config", e.what());
        return;
    }
    dispatch(Cb::CONFIG, true, [&] { return json_to_py(params); });
}

bool PyScript::initialize_on_thread(const nlohmann::json& params, std::vector<SubscriptionRequest>& subscriptions) {
    context_->load_initial_positions();
    try {
        py_->instance.attr("_params") = json_to_py(params);
        if (py_->callbacks[static_cast<size_t>(Cb::CONFIG)].ptr() != nullptr) {
            py_->callbacks[static_cast<size_t>(Cb::CONFIG)](json_to_py(params));
        }
        if (py_->on_initialize.ptr() != nullptr) {
            const py::object result = py_->on_initialize();
            if (py::isinstance<py::bool_>(result) && !result.cast<bool>()) {
                LOG_ERROR("Python strategy {}: on_initialize returned False", name_);
                return false;
            }
        }
        for (const auto item : py_->get_subscriptions()) {
            const auto subscription = item.cast<PySubscription>();
            const BrokerId broker = to_broker_id(subscription.broker);
            if (broker == BrokerId::UNKNOWN) {
                LOG_ERROR("Python strategy {}: subscription to unknown broker '{}'", name_, subscription.broker);
                return false;
            }
            subscriptions.emplace_back(broker, to_subscription_type(subscription.type), subscription.instruments,
                                       subscription.depth);
        }
    } catch (py::error_already_set& e) {
        LOG_ERROR("Python strategy {}: initialize failed:\n{}", name_, e.what());
        return false;
    } catch (const std::exception& e) {
        LOG_ERROR("Python strategy {}: initialize failed: {}", name_, e.what());
        return false;
    }
    return true;
}

// The main thread's call. What the work uses is shared, so a script that answers late finds it alive.
bool PyScript::initialize(const nlohmann::json& params, std::vector<SubscriptionRequest>& subscriptions) {
    struct Result {
        std::vector<SubscriptionRequest> subscriptions;
        bool ok{false};
    };
    auto result = std::make_shared<Result>();
    auto self = shared_from_this();
    std::string error;
    const bool answered = runtime().run(
        [self, params, result] { result->ok = self->initialize_on_thread(params, result->subscriptions); },
        init_timeout_, error);
    if (!answered) {
        LOG_ERROR("Python strategy {}: {}", name_, error);
        return false;
    }
    subscriptions = std::move(result->subscriptions);
    return result->ok;
}

// on_shutdown, then let the Python objects go. The Python thread.
void PyScript::shutdown() {
    if (!py_) {
        return;
    }
    faulted_ = false;
    dispatch(Cb::SHUTDOWN, false);
    py::module_::import("sys").attr("modules").attr("pop")(py::str(py_->module.attr("__name__")), py::none());
    delete py_;
    py_ = nullptr;
}

} // namespace

std::shared_ptr<ScriptHandle> load_script(const std::string& path, const nlohmann::json& host_config,
                                          std::string& error) {
    error = Runtime::instance().start(host_config);
    if (!error.empty()) {
        return nullptr;
    }
    auto script = std::make_shared<PyScript>(path, host_config);
    auto load_error = std::make_shared<std::string>();
    const bool answered = Runtime::instance().run(
        [script, load_error] {
            *load_error = script->load();
            if (load_error->empty()) {
                Runtime::instance().add(script);
            }
        },
        script->init_timeout(), error);
    if (!answered) {
        return nullptr;
    }
    if (!load_error->empty()) {
        error = *load_error;
        return nullptr;
    }
    return script;
}

void unload_script(std::shared_ptr<ScriptHandle> handle) {
    auto script = std::static_pointer_cast<PyScript>(handle);
    std::string error;
    const bool answered = Runtime::instance().run(
        [script] {
            Runtime::instance().remove(script.get());
            script->shutdown();
        },
        std::chrono::milliseconds(UNLOAD_TIMEOUT_MS), error);
    if (!answered) {
        LOG_ERROR("Python strategy {}: not unloaded: {}", script->name(), error);
    }
}

} // namespace slick::trader::python

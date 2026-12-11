#pragma once

// The Python thread: owns the interpreter and the GIL, and runs every script. Each script is a
// ScriptHandle: the engine's ScriptStrategy reaches it through the ScriptBridge, and a call
// into it goes through the thread's request slot.

#include <slick-trader/strategy/script/bridge.hpp>
#include <nlohmann/json.hpp>
#include <memory>
#include <string>

namespace slick::trader::python {

class ScriptHandle : public IScriptHost {
public:
    virtual const std::string& name() const = 0;
    virtual const std::string& version() const = 0;
    virtual std::shared_ptr<ScriptBridge> bridge() const = 0;
};

// Starts the interpreter on first use and imports `path` on the Python thread. host_config is the
// strategies.python block of the engine's config, plus "plugins_folder" and the script's "sha256".
// Null, with `error` set, when the script does not load.
std::shared_ptr<ScriptHandle> load_script(const std::string& path, const nlohmann::json& host_config,
                                          std::string& error);

// Runs the script's on_shutdown and lets it go. Blocks for a few seconds at most.
void unload_script(std::shared_ptr<ScriptHandle> script);

} // namespace slick::trader::python

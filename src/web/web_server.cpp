#include <slick-trader/web/web_server.hpp>
#include <slick-trader/web/browser_policy.hpp>
#include <slick-trader/core/position_tracker.hpp>
#include <slick-trader/core/pnl_calculator.hpp>
#include <slick-trader/core/risk_manager.hpp>
#include <slick-trader/core/strategy_manager.hpp>
#include <slick-trader/strategy/strategy_base.hpp>
#include <slick-trader/strategy/manual_strategy.hpp>
#include <slick-trader/events/ladder_subscription_event.hpp>
#include <slick-trader/events/order_event.hpp>
#include <slick-trader/events/quote_event.hpp>
#include <slick-trader/events/strategy_config_event.hpp>
#include <slick-trader/events/event_serializer.hpp>
#include <cassert>
#include <chrono>
#include <fstream>
#include <sstream>
#include <filesystem>
#include <format>
#include <utility>
#include <vector>

namespace slick::trader {

namespace {

// Calls `handler(body)` with the request's body once all of it has come. uWS hands it over in
// chunks as they arrive, and a handler given the last alone parsed the tail of a long one.
template <typename Handler>
void read_body(uWS::HttpResponse<false>* res, Handler&& handler) {
    res->onAborted([]() {});
    res->onData([handler = std::forward<Handler>(handler), body = std::string()](std::string_view data,
                                                                                 bool last) mutable {
        if (!last) {
            body.append(data);
        } else if (body.empty()) {
            handler(data);   // all in one chunk, as most are: no copy
        } else {
            body.append(data);
            handler(std::string_view(body));
        }
    });
}

// Writes {"type":<type>,"instruments":{<instrument>:[<broker id>,<tick>,<min qty>],...}} into `out`: what
// the dashboard's ladders can show, all of it ("instruments") or what is new ("instruments_added").
// `for_each(emit)` calls emit(instrument, listing) for each. With no JSON tree: the whole list
// runs to megabytes.
template <typename ForEach>
void write_instruments(std::string& out, std::string_view type, ForEach&& for_each) {
    out.assign(R"({"type":)");
    append_json_string(out, type);
    out += R"(,"instruments":{)";
    const size_t first = out.size();
    for_each([&](std::string_view instrument, BrokerId broker, price_t tick_size, qty_t min_qty) {
        if (out.size() != first) {
            out += ',';
        }
        append_json_string(out, instrument);
        out += ":[";
        append_json_number(out, static_cast<int>(broker));
        out += ',';
        append_json_number(out, from_price_t(tick_size));
        out += ',';
        append_json_number(out, from_qty_t(min_qty));
        out += ']';
    });
    out += "}}";
}

// For JSON with text from elsewhere in it: dump() throws on what isn't UTF-8, as a broker's reason or
// slick-sim's reply cut inside a character isn't, and nothing catches in a uWS callback.
std::string dump_lossy(const json& value) {
    return value.dump(-1, ' ', false, json::error_handler_t::replace);
}

// What uWS writes after "HTTP/1.1 ": the code and its reason phrase, which a status line needs.
std::string_view status_line(int status) {
    switch (status) {
    case 200: return "200 OK";
    case 202: return "202 Accepted";
    case 400: return "400 Bad Request";
    case 403: return "403 Forbidden";
    case 404: return "404 Not Found";
    case 409: return "409 Conflict";
    case 422: return "422 Unprocessable Content";
    case 503: return "503 Service Unavailable";
    default:
        assert(status == 500 && "a status with no reason phrase here");
        return "500 Internal Server Error";
    }
}

} // namespace

bool WebServer::initialize(const json& config, std::string_view environment, const SimControlConfig& sim_control) {
    // Set before start() makes the thread that reads them.
    environment_ = environment;
    sim_ = sim_control.enabled() ? std::make_unique<SimControlLink>(sim_control) : nullptr;
    if (sim_) {
        LOG_INFO("WebServer: slick-sim control at {}", sim_->address());
    }
    make_health_json();

    config_.port = config.value("web_server_port", 8080);
    config_.enable_cors = config.value("web_server_cors", true);
    config_.static_files_path = config.value("web_server_static_path", "web/static");
    config_.ladder_release_ns = config.value("web_server_ladder_release_ms", 5000ull) * 1'000'000;

    // Load ladder config if present
    if (config.contains("ladder_config")) {
        ladder_config_ = config["ladder_config"];
        LOG_INFO("WebServer: Loaded ladder config");
    } else {
        // Set defaults if not in config
        ladder_config_ = {
            {"default_qty", 0.01},
            {"per_instrument", json::object()}
        };
        LOG_INFO("WebServer: Using default ladder config");
    }

    workspaces_.load(config.value("web_server_workspaces_file", std::string("state/workspaces.json")));
    // Both off unless asked for: they change this user's Edge and Chrome settings, which keep them.
    list_origin(config, "web_server_allow_popups", config_.port, POPUP_POLICY_KEYS);
    list_origin(config, "web_server_secure_origin", config_.port, SECURE_POLICY_KEYS);

    // What the strategies subscribe is fixed once they start, and nothing runs them yet: their
    // get_subscriptions() read state their on_config() writes on the StrategyManager thread.
    // MANUAL's list grows: index_listings() takes it in as it does.
    listings_.clear();
    listings_indexed_ = 0;
    for (const auto& strategy : strategy_manager_.get_all_strategies()) {
        if (strategy.get() == strategy_manager_.manual()) {
            continue;
        }
        for (const auto& sub : strategy->get_subscriptions()) {
            for (const auto& instrument : sub.instruments) {
                Listing& listing = listings_.try_emplace(instrument, Listing{sub.broker_id, 0, false}).first->second;
                // A hold of what streams already is redundant, and harmful at Coinbase: its LEVEL2
                // and ORDER_BOOK share one channel, so the hold's release would drop the strategy's.
                if (streams_book(sub.type) && sub.broker_id == listing.broker) {
                    listing.book = true;
                }
                if (sub.type == SubscriptionType::TRADE && sub.broker_id == listing.broker) {
                    listing.trades = true;
                }
            }
        }
    }

    // Register our producer on the event bus. Strategy parameter updates go out this way so
    // the StrategyManager worker applies them on its own thread. add_producer() is setup-only
    // and no bus thread has started yet, so here is the place to do it.{

    // The id follows the same convention StrategyManager uses for its top-of-book producer:
    // one past whatever is already registered. A collision is only possible if a broker
    // claimed a sparse id, so scan for a free one rather than letting the throw escape.
    const auto config_queue_size   = config.value("config_queue_size", 1u << 16 /* 64K */);
    const auto config_control_size = config.value("config_control_size", 4096u);
    try {
        uint32_t producer_id = static_cast<uint32_t>(event_mux_.producer_count());
        while (event_mux_.has_producer(producer_id)) {
            ++producer_id;
        }
        config_producer_buffer_ = event_mux_.add_producer(producer_id, config_queue_size,
                                                            config_control_size);
        LOG_INFO("WebServer: Publishing strategy config updates as producer {}", producer_id);
    } catch (const std::exception& e) {
        // Not fatal: everything except live parameter updates still works.
        LOG_ERROR("WebServer: Could not register the config producer: {}", e.what());
    }

    LOG_INFO("WebServer: Initialized on {}:{}", config_.host, config_.port);
    return true;
}

void WebServer::start() {
    if (running_.load(std::memory_order_relaxed)) [[unlikely]] {
        LOG_WARN("WebServer: Already running");
        return;
    }

    // A worker whose listen failed cleared running_ itself and left its thread unjoined.
    // Assigning a new thread over a joinable one calls std::terminate.
    if (worker_thread_.joinable()) {
        worker_thread_.join();
    }

    LOG_INFO("WebServer: Starting on port {}", config_.port);
    running_.store(true, std::memory_order_release);
    worker_thread_ = std::thread(&WebServer::run, this);

    LOG_INFO("");
    LOG_INFO("Available endpoints:");
    LOG_INFO("  GET /api/health          - Health check");
    LOG_INFO("  GET /api/positions       - All positions");
    LOG_INFO("  GET /api/positions/:id   - Strategy positions");
    LOG_INFO("  GET /api/pnl             - All PnL snapshots");
    LOG_INFO("  GET /api/pnl/:id         - Strategy PnL");
    LOG_INFO("  GET /api/strategies      - Strategy list");
    LOG_INFO("  GET /api/workspaces      - Saved window layouts");
}

void WebServer::stop() {
    // The worker clears running_ itself when the listen fails, so a false running_ doesn't
    // mean there is no thread left. It still has to be joined, because ~std::thread calls
    // std::terminate on a joinable thread.
    const bool was_running = running_.exchange(false);

    if (was_running) {
        LOG_INFO("WebServer: Stopping");

        // The loop runs while anything is open on it, so closing the listen socket isn't
        // enough: an open dashboard WebSocket would keep app.run(), and the join below,
        // waiting until the tab closed. Close everything on the loop thread, the only one
        // uWS may be used from.
        //
        // The lock is held across defer(). The loop is freed when the worker thread exits,
        // and the worker takes this lock to retire loop_ before it can get there, so the
        // loop can't go away under defer(). Whichever side takes the lock second sees the
        // other's write: either stop() finds the loop, or the worker's running_ check after
        // it publishes the loop sees the false written above.
        {
            std::lock_guard lock(loop_mutex_);
            if (loop_) {
                loop_->defer([this]() { close_connections(); });
            }
        }
    }

    if (worker_thread_.joinable()) {
        worker_thread_.join();
    }

    if (was_running) {
        LOG_INFO("WebServer: Stopped");
    }
}

void WebServer::run() {
    LOG_INFO("WebServer: Worker thread started");

    try {
        uWS::App app;
        // Clears app_ however this scope is left, and before app is destroyed.
        struct AppRetire {
            uWS::App*& slot_;
            ~AppRetire() { slot_ = nullptr; }
        } retire_app{app_};
        setup_routes(app);

        app.listen(config_.port, [this](auto* socket) {
            if (socket) {
                LOG_INFO("WebServer: Listening on port {}", config_.port);

                // Start polling market data and order events after listen succeeds
                uWS::Loop::get()->defer([this]() {
                    process_events();
                });
            } else {
                LOG_ERROR("WebServer: Failed to listen on port {}", config_.port);
                running_.store(false, std::memory_order_release);
            }
        });

        // stop() can reach the loop from here on. If it ran earlier it found no loop to
        // defer to and only cleared running_, so act on that here.
        app_ = &app;
        {
            std::lock_guard lock(loop_mutex_);
            loop_ = uWS::Loop::get();
        }
        if (!running_.load()) {
            close_connections();
        }

        // Run event loop (blocking)
        app.run();

    } catch (const std::exception& e) {
        LOG_ERROR("WebServer: Exception in worker thread: {}", e.what());
    }

    if (sim_) {
        sim_->disconnect();
    }

    // Wait out a stop() that is inside defer() on this loop. The loop is freed when this
    // thread exits, just after this, so no one may use the pointer past this point.
    {
        std::lock_guard lock(loop_mutex_);
        loop_ = nullptr;
    }
    LOG_INFO("WebServer: Worker thread stopped");
}

void WebServer::close_connections() {
    // end() sends the close frame and runs the close handler, which removes the socket from
    // all_ws_clients_, so iterate over a copy.
    const std::vector<uWS::WebSocket<false, true, void*>*> clients(all_ws_clients_.begin(),
                                                                   all_ws_clients_.end());
    for (auto* ws : clients) {
        ws->end(1001, "server shutting down");
    }

    // Close whatever is left: the listen socket, idle keep-alive HTTP connections, and
    // clients that ignore the close frame. Each would hold the loop, and the join in stop(),
    // until its own timeout.
    if (app_) {
        app_->close();
    }
}

void WebServer::setup_routes(uWS::App &app) {
    // Health check
    app.get("/api/health", [this](auto* res, auto* req) {
        send_json_response(res, health_json_);
    });

    // slick-sim's feeds, in Sim, and starting the replay of its pcap ones
    app.get("/api/sim", [this](auto* res, auto* req) {
        send_json_response(res, sim_json());
    });
    app.post("/api/sim/replay", [this](auto* res, auto* req) {
        read_body(res, [this, res](std::string_view) { handle_post_sim_replay(res); });
    });

    // Broker status
    app.get("/api/brokers", [this](auto* res, auto* req) {
        handle_get_brokers(res, req);
    });

    // Get all strategies
    app.get("/api/strategies", [this](auto* res, auto* req) {
        handle_get_strategies(res, req);
    });

    // Get all positions
    app.get("/api/positions", [this](auto* res, auto* req) {
        handle_get_positions(res, req);
    });

    // Get all PnL
    app.get("/api/pnl", [this](auto* res, auto* req) {
        handle_get_pnl(res, req);
    });

    // Get positions for specific strategy
    app.get("/api/positions/:strategy_id", [this](auto* res, auto* req) {
        std::string strategy_id(req->getParameter(0));
        handle_get_strategy_positions(res, req, strategy_id);
    });

    // Get PnL for specific strategy
    app.get("/api/pnl/:strategy_id", [this](auto* res, auto* req) {
        std::string strategy_id(req->getParameter(0));
        handle_get_strategy_pnl(res, req, strategy_id);
    });

    // POST: Submit manual order
    app.post("/api/orders", [this](auto* res, auto* req) {
        read_body(res, [this, res](std::string_view body) { handle_post_order(res, nullptr, body); });
    });

    // GET: All open orders across all strategies
    app.get("/api/orders", [this](auto* res, auto* req) {
        handle_get_orders(res, req);
    });

    // GET: The last fills, oldest first
    app.get("/api/fills", [this](auto* res, auto* req) {
        handle_get_fills(res, req);
    });

    // DELETE: Cancel all open orders (must be registered before the parameterized route)
    app.del("/api/orders/cancel-all", [this](auto* res, auto* req) {
        res->onData([this, res](std::string_view, bool last) {
            if (last) handle_delete_all_orders(res, nullptr);
        });
        res->onAborted([]() {});
    });

    // PUT: Modify a specific order
    app.put("/api/orders/:strategy_id/:order_id", [this](auto* res, auto* req) {
        std::string sid(req->getParameter(0)), oid(req->getParameter(1));
        read_body(res, [this, res, sid, oid](std::string_view body) { handle_put_order(res, nullptr, sid, oid, body); });
    });

    // DELETE: Cancel a specific order
    app.del("/api/orders/:strategy_id/:order_id", [this](auto* res, auto* req) {
        std::string sid(req->getParameter(0)), oid(req->getParameter(1));
        read_body(res, [this, res, sid, oid](std::string_view body) { handle_delete_order(res, nullptr, sid, oid, body); });
    });

    // POST: Strategy control (start/stop)
    app.post("/api/strategies/:strategy_id/control", [this](auto* res, auto* req) {
        std::string strategy_id(req->getParameter(0));
        read_body(res, [this, res, strategy_id](std::string_view body) {
            handle_post_strategy_control(res, nullptr, strategy_id, body);
        });
    });

    // GET: Risk limits for strategy
    app.get("/api/strategies/:strategy_id/risk", [this](auto* res, auto* req) {
        std::string strategy_id(req->getParameter(0));
        handle_get_risk_limits(res, req, strategy_id);
    });

    // PUT: Update risk limits for strategy
    app.put("/api/strategies/:strategy_id/risk", [this](auto* res, auto* req) {
        std::string strategy_id(req->getParameter(0));
        read_body(res, [this, res, strategy_id](std::string_view body) {
            handle_put_risk_limits(res, nullptr, strategy_id, body);
        });
    });

    // GET: Current strategy parameters
    app.get("/api/strategies/:strategy_id/config", [this](auto* res, auto* req) {
        std::string strategy_id(req->getParameter(0));
        handle_get_strategy_config(res, req, strategy_id);
    });

    // PUT: Update strategy parameters at runtime and persist to config.json
    app.put("/api/strategies/:strategy_id/config", [this](auto* res, auto* req) {
        std::string strategy_id(req->getParameter(0));
        read_body(res, [this, res, strategy_id](std::string_view body) {
            handle_put_strategy_config(res, nullptr, strategy_id, body);
        });
    });

    // POST: Halt strategy
    app.post("/api/strategies/:strategy_id/halt", [this](auto* res, auto* req) {
        std::string strategy_id(req->getParameter(0));
        read_body(res, [this, res, strategy_id](std::string_view body) {
            handle_post_halt_strategy(res, nullptr, strategy_id, body);
        });
    });

    // POST: Resume strategy
    app.post("/api/strategies/:strategy_id/resume", [this](auto* res, auto* req) {
        std::string strategy_id(req->getParameter(0));
        handle_post_resume_strategy(res, req, strategy_id);
    });

    // GET: Ladder configuration
    app.get("/api/ladder-config", [this](auto* res, auto* req) {
        handle_get_ladder_config(res, req);
    });

    // PUT: Update ladder configuration
    app.put("/api/ladder-config", [this](auto* res, auto* req) {
        read_body(res, [this, res](std::string_view body) { handle_put_ladder_config(res, nullptr, std::string(body)); });
    });

    // Workspaces: saved window layouts. The name goes in the body, so it needs no URL decoding.
    app.get("/api/workspaces", [this](auto* res, auto* req) {
        send_json_response(res, workspaces_.doc().dump());
    });
    app.put("/api/workspaces", [this](auto* res, auto* req) {
        read_body(res, [this, res](std::string_view body) { handle_workspace_change(res, body, WorkspaceChange::SAVE); });
    });
    app.del("/api/workspaces", [this](auto* res, auto* req) {
        read_body(res, [this, res](std::string_view body) { handle_workspace_change(res, body, WorkspaceChange::REMOVE); });
    });
    app.put("/api/workspaces/last", [this](auto* res, auto* req) {
        read_body(res, [this, res](std::string_view body) { handle_workspace_change(res, body, WorkspaceChange::USE); });
    });

    // WebSocket endpoint
    app.ws<void*>("/*", {
        .maxBackpressure = WS_MAX_BACKPRESSURE,
        .open = [this](auto* ws) {
            handle_ws_open(ws);
        },
        .message = [this](auto* ws, std::string_view message, uWS::OpCode opCode) {
            handle_ws_message(ws, message);
        },
        .close = [this](auto* ws, int code, std::string_view message) {
            handle_ws_close(ws);
        }
    });

    // Static file serving
    app.get("/*", [this](auto* res, auto* req) {
        std::string url(req->getUrl());

        // The app slick-trader-web.bat adds opens each dashboard at /app/<token>/. Edge and Chrome
        // name the windows of an app after the path it opened at, so each dashboard's windows can
        // be told from another's. The page itself is the root's, told it is grouped.
        if (url.starts_with("/app/")) {
            res->writeStatus("302 Found");
            res->writeHeader("Location", "/?grouped");
            res->end();
            return;
        }

        // Default to index.html for root path
        if (url == "/" || url == "") {
            url = "/index.html";
        }

        // Construct file path
        std::filesystem::path file_path = std::filesystem::path(config_.static_files_path) / url.substr(1);

        // Security check: prevent directory traversal
        auto canonical_base = std::filesystem::weakly_canonical(config_.static_files_path);
        auto canonical_path = std::filesystem::weakly_canonical(file_path);

        if (canonical_path.string().find(canonical_base.string()) != 0) {
            send_error_response(res, "Invalid path", 403);
            return;
        }

        // Check if file exists
        if (!std::filesystem::exists(file_path) || !std::filesystem::is_regular_file(file_path)) {
            send_error_response(res, "File not found", 404);
            return;
        }

        // Read file
        std::ifstream file(file_path, std::ios::binary);
        if (!file) {
            send_error_response(res, "Failed to read file", 500);
            return;
        }

        std::ostringstream content;
        content << file.rdbuf();
        std::string file_content = content.str();

        // Determine content type
        std::string content_type = "application/octet-stream";
        std::string extension = file_path.extension().string();

        if (extension == ".html") content_type = "text/html";
        else if (extension == ".css") content_type = "text/css";
        else if (extension == ".js") content_type = "application/javascript";
        else if (extension == ".json") content_type = "application/json";
        else if (extension == ".png") content_type = "image/png";
        else if (extension == ".jpg" || extension == ".jpeg") content_type = "image/jpeg";
        else if (extension == ".svg") content_type = "image/svg+xml";
        else if (extension == ".ico") content_type = "image/x-icon";

        // Send response
        res->writeStatus("200 OK");
        add_cors_headers(res);
        res->writeHeader("Content-Type", content_type);
        // The dashboard ships with the engine: a page reloaded after a restart must run the
        // scripts that engine came with, not ones the browser kept from the last.
        res->writeHeader("Cache-Control", "no-cache");
        res->end(file_content);
    });
}

void WebServer::handle_get_brokers(uWS::HttpResponse<false>* res, uWS::HttpRequest* req) {
    try {
        auto& reg = BrokerStatusRegistry::instance();
        json brokers = json::array();
        const auto& all = reg.all();
        for (size_t i = 1; i < all.size(); ++i) {
            const auto& s = all[i];
            if (!reg.is_registered(static_cast<BrokerId>(i))) continue;
            brokers.push_back({
                {"id", i},
                {"name", s.name},
                {"md", {
                    {"enabled", s.md_enabled.load(std::memory_order_acquire)},
                    {"connected", s.md_connected.load(std::memory_order_acquire)}
                }},
                {"order", {
                    {"enabled", s.order_enabled.load(std::memory_order_acquire)},
                    {"connected", s.order_connected.load(std::memory_order_acquire)}
                }}
            });
        }
        send_json_response(res, json{{"brokers", brokers}}.dump());
    } catch (const std::exception& e) {
        send_error_response(res, e.what(), 500);
    }
}

void WebServer::handle_get_strategies(uWS::HttpResponse<false>* res, uWS::HttpRequest* req) {
    try {
        json response = json::array();

        const auto& strategies = strategy_manager_.get_all_strategies();
        for (const auto& strategy : strategies) {
            const std::string sname = strategy->name();
            std::string status;
            std::string pause_reason;
            if (risk_manager_.is_halted(sname)) {
                status = "halted";
                pause_reason = risk_manager_.get_halt_reason(sname);
            } else if (strategy_manager_.is_auto_paused(sname)) {
                status = "paused";
                pause_reason = strategy_manager_.get_auto_pause_reason(sname);
            } else if (auto* base = dynamic_cast<StrategyBase*>(strategy.get()); base && base->is_running()) {
                status = "running";
            } else {
                status = "stopped";
            }

            response.push_back({
                {"name", sname},
                {"id", sname},
                {"status", status},
                {"halt_reason", pause_reason},
                {"type", strategy.get() == strategy_manager_.manual() ? "builtin" : "plugin"}
            });
        }

        send_json_response(res, response.dump());
    } catch (const std::exception& e) {
        send_error_response(res, e.what(), 500);
    }
}

void WebServer::handle_get_positions(uWS::HttpResponse<false>* res, uWS::HttpRequest* req) {
    try {
        auto all_positions = position_tracker_.get_all_positions();

        json response = json::object();
        for (const auto& [strategy_id, positions] : all_positions) {
            json strategy_positions = json::array();

            for (const auto& [instrument, position] : positions) {
                if (position.is_flat()) continue;  // Skip flat positions

                const price_t mark = pnl_calculator_.get_mark_price(instrument);
                const double unrealized = position.get_unrealized_pnl(mark);

                strategy_positions.push_back({
                    {"instrument", position.instrument},
                    {"quantity", from_qty_t(position.quantity)},
                    {"avg_price", from_price_t(position.avg_price)},
                    {"realized_pnl", from_price_t(position.realized_pnl)},
                    {"unrealized_pnl", unrealized},
                    {"mark_price", from_price_t(mark)},
                    {"last_update_time", position.last_update_time}
                });
            }

            if (!strategy_positions.empty()) {
                response[strategy_id] = strategy_positions;
            }
        }

        send_json_response(res, response.dump());
    } catch (const std::exception& e) {
        send_error_response(res, e.what(), 500);
    }
}

void WebServer::handle_get_pnl(uWS::HttpResponse<false>* res, uWS::HttpRequest* req) {
    try {
        const uint64_t now_ns = get_timestamp_ns();
        auto all_pnl = pnl_calculator_.calculate_all_pnl(now_ns);

        json response = json::object();
        for (const auto& [strategy_id, pnl] : all_pnl) {
            response[strategy_id] = {
                {"realized_pnl", pnl.get_realized()},
                {"unrealized_pnl", pnl.get_unrealized()},
                {"total_fees", pnl.get_fees()},
                {"total_pnl", pnl.get_total()},
                {"timestamp_ns", pnl.timestamp_ns}
            };
        }

        send_json_response(res, response.dump());
    } catch (const std::exception& e) {
        send_error_response(res, e.what(), 500);
    }
}

void WebServer::handle_get_strategy_positions(uWS::HttpResponse<false>* res, uWS::HttpRequest* req,
                                                const std::string& strategy_id) {
    try {
        auto positions = position_tracker_.get_all_positions(strategy_id);

        json response = json::array();
        for (const auto& [instrument, position] : positions) {
            if (position.is_flat()) continue;  // Skip flat positions

            response.push_back({
                {"instrument", position.instrument},
                {"quantity", from_qty_t(position.quantity)},
                {"avg_price", from_price_t(position.avg_price)},
                {"realized_pnl", from_price_t(position.realized_pnl)},
                {"last_update_time", position.last_update_time}
            });
        }

        send_json_response(res, response.dump());
    } catch (const std::exception& e) {
        send_error_response(res, e.what(), 500);
    }
}

void WebServer::handle_get_strategy_pnl(uWS::HttpResponse<false>* res, uWS::HttpRequest* req,
                                         const std::string& strategy_id) {
    try {
        const uint64_t now_ns = get_timestamp_ns();
        auto pnl = pnl_calculator_.calculate_pnl(strategy_id, now_ns);

        json response = {
            {"strategy_id", pnl.strategy_id},
            {"realized_pnl", pnl.get_realized()},
            {"unrealized_pnl", pnl.get_unrealized()},
            {"total_fees", pnl.get_fees()},
            {"total_pnl", pnl.get_total()},
            {"timestamp_ns", pnl.timestamp_ns}
        };

        send_json_response(res, response.dump());
    } catch (const std::exception& e) {
        send_error_response(res, e.what(), 500);
    }
}

void WebServer::handle_ws_open(uWS::WebSocket<false, true, void*>* ws) {
    LOG_INFO("WebServer: WebSocket connection opened");
    all_ws_clients_.insert(ws);

    // Send welcome message. The instruments ladders can show go only to a client that asks: the
    // list runs to megabytes, and a window with no ladder has no use for it.
    std::string welcome = R"({"type":"welcome","message":"Connected to SlickTrader"})";
    send_text(ws, welcome);

    // On the socket, not over REST: an answer there could come after a later change here.
    if (sim_) {
        send_text(ws, sim_json("sim_status"));
    }
}

void WebServer::handle_ws_message(uWS::WebSocket<false, true, void*>* ws, std::string_view message) {
    // A client uWS dropped a send for is closed at the end of this loop pass. Until then its asks
    // are only dropped too, and uWS may hand over thousands at once, each snapshot costing the
    // book's depth: answering them held its close back for seconds.
    if (!lagging_.empty() && lagging_.contains(ws)) [[unlikely]] {
        return;
    }
    try {
        auto msg = json::parse(message);
        std::string type = msg.value("type", "");

        if (type == "subscribe") {
            std::string channel = msg.value("channel", "");
            std::string instrument = msg.value("instrument", "");

            if (channel == "instruments") {
                // All of them now, then what is new from process_events().
                instrument_clients_.insert(ws);
                send_instruments(ws);
            } else if (channel == "level2" && !instrument.empty()) {
                const Level2Book* book = level2_streams_.subscribe(ws, instrument);
                if (!book) {
                    // Debug: a page sending these in a loop would flood the log.
                    LOG_DEBUG("WebServer: level2 subscription to '{}' refused: no instrument has a name that "
                              "long, or the client watches {} already",
                              instrument, decltype(level2_streams_)::MAX_STREAMS_PER_CLIENT);
                    return;
                }

                // The first ladder on one of MANUAL's has it held at its broker, its book emptied
                // if it went stale since it was last let go.
                if (level2_streams_.watchers(instrument) == 1 && !watched(instrument)) {
                    send_text(ws, json{{"type", "subscription_error"},
                                       {"channel", channel},
                                       {"instrument", instrument},
                                       {"message", "could not ask for its market data"}}
                                      .dump());
                }

                json response = {
                    {"type", "subscribed"},
                    {"channel", channel},
                    {"instrument", instrument}
                };
                send_text(ws, response.dump());

                // The broker's own snapshot may have streamed before this browser asked, so it
                // starts from the book as it stands. Again on a repeat: a page that built its
                // ladder anew asks again, and has nothing to start from otherwise. Empty while its
                // broker's feed is down: the book is as the feed left it, and the snapshot that
                // follows the reconnect replaces it.
                LOG_INFO("WebServer: Client subscribed to level2 for {}", instrument);
                const auto& brokers = BrokerStatusRegistry::instance();
                const BrokerId broker = book->broker();
                const bool stale = broker != BrokerId::UNKNOWN && brokers.is_md_enabled(broker) &&
                                   !brokers.is_md_connected(broker);
                write_level2_message(level2_message_, instrument, book->event_time_ns(), book->sequence_num(),
                                     true, [&](auto&& emit) {
                                         if (!stale) {
                                             book->for_each(emit);
                                         }
                                     });
                send_text(ws, level2_message_);
                // Its LTQ, from the trade before this browser asked.
                if (const LastTrade* trade = level2_streams_.last_trade(instrument); trade && !stale) {
                    write_trade_message(trade_message_, instrument, *trade);
                    send_text(ws, trade_message_);
                }
            } else {
                LOG_WARN("WebServer: Invalid subscription request - channel: {}, instrument: {}", channel, instrument);
            }
        } else if (type == "unsubscribe") {
            std::string channel = msg.value("channel", "");
            std::string instrument = msg.value("instrument", "");

            if (channel == "level2" && level2_streams_.unsubscribe(ws, instrument)) {
                LOG_INFO("WebServer: Client unsubscribed from level2 for {}", instrument);
                if (level2_streams_.watchers(instrument) == 0) {
                    unwatched(instrument);
                }
            }
        } else if (type == "ping") {
            send_text(ws, R"({"type":"pong"})");
        } else {
            LOG_WARN("WebServer: Unknown WebSocket message type: {}", type);
        }
    } catch (const std::exception& e) {
        LOG_ERROR("WebServer: Error handling WebSocket message: {}", e.what());
    }
}

void WebServer::handle_ws_close(uWS::WebSocket<false, true, void*>* ws) {
    // Remove from all connected clients and from the books it watched
    all_ws_clients_.erase(ws);
    instrument_clients_.erase(ws);
    level2_streams_.remove(ws, [this](std::string_view instrument) { unwatched(instrument); });
    lagging_.erase(ws);

    LOG_INFO("WebServer: WebSocket connection closed and cleaned up");
}

void WebServer::send_text(Socket* ws, std::string_view message) {
    if (ws->send(message, uWS::OpCode::TEXT) == Socket::SendStatus::DROPPED) [[unlikely]] {
        lagging_.insert(ws);
    }
}

void WebServer::close_lagging() {
    // Every pass: the exchange below builds a set, which allocates on MSVC.
    if (lagging_.empty()) [[likely]] {
        return;
    }
    // close() runs the close handler now, so not from send_text(): a broadcast may be walking
    // the clients it would remove this one from.
    for (auto* ws : std::exchange(lagging_, {})) {
        LOG_WARN("WebServer: closing a WebSocket client {} KB behind, so it reconnects in step",
                 ws->getBufferedAmount() / 1024);
        ws->close();
    }
}

void WebServer::send_json_response(uWS::HttpResponse<false>* res, const std::string& json, int status) {
    // Status first: uWS sends 200 OK with the first header written ahead of one, and ignores
    // the status written after, so every error went out as a success.
    res->writeStatus(status_line(status));
    add_cors_headers(res);
    res->writeHeader("Content-Type", "application/json");
    res->end(json);
}

void WebServer::send_error_response(uWS::HttpResponse<false>* res, const std::string& error, int status) {
    json response = {
        {"error", error}
    };
    send_json_response(res, dump_lossy(response), status);
}

void WebServer::add_cors_headers(uWS::HttpResponse<false>* res) {
    if (config_.enable_cors) {
        res->writeHeader("Access-Control-Allow-Origin", "*");
        res->writeHeader("Access-Control-Allow-Methods", "GET, POST, PUT, DELETE, OPTIONS");
        res->writeHeader("Access-Control-Allow-Headers", "Content-Type");
    }
}

void WebServer::handle_post_order(uWS::HttpResponse<false>* res, uWS::HttpRequest* req, std::string_view body) {
    try {
        auto order_data = json::parse(body);

        // Validate required fields
        if (!order_data.contains("instrument") ||
            !order_data.contains("side") || !order_data.contains("quantity") || !order_data.contains("broker_id")) {
            send_error_response(res, "Missing required fields: instrument, broker_id, side, quantity", 400);
            return;
        }

        const std::string strategy_id = ManualStrategy::ID;
        std::string instrument = order_data["instrument"];
        // Wide, and range checked before they narrow: read as a byte, 258 was broker 2.
        const int64_t broker_id_raw = order_data["broker_id"].get<int64_t>();
        std::string side_str = order_data["side"];
        double quantity = order_data["quantity"];

        // Optional fields
        std::string order_type = order_data.value("type", "market");
        double price = order_data.value("price", std::numeric_limits<double>::quiet_NaN());
        const int64_t tif_raw = order_data.value("time_in_force", int64_t{0});  // Default to GTC

        // Only a broker this engine built, and one that can take the order now: the strategy
        // would turn it down anyway, and the caller would hear nothing of why.
        const auto& brokers = BrokerStatusRegistry::instance();
        if (broker_id_raw <= 0 || broker_id_raw >= static_cast<int64_t>(BrokerId::_BROKER_ID_COUNT_) ||
            !brokers.is_registered(static_cast<BrokerId>(broker_id_raw))) {
            std::string registered;
            for (size_t i = 1; i < static_cast<size_t>(BrokerId::_BROKER_ID_COUNT_); ++i) {
                if (brokers.is_registered(static_cast<BrokerId>(i))) {
                    registered += std::format("{}{} ({})", registered.empty() ? "" : ", ", brokers.all()[i].name, i);
                }
            }
            send_error_response(res, std::format("No broker {} in this engine. It has: {}", broker_id_raw,
                                                 registered.empty() ? "none" : registered), 400);
            return;
        }
        const BrokerId broker_id = static_cast<BrokerId>(broker_id_raw);
        if (const char* reason = brokers.order_unavailable_reason(broker_id)) {
            send_error_response(res, std::format("{}: {}", brokers.get(broker_id).name, reason), 503);
            return;
        }

        // Validate time_in_force
        if (tif_raw < 0 || tif_raw > static_cast<int64_t>(TimeInForce::DAY)) {  // Valid range is 0-4
            send_error_response(res, "Invalid time_in_force: must be 0 (GTC), 1 (IOC), 2 (FOK), 3 (GTD) or 4 (DAY)", 400);
            return;
        }
        const TimeInForce tif = static_cast<TimeInForce>(tif_raw);

        // Validate side
        Side side;
        if (side_str == "buy" || side_str == "BUY") {
            side = Side::BUY;
        } else if (side_str == "sell" || side_str == "SELL") {
            side = Side::SELL;
        } else {
            send_error_response(res, "Invalid side: must be 'buy' or 'sell'", 400);
            return;
        }

        // Validate order type
        OrderType type;
        if (order_type == "market") {
            type = OrderType::MARKET;
        } else if (order_type == "limit") {
            type = OrderType::LIMIT;
            if (price <= 0.0) {
                send_error_response(res, "Limit orders require a valid price", 400);
                return;
            }
        } else {
            send_error_response(res, "Invalid order type: must be 'market' or 'limit'", 400);
            return;
        }

        // Submit the order through the strategy
        LOG_INFO("WebServer: Manual order request - Strategy: {}, Instrument: {}, Broker: {}, Side: {}, {}@{}, Type: {}, TIF: {}",
                 strategy_id, instrument, static_cast<int>(broker_id), side_str, quantity, price, order_type, tif_raw);

        auto strategy = strategy_manager_.get_strategy(strategy_id);
        if (!strategy) {
            LOG_ERROR("WebServer: strategy {} not found", strategy_id);
            send_error_response(res, "Strategy not found", 404);
            return;
        }
        std::string refusal;
        std::string client_order_id = reinterpret_pointer_cast<StrategyBase>(strategy)->submit_order(
            instrument, broker_id, side, to_qty_t(quantity), type, to_price_t(price), tif, true, &refusal);
        if (client_order_id.empty()) {
            // Turned down before it left the engine: by risk, or by a broker gone since the check above.
            send_error_response(res, "Order rejected: " + refusal, 422);
            return;
        }

        // Seed WebServer-side tracking so handle_get_orders() can return it immediately
        TrackedOrder t;
        t.strategy_id     = strategy_id;
        t.client_order_id = client_order_id;
        t.instrument      = instrument;
        t.side            = side_str;
        t.type            = static_cast<int>(type);
        t.price           = price;
        t.qty             = quantity;
        t.remaining_qty   = quantity;
        t.status          = "PENDING_NEW";
        t.created_time    = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count());
        t.last_update_time = t.created_time;
        open_orders_[client_order_id] = std::move(t);

        json response = {
            {"success", true},
            {"message", "Order submitted successfully"},
            {"order", {
                {"strategy_id", strategy_id},
                {"instrument", instrument},
                {"broker_id", broker_id_raw},
                {"side", side_str},
                {"quantity", quantity},
                {"type", order_type},
                {"price", price},
                {"time_in_force", tif_raw}
            }}
        };

        send_json_response(res, response.dump(), 202);  // 202 Accepted
    } catch (const json::exception& e) {
        send_error_response(res, std::string("Invalid JSON: ") + e.what(), 400);
    } catch (const std::exception& e) {
        send_error_response(res, e.what(), 500);
    }
}

void WebServer::handle_post_strategy_control(uWS::HttpResponse<false>* res, uWS::HttpRequest* req,
                                               const std::string& strategy_id, std::string_view body) {
    try {
        auto control_data = json::parse(body);

        if (!control_data.contains("action")) {
            send_error_response(res, "Missing required field: action", 400);
            return;
        }

        std::string action = control_data["action"];

        // TODO: Implement actual strategy control
        // For now, just log and return
        LOG_INFO("WebServer: Strategy control request - Strategy: {}, Action: {}", strategy_id, action);

        if (action == "start" || action == "resume") {
            bool ok = strategy_manager_.start_strategy(strategy_id);
            if (!ok) {
                send_error_response(res, "Strategy not found: " + strategy_id, 404);
                return;
            }
            send_json_response(res, json{{"success", true}, {"strategy_id", strategy_id}, {"action", action}}.dump());
        } else if (action == "stop" || action == "pause") {
            bool ok = strategy_manager_.stop_strategy(strategy_id);
            if (!ok) {
                send_error_response(res, "Strategy not found: " + strategy_id, 404);
                return;
            }
            send_json_response(res, json{{"success", true}, {"strategy_id", strategy_id}, {"action", action}}.dump());
        } else {
            send_error_response(res, "Invalid action: must be 'start', 'stop', 'pause', or 'resume'", 400);
        }

    } catch (const json::exception& e) {
        send_error_response(res, std::string("Invalid JSON: ") + e.what(), 400);
    } catch (const std::exception& e) {
        send_error_response(res, e.what(), 500);
    }
}

void WebServer::handle_get_risk_limits(uWS::HttpResponse<false>* res, uWS::HttpRequest* req,
                                         const std::string& strategy_id) {
    try {
        auto limits = risk_manager_.get_limits(strategy_id);

        json response = {
            {"strategy_id", strategy_id},
            {"max_position_size", from_qty_t(limits.max_position_size)},
            {"max_order_value", from_price_t(limits.max_order_value)},
            {"max_orders_per_second", limits.max_orders_per_second},
            {"max_loss_per_strategy", from_price_t(limits.max_loss_per_strategy)},
            {"halted", risk_manager_.is_halted(strategy_id)}
        };

        // Add per-instrument limits if any
        if (!limits.instrument_limits.empty()) {
            json inst_limits = json::object();
            for (const auto& [instrument, inst_limit] : limits.instrument_limits) {
                inst_limits[instrument] = {
                    {"max_position_size", from_qty_t(inst_limit.max_position_size)},
                    {"max_order_value", from_price_t(inst_limit.max_order_value)}
                };
            }
            response["instrument_limits"] = inst_limits;
        }

        send_json_response(res, response.dump());
    } catch (const std::exception& e) {
        send_error_response(res, e.what(), 500);
    }
}

void WebServer::handle_put_risk_limits(uWS::HttpResponse<false>* res, uWS::HttpRequest* req,
                                         const std::string& strategy_id, std::string_view body) {
    try {
        auto update_data = json::parse(body);

        // Get current limits
        auto limits = risk_manager_.get_limits(strategy_id);

        // Update provided fields
        if (update_data.contains("max_position_size")) {
            limits.max_position_size = to_qty_t(update_data["max_position_size"].get<double>());
        }

        if (update_data.contains("max_order_value")) {
            limits.max_order_value = to_price_t(update_data["max_order_value"].get<double>());
        }

        if (update_data.contains("max_orders_per_second")) {
            limits.max_orders_per_second = update_data["max_orders_per_second"].get<uint32_t>();
        }

        if (update_data.contains("max_loss_per_strategy")) {
            limits.max_loss_per_strategy = to_price_t(update_data["max_loss_per_strategy"].get<double>());
        }

        // Update per-instrument limits
        if (update_data.contains("instrument_limits") && update_data["instrument_limits"].is_object()) {
            for (const auto& [instrument, inst_data] : update_data["instrument_limits"].items()) {
                InstrumentRiskLimits inst_limits;

                if (inst_data.contains("max_position_size")) {
                    inst_limits.max_position_size = to_qty_t(inst_data["max_position_size"].get<double>());
                }

                if (inst_data.contains("max_order_value")) {
                    inst_limits.max_order_value = to_price_t(inst_data["max_order_value"].get<double>());
                }

                limits.instrument_limits[instrument] = inst_limits;
            }
        }

        // Apply updated limits
        risk_manager_.set_limits(strategy_id, limits);

        LOG_INFO("WebServer: Updated risk limits for strategy {}", strategy_id);

        json response = {
            {"success", true},
            {"message", "Risk limits updated successfully"},
            {"strategy_id", strategy_id}
        };

        send_json_response(res, response.dump());
    } catch (const json::exception& e) {
        send_error_response(res, std::string("Invalid JSON: ") + e.what(), 400);
    } catch (const std::exception& e) {
        send_error_response(res, e.what(), 500);
    }
}

void WebServer::handle_get_strategy_config(uWS::HttpResponse<false>* res, uWS::HttpRequest* req,
                                             const std::string& strategy_id) {
    auto strategy = strategy_manager_.get_strategy(strategy_id);
    if (!strategy) {
        send_error_response(res, "Strategy not found: " + strategy_id, 404);
        return;
    }
    auto* base = dynamic_cast<StrategyBase*>(strategy.get());
    if (!base) {
        send_error_response(res, "Strategy does not support config", 400);
        return;
    }
    send_json_response(res, base->get_config().dump(2));
}

void WebServer::handle_put_strategy_config(uWS::HttpResponse<false>* res, uWS::HttpRequest* req,
                                            const std::string& strategy_id, std::string_view body) {
    try {
        auto params = json::parse(body);
        if (!params.is_object()) {
            send_error_response(res, "Parameters must be a JSON object", 400);
            return;
        }

        auto strategy = strategy_manager_.get_strategy(strategy_id);
        if (!strategy) {
            send_error_response(res, "Strategy not found: " + strategy_id, 404);
            return;
        }
        auto* base = dynamic_cast<StrategyBase*>(strategy.get());
        if (!base) {
            send_error_response(res, "Strategy does not support config", 400);
            return;
        }

        // Hand the update to the worker thread rather than calling set_config() from here:
        // a strategy's on_config() may touch state that only its own thread owns.
        if (!publish_strategy_config(strategy_id, params)) {
            send_error_response(res, "Could not publish the config update", 503);
            return;
        }
        save_strategy_parameters(strategy_id, params);

        LOG_INFO("WebServer: Published config update for strategy {}", strategy_id);

        json response = {
            {"success", true},
            {"message", "Config updated successfully"},
            {"strategy_id", strategy_id}
        };
        send_json_response(res, response.dump());
    } catch (const json::exception& e) {
        send_error_response(res, std::string("Invalid JSON: ") + e.what(), 400);
    } catch (const std::exception& e) {
        send_error_response(res, e.what(), 500);
    }
}

bool WebServer::publish_strategy_config(const std::string& strategy_id, const nlohmann::json& params) {
    if (!config_producer_buffer_) {
        LOG_ERROR("WebServer: no config producer registered — cannot publish an update for {}",
                  strategy_id);
        return false;
    }

    const std::string text = params.dump();
    if (text.size() > MAX_STRATEGY_CONFIG_LENGTH) {
        LOG_ERROR("WebServer: config for {} is {} bytes, over the {} byte limit",
                  strategy_id, text.size(), MAX_STRATEGY_CONFIG_LENGTH);
        return false;
    }
    if (strategy_id.size() >= MAX_STRATEGY_NAME_LENGTH) {
        LOG_ERROR("WebServer: strategy name '{}' is too long to publish", strategy_id);
        return false;
    }

    // Trailing flexible array, so the published size covers the header plus the JSON text.
    const uint32_t size = StrategyConfigEvent::size_for(text.size());
    return EventSerializer::publish<StrategyConfigEvent>(
        *config_producer_buffer_, size, [&](StrategyConfigEvent& event) {
            event.timestamp_ns = get_timestamp_ns();
            event.set_strategy(strategy_id);
            event.set_config(text);
        });
}

// Mirrors StrategyManager::load_strategies(): the per-strategy files live in
// strategy_configs_folder as *.config.json and are keyed by the "name" INSIDE the
// file, not by the filename, so that is what we match on here.
bool WebServer::save_to_strategy_config_file(const std::string& configs_folder,
                                             const std::string& strategy_id,
                                             const nlohmann::json& params) {
    std::error_code ec;
    if (configs_folder.empty() || !std::filesystem::exists(configs_folder, ec)) {
        return false;
    }

    for (const auto& entry : std::filesystem::directory_iterator(configs_folder, ec)) {
        if (ec) break;
        if (!entry.is_regular_file()) continue;
        if (!entry.path().filename().string().ends_with(".config.json")) continue;

        json strategy_json;
        {
            std::ifstream in(entry.path());
            if (!in.is_open()) continue;
            try {
                strategy_json = json::parse(in);
            } catch (const json::exception& e) {
                LOG_WARN("WebServer: skipping unparsable strategy config {}: {}",
                         entry.path().filename().string(), e.what());
                continue;
            }
        }
        if (strategy_json.value("name", "") != strategy_id) continue;

        // Only the parameters block is ours; enabled and risk_limits stay as written.
        strategy_json["parameters"] = params;

        const auto path = entry.path().string();
        std::ofstream out(path, std::ios::trunc);
        if (!out.is_open()) {
            LOG_ERROR("WebServer: cannot open {} for writing", path);
            return false;
        }
        out << strategy_json.dump(4) << "\n";
        LOG_INFO("WebServer: Persisted config for strategy {} to {}", strategy_id, path);
        return true;
    }
    return false;
}

void WebServer::save_strategy_parameters(const std::string& strategy_id, const nlohmann::json& params) {
    if (config_path_.empty()) {
        LOG_WARN("WebServer: config_path not set — cannot persist strategy config");
        return;
    }
    try {
        std::ifstream in(config_path_);
        auto config = json::parse(in);
        in.close();

        // Preferred layout: one <name>.config.json per strategy in the configs folder.
        // Resolve the folder exactly as StrategyManager::load_strategies() does, so we
        // write the file that will actually be read back at startup.
        if (config.contains("strategies") && config["strategies"].is_object()) {
            const auto& strategies = config["strategies"];
            const auto plugins_folder = strategies.value("strategy_plugins_folder",
                                                         std::string("strategies"));
            const auto configs_folder = strategies.value("strategy_configs_folder",
                                                         plugins_folder);
            if (save_to_strategy_config_file(configs_folder, strategy_id, params)) {
                return;
            }
        }

        // Legacy layout: the parameters live inline in a "strategies" array in the
        // main config. Only rewrite the file when the strategy is actually in it —
        // an unconditional rewrite reports success while persisting nothing.
        if (config.contains("strategies") && config["strategies"].is_array()) {
            for (auto& s : config["strategies"]) {
                if (s.value("name", "") == strategy_id) {
                    s["parameters"] = params;
                    std::ofstream out(config_path_);
                    out << config.dump(2);
                    LOG_INFO("WebServer: Persisted config for strategy {} to {}",
                             strategy_id, config_path_);
                    return;
                }
            }
        }

        LOG_WARN("WebServer: no config file found for strategy {} — the running strategy "
                 "has the new parameters, but they will not survive a restart", strategy_id);
    } catch (const std::exception& e) {
        LOG_ERROR("WebServer: Failed to save config for strategy {}: {}", strategy_id, e.what());
    }
}

void WebServer::handle_post_halt_strategy(uWS::HttpResponse<false>* res, uWS::HttpRequest* req,
                                            const std::string& strategy_id, std::string_view body) {
    try {
        auto halt_data = json::parse(body);
        std::string reason = halt_data.value("reason", "Manual halt via API");

        risk_manager_.halt_strategy(strategy_id, reason);

        LOG_INFO("WebServer: Halted strategy {} - Reason: {}", strategy_id, reason);

        json response = {
            {"success", true},
            {"message", "Strategy halted successfully"},
            {"strategy_id", strategy_id},
            {"reason", reason}
        };

        send_json_response(res, response.dump());
    } catch (const json::exception& e) {
        send_error_response(res, std::string("Invalid JSON: ") + e.what(), 400);
    } catch (const std::exception& e) {
        send_error_response(res, e.what(), 500);
    }
}

void WebServer::handle_post_resume_strategy(uWS::HttpResponse<false>* res, uWS::HttpRequest* req,
                                              const std::string& strategy_id) {
    try {
        risk_manager_.resume_strategy(strategy_id);

        LOG_INFO("WebServer: Resumed strategy {}", strategy_id);

        json response = {
            {"success", true},
            {"message", "Strategy resumed successfully"},
            {"strategy_id", strategy_id}
        };

        send_json_response(res, response.dump());
    } catch (const std::exception& e) {
        send_error_response(res, e.what(), 500);
    }
}

void WebServer::handle_get_orders(uWS::HttpResponse<false>* res, uWS::HttpRequest* req) {
    // Use WebServer-side open_orders_ (accessed only from uWS thread — no data race)
    json response = json::array();
    for (const auto& [cid, t] : open_orders_) {
        response.push_back({
            {"strategy_id",      t.strategy_id},
            {"order_id",         t.order_id},
            {"client_order_id",  t.client_order_id},
            {"instrument",       t.instrument},
            {"side",             t.side},
            {"type",             t.type},
            {"price",            t.price},
            {"qty",              t.qty},
            {"filled_qty",       t.filled_qty},
            {"remaining_qty",    t.remaining_qty},
            {"status",           t.status},
            {"created_time",     t.created_time},
            {"last_update_time", t.last_update_time}
        });
    }
    send_json_response(res, response.dump());
}

void WebServer::handle_delete_order(uWS::HttpResponse<false>* res, uWS::HttpRequest* req,
                                     const std::string& strategy_id, const std::string& order_id,
                                     std::string_view body) {
    try {
        auto data = json::parse(body);
        if (!data.contains("client_order_id")) {
            send_error_response(res, "Missing required field: client_order_id", 400);
            return;
        }
        std::string client_order_id = data["client_order_id"];

        auto strategy = strategy_manager_.get_strategy(strategy_id);
        if (!strategy) {
            send_error_response(res, "Strategy not found", 404);
            return;
        }

        reinterpret_pointer_cast<StrategyBase>(strategy)->cancel_order(order_id, client_order_id);

        // The order stays tracked until the broker's ORDER_CANCEL says it's gone: a cancel can be
        // refused, or fail on the way, and leave it live. That event tells the UI, with the
        // order's details, which went missing when it came after the order was dropped here.

        LOG_INFO("WebServer: Cancel order {} for strategy {}", order_id, strategy_id);
        send_json_response(res, R"({"success":true,"message":"Cancel request submitted"})", 202);
    } catch (const json::exception& e) {
        send_error_response(res, std::string("Invalid JSON: ") + e.what(), 400);
    } catch (const std::exception& e) {
        send_error_response(res, e.what(), 500);
    }
}

void WebServer::handle_put_order(uWS::HttpResponse<false>* res, uWS::HttpRequest* req,
                                  const std::string& strategy_id, const std::string& order_id,
                                  std::string_view body) {
    try {
        auto data = json::parse(body);
        if (!data.contains("client_order_id")) {
            send_error_response(res, "Missing required field: client_order_id", 400);
            return;
        }

        std::string client_order_id = data["client_order_id"];
        double new_price    = data.value("new_price",    std::numeric_limits<double>::quiet_NaN());
        double new_quantity = data.value("new_quantity", std::numeric_limits<double>::quiet_NaN());

        if (std::isnan(new_price) && std::isnan(new_quantity)) {
            send_error_response(res, "At least one of new_price or new_quantity is required", 400);
            return;
        }

        auto strategy = strategy_manager_.get_strategy(strategy_id);
        if (!strategy) {
            send_error_response(res, "Strategy not found", 404);
            return;
        }

        auto* base = reinterpret_pointer_cast<StrategyBase>(strategy).get();
        const Order* existing = base->get_order(client_order_id);
        if (!existing) {
            send_error_response(res, "Order not found", 404);
            return;
        }

        price_t final_price = std::isnan(new_price)    ? existing->price : to_price_t(new_price);
        qty_t   final_qty   = std::isnan(new_quantity)  ? existing->qty : to_qty_t(new_quantity);

        base->modify_order(client_order_id, final_price, final_qty);

        LOG_INFO("WebServer: Modify order {} for strategy {} price={} qty={}",
                 order_id, strategy_id, from_price_t(final_price), from_qty_t(final_qty));
        send_json_response(res, R"({"success":true,"message":"Modify request submitted"})", 202);
    } catch (const json::exception& e) {
        send_error_response(res, std::string("Invalid JSON: ") + e.what(), 400);
    } catch (const std::exception& e) {
        send_error_response(res, e.what(), 500);
    }
}

void WebServer::handle_delete_all_orders(uWS::HttpResponse<false>* res, uWS::HttpRequest* req) {
    try {
        const auto& strategies = strategy_manager_.get_all_strategies();
        int strategy_count = 0;

        for (const auto& strategy : strategies) {
            reinterpret_pointer_cast<StrategyBase>(strategy)->cancel_all_orders();
            ++strategy_count;
        }

        // Each order stays tracked until its ORDER_CANCEL, as for one cancel.

        LOG_INFO("WebServer: Cancel all orders across {} strategies", strategy_count);
        json response = {
            {"success", true},
            {"message", "Cancel all request submitted"},
            {"strategies_affected", strategy_count}
        };
        send_json_response(res, response.dump(), 202);
    } catch (const std::exception& e) {
        send_error_response(res, e.what(), 500);
    }
}

void WebServer::process_events() {
    if (!running_.load(std::memory_order_acquire)) {
        return;  // Stop polling if server is shutting down
    }

    // The bus until it is empty, or PROCESS_EVENTS_BUDGET_NS is spent, so ladders keep up with a
    // busy feed and the loop still gets back to its sockets. The clock is read every 64 events.
    const uint64_t start_ns = get_timestamp_ns();
    const uint64_t deadline = start_ns + PROCESS_EVENTS_BUDGET_NS;
    for (uint32_t n = 1;; ++n) {
        auto record = event_mux_.read(event_cursor_);
        if (!record) {
            // no event available
            break;
        }

        const Event* event = reinterpret_cast<const Event*>(record.data);
        switch(event->type) {
            case EventType::LEVEL2_UPDATE: {
                const auto* level2_event = reinterpret_cast<const Level2UpdateEvent*>(event);
                broadcast_level2_update(*level2_event);
                break;
            }
            case EventType::TRADE:
                broadcast_trade(*reinterpret_cast<const TradeEvent*>(event));
                break;
            case EventType::TOB:
                // A mark moved. Many arrive per pass on a busy book and a browser needs
                // none of them individually, so they only raise a flag.
                pnl_changed_ = true;
                break;
            case EventType::ORDER_ACK: {
                const auto* ack = reinterpret_cast<const OrderAckEvent*>(event);
                handle_order_ack(*ack);
                break;
            }
            case EventType::ORDER_FILL: {
                const auto* fill = reinterpret_cast<const OrderFillEvent*>(event);
                // A broker's replay of its journal at startup is the run before's: the
                // positions it may still book reach the dashboard with the PnL.
                if (!fill->replayed) {
                    handle_order_fill(*fill);
                }
                break;
            }
            case EventType::ORDER_CANCEL: {
                const auto* cancel = reinterpret_cast<const OrderCancelEvent*>(event);
                handle_order_cancel(*cancel);
                break;
            }
            case EventType::ORDER_REJECT: {
                const auto* reject = reinterpret_cast<const OrderRejectEvent*>(event);
                handle_order_reject(*reject);
                break;
            }
            default:
                break;   // the dashboard shows no other event
        }
        if (n % 64 == 0 && get_timestamp_ns() >= deadline) {
            break;
        }
    }

    if (pnl_changed_) {
        const uint64_t now_ns = get_timestamp_ns();
        if (now_ns - last_pnl_broadcast_ns_ >= PNL_BROADCAST_INTERVAL_NS) {
            pnl_changed_ = false;
            last_pnl_broadcast_ns_ = now_ns;
            broadcast_pnl_update();
        }
    }

    index_listings();
    if (!listings_added_.empty() || releasing_ != 0) {
        const uint64_t now_ns = get_timestamp_ns();
        send_instruments_added(now_ns);
        release_holds(now_ns);
    }

    check_and_broadcast_broker_status();
    if (sim_ && sim_->due(start_ns)) [[unlikely]] {
        service_sim(start_ns);
    }
    close_lagging();

    uWS::Loop::get()->defer([this]() { process_events(); });
}

void WebServer::check_and_broadcast_broker_status() {
    auto& reg = BrokerStatusRegistry::instance();
    const auto& all = reg.all();
    bool changed = false;

    for (size_t i = 1; i < all.size(); ++i) {
        const auto& s = all[i];
        if (!reg.is_registered(static_cast<BrokerId>(i))) continue;
        auto& snap = last_broker_status_[i];
        bool me = s.md_enabled.load(std::memory_order_acquire);
        bool mc = s.md_connected.load(std::memory_order_acquire);
        bool oe = s.order_enabled.load(std::memory_order_acquire);
        bool oc = s.order_connected.load(std::memory_order_acquire);
        if (me != snap.md_enabled || mc != snap.md_connected ||
            oe != snap.order_enabled || oc != snap.order_connected) {
            snap = {me, mc, oe, oc};
            changed = true;
        }
    }

    if (!changed || all_ws_clients_.empty()) return;

    json brokers = json::array();
    for (size_t i = 1; i < all.size(); ++i) {
        const auto& s = all[i];
        if (!reg.is_registered(static_cast<BrokerId>(i))) continue;
        brokers.push_back({
            {"id", i},
            {"name", s.name},
            {"md", {
                {"enabled", last_broker_status_[i].md_enabled},
                {"connected", last_broker_status_[i].md_connected}
            }},
            {"order", {
                {"enabled", last_broker_status_[i].order_enabled},
                {"connected", last_broker_status_[i].order_connected}
            }}
        });
    }

    const std::string msg = json{{"type", "broker_status"}, {"brokers", brokers}}.dump();
    for (auto* ws : all_ws_clients_) {
        send_text(ws, msg);
    }
}

std::string_view WebServer::environment() const {
    const std::string_view sim = sim_ ? sim_->control().environment() : std::string_view();
    return sim.empty() ? std::string_view(environment_) : sim;
}

void WebServer::make_health_json() {
    health_json_ = json{{"status", "ok"},
                        {"version", SLICK_TRADER_VERSION},
                        {"environment", environment()},
                        {"production", is_production_environment(environment())}}.dump();
}

std::string WebServer::sim_json(std::string_view type) const {
    json out = sim_ ? sim_->control().to_json() : json::object();
    out["enabled"] = sim_ != nullptr;
    out["environment"] = environment();
    if (sim_) {
        out["address"] = sim_->address();
    }
    if (!type.empty()) {
        out["type"] = type;
    }
    return dump_lossy(out);
}

void WebServer::service_sim(uint64_t now_ns) {
    auto& control = sim_->control();
    const std::string_view was = environment();
    sim_->service(now_ns);
    if (environment() != was) {
        LOG_WARN("Environment: {} (not production)", environment());
        make_health_json();
    }

    const bool changed = control.take_changed();
    const auto answer = control.take_replay_answer();
    if (all_ws_clients_.empty()) {
        return;
    }
    if (changed) {
        broadcast(sim_json("sim_status"));
    }
    if (answer) {
        broadcast(dump_lossy(json{{"type", "sim_replay"}, {"ok", answer->ok}, {"message", answer->text}}));
    }
}

void WebServer::handle_post_sim_replay(uWS::HttpResponse<false>* res) {
    if (!sim_) {
        send_error_response(res, "Not a Sim environment", 404);
        return;
    }
    auto& control = sim_->control();
    if (!control.start_replay(get_timestamp_ns())) {
        send_error_response(res, control.start_blocked(), control.connected() ? 409 : 503);
        return;
    }
    LOG_INFO("WebServer: Replay start sent to slick-sim at {}", sim_->address());
    send_json_response(res, R"({"success":true,"message":"Replay start sent"})", 202);
}

void WebServer::broadcast_level2_update(const Level2UpdateEvent& event) {
    const auto& clients = level2_streams_.apply(event);

    // Most books have no watcher, as a page watches its ladder's alone. Skip the JSON for them.
    if (clients.empty()) {
        return;
    }
    write_level2_message(level2_message_, std::string_view(event.instrument), event.event_time_ns,
                         event.sequence_num, event.is_snapshot, [&](auto&& emit) {
                             for (uint16_t i = 0; i < event.num_levels; ++i) {
                                 emit(event.levels[i].price, event.levels[i].quantity, event.levels[i].side);
                             }
                         });
    for (auto* ws : clients) {
        send_text(ws, level2_message_);
    }
}

void WebServer::broadcast_trade(const TradeEvent& event) {
    const auto& clients = level2_streams_.trade(event);
    if (clients.empty()) {
        return;
    }
    write_trade_message(trade_message_, std::string_view(event.instrument),
                        LastTrade{event.price, event.quantity, event.side});
    for (auto* ws : clients) {
        send_text(ws, trade_message_);
    }
}

void WebServer::handle_workspace_change(uWS::HttpResponse<false>* res, std::string_view body,
                                        WorkspaceChange change) {
    const json request = json::parse(body, nullptr, false);
    const auto name = request.is_object() ? request.find("name") : request.end();
    if (!request.is_object() || name == request.end() || !name->is_string()) {
        send_error_response(res, "expected {\"name\":<workspace>}", 400);
        return;
    }
    const auto& key = name->get_ref<const std::string&>();
    WorkspaceStore::Result result;
    switch (change) {
    case WorkspaceChange::SAVE: {
        const auto windows = request.find("windows");
        result = workspaces_.save(key, windows == request.end() ? json() : *windows);
        break;
    }
    case WorkspaceChange::REMOVE: result = workspaces_.remove(key); break;
    case WorkspaceChange::USE: result = workspaces_.use(key); break;
    }
    if (!result.ok()) {
        send_error_response(res, result.error, result.status);
        return;
    }
    send_json_response(res, R"({"status":"ok"})");
}

void WebServer::handle_get_ladder_config(uWS::HttpResponse<false>* res, uWS::HttpRequest* req) {
    try {
        send_json_response(res, ladder_config_.dump());
    } catch (const std::exception& e) {
        send_error_response(res, e.what(), 500);
    }
}

void WebServer::handle_put_ladder_config(uWS::HttpResponse<false>* res, uWS::HttpRequest* req,
                                          const std::string& body) {
    try {
        auto new_config = json::parse(body);

        // Validate config structure
        if (!new_config.contains("default_qty")) {
            send_error_response(res, "Invalid ladder config format: missing required fields", 400);
            return;
        }

        // Update in-memory config
        ladder_config_ = new_config;

        LOG_INFO("WebServer: Updated ladder config - default_qty: {}",
                 ladder_config_["default_qty"].get<double>());

        json response = {
            {"status", "ok"},
            {"message", "Ladder config updated successfully"}
        };
        send_json_response(res, response.dump());

    } catch (const json::exception& e) {
        send_error_response(res, std::string("Invalid JSON: ") + e.what(), 400);
    } catch (const std::exception& e) {
        send_error_response(res, e.what(), 500);
    }
}

void WebServer::handle_order_ack(const OrderAckEvent& ack) {
    std::string cid(ack.client_order_id);
    std::string oid(ack.order_id);

    // An ack can come without its client_order_id, as Coinbase's OPEN can: its order_id names the
    // order. One that names no order here is kept off the map and the UI.
    if (cid.empty()) {
        const auto cid_it = oid_to_cid_.find(oid);
        if (cid_it == oid_to_cid_.end()) {
            return;
        }
        cid = cid_it->second;
    }

    // A price or qty of 0 (or NULL_PRICE) is one the ack didn't know: the tracked one stands, and
    // goes out. An ack that changes nothing tracked, a broker repeating itself, goes out not at all.
    const bool has_price = ack.price != NULL_PRICE && ack.price != 0;
    const std::string status(to_string(ack.status));
    double price = has_price ? from_price_t(ack.price) : 0.0;
    double qty   = from_qty_t(ack.quantity);
    double remaining = qty;
    std::string strategy_id;
    auto it = open_orders_.find(cid);
    if (it != open_orders_.end()) {
        // Update existing entry — covers both initial new-order ACK and modify-ack
        auto& t = it->second;
        const bool changed = (!oid.empty() && t.order_id != oid) || t.status != status ||
                             (has_price && t.price != price) || (ack.quantity != 0 && t.qty != qty);
        if (!oid.empty()) {
            t.order_id       = oid;
            oid_to_cid_[oid] = cid;
        }
        t.status           = status;
        t.last_update_time = ack.timestamp_ns;
        if (has_price) {
            t.price = price;
        }
        if (ack.quantity != 0) {
            t.qty           = qty;
            t.remaining_qty = qty;
        }
        if (!changed) {
            return;
        }
        price       = t.price;
        qty         = t.qty;
        remaining   = t.remaining_qty;
        strategy_id = t.strategy_id;
    } else if (!oid.empty()) {
        // Algo-submitted order: not yet in open_orders_ — create entry now.
        // We can derive strategy from client_order_id prefix (name_<timestamp>)
        auto sep = cid.rfind('_');
        if (sep != std::string::npos) strategy_id = cid.substr(0, sep);

        TrackedOrder t;
        t.strategy_id      = strategy_id;
        t.client_order_id  = cid;
        t.order_id         = oid;
        t.instrument       = std::string(ack.instrument);
        t.side             = (ack.side == Side::BUY) ? "buy" : "sell";
        t.type             = static_cast<int>(ack.order_type);
        t.price            = price;
        t.qty              = qty;
        t.remaining_qty    = qty;
        t.status           = status;
        t.created_time     = ack.timestamp_ns;
        t.last_update_time = ack.timestamp_ns;
        open_orders_[cid]  = std::move(t);
        oid_to_cid_[oid]   = cid;
    }

    // A cancel needs strategy_id and client_order_id, and a ladder's Work column cancels MANUAL's
    // orders from what the ack says.
    json msg;
    msg["type"]            = "order_update";
    msg["event"]           = "ack";
    msg["order_id"]        = oid;
    msg["instrument"]      = std::string(ack.instrument);
    msg["side"]            = (ack.side == Side::BUY) ? "buy" : "sell";
    msg["price"]           = price;
    msg["qty"]             = qty;
    msg["remaining_qty"]   = remaining;
    msg["status"]          = status;
    msg["strategy_id"]     = strategy_id;
    msg["client_order_id"] = cid;
    broadcast(msg.dump());
}

void WebServer::handle_order_fill(const OrderFillEvent& fill) {
    std::string oid(fill.order_id);

    if (fill.scope == FillScope::LEG) {
        // One leg of a multi-leg order's fill: a position in the leg, and nothing new about
        // the order, which its own fill already brought up to date.
        json msg;
        msg["type"]       = "order_update";
        msg["event"]      = "leg_fill";
        msg["order_id"]   = oid;
        msg["instrument"] = std::string(fill.instrument);
        msg["side"]       = (fill.side == Side::BUY) ? "buy" : "sell";
        msg["fill_price"] = from_price_t(fill.fill_price);
        msg["fill_qty"]   = from_qty_t(fill.fill_quantity);
        msg["fill_id"]    = std::string(fill.fill_id);
        msg["fee"]        = from_price_t(fill.fee_amount);
        msg["timestamp_ns"] = uint64_t{fill.timestamp_ns};   // a copy: json binds a reference, and fill is packed
        if (const auto cid_it = oid_to_cid_.find(oid); cid_it != oid_to_cid_.end()) {
            msg["client_order_id"] = cid_it->second;
            if (const auto it = open_orders_.find(cid_it->second); it != open_orders_.end()) {
                msg["strategy_id"] = it->second.strategy_id;
            }
        }
        broadcast_fill(msg);
        return;
    }

    // Capture tracked order fields before potential erasure. One not tracked is named by the fill.
    std::string instrument(fill.instrument), side(fill.side == Side::BUY ? "buy" : "sell"), fill_status;
    std::string strategy_id, client_order_id;
    double price = 0.0, qty = 0.0;

    auto cid_it = oid_to_cid_.find(oid);
    if (cid_it != oid_to_cid_.end()) {
        auto it = open_orders_.find(cid_it->second);
        if (it != open_orders_.end()) {
            instrument = it->second.instrument;
            side       = it->second.side;
            price      = it->second.price;
            qty        = it->second.qty;
            strategy_id     = it->second.strategy_id;
            client_order_id = it->second.client_order_id;

            double rem = from_qty_t(fill.remaining_quantity);
            it->second.remaining_qty    = rem;
            it->second.filled_qty       = it->second.qty - rem;
            it->second.last_update_time = fill.timestamp_ns;
            if (rem <= 0.0) {
                fill_status = "FILLED";
                open_orders_.erase(it);
                oid_to_cid_.erase(cid_it);
            } else {
                fill_status = "PARTIALLY_FILLED";
                it->second.status = fill_status;
            }
        }
    }

    json msg;
    msg["type"]          = "order_update";
    msg["event"]         = "fill";
    msg["order_id"]      = oid;
    msg["instrument"]    = instrument;
    msg["side"]          = side;
    msg["price"]         = price;
    msg["qty"]           = qty;
    msg["status"]        = fill_status;
    msg["fill_price"]    = from_price_t(fill.fill_price);
    msg["fill_qty"]      = from_qty_t(fill.fill_quantity);
    msg["remaining_qty"] = from_qty_t(fill.remaining_quantity);
    msg["fill_id"]       = std::string(fill.fill_id);
    msg["fee"]           = from_price_t(fill.fee_amount);
    msg["timestamp_ns"]  = uint64_t{fill.timestamp_ns};   // a copy, as above
    msg["strategy_id"]     = strategy_id;
    msg["client_order_id"] = client_order_id;
    broadcast_fill(msg);
}

void WebServer::handle_order_cancel(const OrderCancelEvent& cancel) {
    std::string oid(cancel.order_id);

    // Capture tracked order fields before erasure
    std::string instrument, side;
    double price = 0.0, qty = 0.0;
    bool tracked = false;

    auto cid_it = oid_to_cid_.find(oid);
    if (cid_it != oid_to_cid_.end()) {
        auto it = open_orders_.find(cid_it->second);
        if (it != open_orders_.end()) {
            instrument = it->second.instrument;
            side       = it->second.side;
            price      = it->second.price;
            qty        = it->second.qty;
            open_orders_.erase(it);
            tracked = true;
        }
        oid_to_cid_.erase(cid_it);
    }
    // One gone already, as a broker repeating the cancel says: nothing on any window to take off.
    if (!tracked) {
        LOG_DEBUG("WebServer: cancel of order {}, not open here - not sent on", oid);
        return;
    }

    json msg;
    msg["type"]       = "order_update";
    msg["event"]      = "cancel";
    msg["order_id"]   = oid;
    msg["instrument"] = instrument;
    msg["side"]       = side;
    msg["price"]      = price;
    msg["qty"]        = qty;
    broadcast(msg.dump());
}

void WebServer::handle_order_reject(const OrderRejectEvent& reject) {
    std::string cid(reject.client_order_id);

    // Capture tracked order fields before erasure
    std::string instrument, side, order_id;
    double price = 0.0, qty = 0.0;

    if (!cid.empty()) {
        auto it = open_orders_.find(cid);
        if (it != open_orders_.end()) {
            instrument = it->second.instrument;
            side       = it->second.side;
            price      = it->second.price;
            qty        = it->second.qty;
            order_id   = it->second.order_id;
            if (!order_id.empty()) oid_to_cid_.erase(order_id);
            open_orders_.erase(it);
        }
    }

    json msg;
    msg["type"]       = "order_update";
    msg["event"]      = "reject";
    msg["order_id"]   = order_id;
    msg["instrument"] = instrument;
    msg["side"]       = side;
    msg["price"]      = price;
    msg["qty"]        = qty;
    msg["reason"]     = std::string(reject.reason);
    broadcast(dump_lossy(msg));   // the broker's text, cut to fit
}

void WebServer::broadcast_fill(json& message) {
    const std::string& text = fills_.push(message);
    for (auto* ws : all_ws_clients_) {
        send_text(ws, text);
    }
}

void WebServer::handle_get_fills(uWS::HttpResponse<false>* res, uWS::HttpRequest* req) {
    std::string body;
    fills_.write_json(body);
    send_json_response(res, body);
}

void WebServer::index_listings() {
    const auto* manual = strategy_manager_.manual();
    if (manual == nullptr || manual->listed_count() == listings_indexed_) {
        return;
    }
    listings_indexed_ = manual->for_each_listed(listings_indexed_, [&](BrokerId broker, std::string_view instrument,
                                                                       price_t tick_size, qty_t min_qty) {
        auto [it, added] = listings_.try_emplace(std::string(instrument), Listing{broker, tick_size, false, min_qty});
        if (added) {
            listings_added_.push_back(&it->first);
        } else if (it->second.broker == broker && ((it->second.tick_size == 0 && tick_size != 0) ||
                                                   (it->second.min_qty == 0 && min_qty != 0))) {
            // a strategy's, defined: the ladder takes its tick and its smallest order
            if (it->second.tick_size == 0) {
                it->second.tick_size = tick_size;
            }
            if (it->second.min_qty == 0) {
                it->second.min_qty = min_qty;
            }
            listings_added_.push_back(&it->first);
        }
    });
}

void WebServer::send_instruments(Socket* ws) {
    index_listings();
    write_instruments(instruments_message_, "instruments", [&](auto&& emit) {
        for (const auto& [instrument, listing] : listings_) {
            emit(instrument, listing.broker, listing.tick_size, listing.min_qty);
        }
    });
    send_text(ws, instruments_message_);
}

void WebServer::send_instruments_added(uint64_t now_ns) {
    // At most once per interval: a channel's definitions arrive by the thousand. With no client
    // asking, nothing waits: one that asks gets the whole list.
    if (listings_added_.empty()) {
        return;
    }
    if (instrument_clients_.empty()) {
        listings_added_.clear();
        return;
    }
    if (now_ns - last_instruments_sent_ns_ < INSTRUMENTS_ADDED_INTERVAL_NS) {
        return;
    }
    last_instruments_sent_ns_ = now_ns;
    write_instruments(instruments_message_, "instruments_added", [&](auto&& emit) {
        for (const std::string* instrument : listings_added_) {
            const Listing& listing = listings_.find(*instrument)->second;
            emit(*instrument, listing.broker, listing.tick_size, listing.min_qty);
        }
    });
    listings_added_.clear();
    for (auto* ws : instrument_clients_) {
        send_text(ws, instruments_message_);
    }
}

bool WebServer::watched(std::string_view instrument) {
    if (const auto it = ladder_holds_.find(instrument); it != ladder_holds_.end()) {
        if (it->second.release_at_ns != 0) {
            it->second.release_at_ns = 0;   // back within the grace: the stream never stopped
            --releasing_;
        }
        return true;
    }
    index_listings();
    const auto listing = listings_.find(instrument);
    if (listing == listings_.end()) {
        return true;   // a name nobody lists is only watched
    }
    // Skip what a strategy already streams. It reaches the ladder anyway.
    const uint8_t feeds = (listing->second.book ? 0 : LADDER_BOOK) | (listing->second.trades ? 0 : LADDER_TRADES);
    if (feeds == 0) {
        return true;
    }
    if (!publish_ladder_subscription(listing->second.broker, instrument, true, feeds)) {
        return false;
    }
    ladder_holds_.try_emplace(std::string(instrument), LadderHold{listing->second.broker, 0});
    level2_streams_.renew(instrument);
    return true;
}

void WebServer::unwatched(std::string_view instrument) {
    const auto it = ladder_holds_.find(instrument);
    if (it != ladder_holds_.end() && it->second.release_at_ns == 0) {
        it->second.release_at_ns = get_timestamp_ns() + config_.ladder_release_ns;
        ++releasing_;
    }
}

void WebServer::release_holds(uint64_t now_ns) {
    if (releasing_ == 0) {
        return;
    }
    for (auto it = ladder_holds_.begin(); it != ladder_holds_.end();) {
        const LadderHold hold = it->second;
        if (hold.release_at_ns == 0 || now_ns < hold.release_at_ns) {
            ++it;
            continue;
        }
        // Kept for another pass if the bus has no room for it now: a release must not be lost.
        if (!publish_ladder_subscription(hold.broker, it->first, false)) {
            return;
        }
        level2_streams_.release(it->first);
        it = ladder_holds_.erase(it);
        --releasing_;
    }
}

bool WebServer::publish_ladder_subscription(BrokerId broker, std::string_view instrument, bool subscribe,
                                            uint8_t feeds) {
    if (!config_producer_buffer_) {
        LOG_ERROR("WebServer: no bus producer registered, so {} on {} is not {}", instrument, to_string(broker),
                  subscribe ? "held" : "released");
        return false;
    }
    return EventSerializer::publish<LadderSubscriptionEvent>(
        *config_producer_buffer_, [&](LadderSubscriptionEvent& event) {
            event.timestamp_ns = get_timestamp_ns();
            event.broker_id = broker;
            event.set_instrument(instrument);
            event.subscribe = subscribe;
            event.feeds = feeds;
        });
}

void WebServer::broadcast(std::string_view message) {
    for (auto* ws : all_ws_clients_) {
        send_text(ws, message);
    }
}

void WebServer::broadcast_pnl_update() {
    if (all_ws_clients_.empty()) return;

    const uint64_t now_ns = get_timestamp_ns();
    auto all_pnl = pnl_calculator_.calculate_all_pnl(now_ns);

    json pnl_obj = json::object();
    for (const auto& [strategy_id, pnl] : all_pnl) {
        pnl_obj[strategy_id] = {
            {"realized_pnl", pnl.get_realized()},
            {"unrealized_pnl", pnl.get_unrealized()},
            {"total_fees", pnl.get_fees()},
            {"total_pnl", pnl.get_total()}
        };
    }

    const std::string message = json{{"type", "pnl_update"}, {"pnl", pnl_obj}}.dump();
    for (auto* ws : all_ws_clients_) {
        send_text(ws, message);
    }
}

} // namespace slick::trader

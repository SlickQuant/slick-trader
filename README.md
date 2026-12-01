# SlickTrader

[![C++23](https://img.shields.io/badge/C%2B%2B-23-blue.svg)](https://en.cppreference.com/w/cpp/23)
[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](https://opensource.org/licenses/MIT)
[![CI](https://github.com/SlickQuant/slick-trader/actions/workflows/ci.yml/badge.svg)](https://github.com/SlickQuant/slick-trader/actions/workflows/ci.yml)
[![Sanitizers](https://github.com/SlickQuant/slick-trader/actions/workflows/sanitizers.yml/badge.svg)](https://github.com/SlickQuant/slick-trader/actions/workflows/sanitizers.yml)
[![GitHub release](https://img.shields.io/github/v/release/SlickQuant/slick-trader)](https://github.com/SlickQuant/slick-trader/releases)

A multi-broker algorithmic trading engine written in modern C++23. SlickTrader connects to
crypto exchanges over WebSocket/REST, routes market data and order events through a lock-free
messaging core, runs trading strategies as hot-loadable plugins, and exposes a real-time web
dashboard for monitoring and manual control.

> **Status**: 0.10.0. The Coinbase and Hyperliquid brokers are built in, and more
> can be built in from their own repositories (see
> [Brokers and out-of-tree brokers](#brokers-and-out-of-tree-brokers)). Order execution needs
> broker credentials (see [Broker configuration](#broker-configuration)). The sample config is
> production (`"environment": "Production"`): Coinbase market data and orders go to the real
> exchange, and Hyperliquid order entry is disabled.

## Features

- **Multi-broker support** — [Coinbase Advanced Trade](https://github.com/SlickQuant/coinbase-advanced-cpp)
  and [Hyperliquid](https://github.com/SlickQuant/hyperliquid-cpp) today, with market data and
  order execution modeled as independent, per-broker connectors so more venues can be added
  behind the same [`IBroker`](include/slick-trader/brokers/ibroker.hpp) interface.
- **Lock-free messaging core** — a single-writer threading model (see
  [Architecture](#architecture)) built on [slick-queue](https://github.com/SlickQuant/slick-queue)
  and a `stream_buffer_multiplexer`, avoiding mutexes on the hot path between broker connectors,
  the strategy manager, and the web server.
- **Hot-loadable strategy plugins** — strategies are compiled as standalone `.dll`/`.so` shared
  libraries and loaded at engine startup by
  [`StrategyLoader`](include/slick-trader/core/strategy_loader.hpp); no engine rebuild needed to
  iterate on strategy logic. See [strategies/README.md](strategies/README.md) for the plugin
  guide, config schema, and a production-style `MarketMaker` reference implementation.
- **Position, PnL & risk management** — FIFO-lot position tracking, realized/unrealized PnL, and
  pre-trade risk validation (position limits, order-value limits, per-second rate limits,
  max-loss halts) all run single-threaded off the strategy manager for lock-free reads/writes.
- **Futures-ready accounting** — a per-instrument contract multiplier, taken from the
  `InstrumentDefinitionEvent` a broker publishes, scales realized/unrealized PnL and order-value
  risk checks (ES moves $50 a point, not $1). Per-contract fees (`FeeType::PER_UNIT`), a `DAY` time
  in force, and zero or negative prices (calendar spreads) are supported; brokers that cannot
  express `DAY` (Coinbase, Hyperliquid) reject it.
- **Market-by-order books and queue position** — for a broker whose feed carries every order,
  a strategy subscribes `SubscriptionType::MBO` and is handed the instrument's order-by-order
  book (`on_order_book_l3`). `queue_position()` reads from it where one of the strategy's own
  orders stands: how many orders and how much quantity trade before it. See
  [strategies/README.md](strategies/README.md#market-by-order-books-and-queue-position).
- **Trading status** — a broker that reports it publishes each instrument's state (pre-open,
  open, halted, closed) as an `InstrumentStatusEvent`, handed to strategies through
  `on_instrument_status`.
- **Positions that survive a restart** — with `position_store` configured, every position, with
  the open lots FIFO accounting still has to close, is kept in a memory-mapped file: recording a
  fill never waits for the disk, and a restart carries on from what was held. See
  [Positions across restarts](#positions-across-restarts).
- **Multi-leg fills** — a broker reports the fill of an order for a multi-leg instrument (a
  futures spread) as the order's own fill followed by one fill per leg (`FillScope`), so the
  order moves at the spread's price while the positions booked are the legs', where they clear.
- **Live web dashboard** — a Preact frontend with no build step (`web/static/`) served over
  uWebSockets, with a REST API. A toolbar opens each tool, like the click-to-trade ladder, in its
  own popup window, and saves the open windows as named workspaces.
- **Manual + automated strategies side by side** — a built-in `ManualStrategy` owns orders placed
  by hand through the dashboard, coexisting with plugin strategies under the same risk/position
  tracking.

## Architecture

```
                           ┌────────────────────────┐
                           │      TradingEngine     │  (owns lifecycle, wiring)
                           └────────────┬───────────┘
                                        │
         ┌──────────────────────────────┼──────────────────────────────┐
         │                              │                              │
         ▼                              ▼                              ▼
┌──────────────────┐           ┌──────────────────┐           ┌──────────────────┐
│  Broker threads  │           │  StrategyManager │           │    WebServer     │
│  (per-broker MD  │──events──▶│  (single-writer: │──events──▶│  (uWebSockets,   │
│  + order conns,  │◀──orders──│  positions, PnL, │◀───ctrl───│  REST + WS push, │
│   own threads)   │           │  risk, dispatch) │           │  manual control) │
└──────────────────┘           └──────────────────┘           └──────────────────┘
```

- Each broker owns a market-data connector and an order connector, each running on its own
  thread, publishing/consuming events through per-producer lock-free queues multiplexed by a
  `slick::stream_buffer_multiplexer`.
- `StrategyManager` is the **sole writer** to `PositionTracker`, `PnLCalculator`, and
  `RiskManager` — by construction there's a single thread mutating shared trading state, so no
  locking is required there. It dispatches market data/order events to every loaded strategy and
  forwards new/modify/cancel order requests to the owning broker's order connector.
  `StrategyBase` (which real strategies inherit from) validates every order against the
  `RiskManager` and checks `BrokerStatusRegistry` for connector health before it's queued.
  Order events are broadcast to all strategies, so `StrategyBase` attributes each one by the
  `<strategy-name>_` prefix `generate_order_id()` stamps on `client_order_id` and ignores the
  rest — without that, one strategy books another's fills into its own position and PnL.
- `WebServer` reads the same tracker/calculator/risk state and streams updates to connected
  browsers over WebSocket, and exposes a REST API for querying and controlling strategies/orders.
- `BrokerStatusRegistry` is a lock-free, always-on status board (market-data/order
  enabled+connected flags per broker) that both the dashboard and `StrategyBase::submit_order`
  consult to avoid orders getting stuck when a broker connector is down. Strategy plugins link
  `slick-trader-core` statically and so would otherwise get their own private copy of it, so
  `StrategyLoader` injects the host's instance into every plugin at load time (alongside the
  logger) — see [strategies/README.md](strategies/README.md).

## Requirements

- **Compiler**: a C++23 compiler - MSVC (Visual Studio 2022) on Windows, GCC 14 on Linux, Apple
  clang (Xcode 16) on macOS. CI builds and tests all three; strategy plugins are `.dll`, `.so` and
  `.dylib` respectively.
- **CMake** ≥ 3.28
- **[vcpkg](https://github.com/microsoft/vcpkg)** — provides `uWebSockets` and `nlohmann_json`
  (both `find_package(... REQUIRED)`, not auto-fetched). Configure with vcpkg's toolchain file.
- `slick-logger`, `slick-orderbook`, `slick-socket`, `coinbase-advanced-cpp` and `hyperliquid-cpp` are used as
  installed packages when found, and fetched with CMake `FetchContent` otherwise. A broker SDK is
  only looked up when its broker is enabled. `slick-net`, `slick-queue`, `slick-stream-buffer` and
  `slick-stream-buffer-multiplexer` come with the SDKs. With no broker built, `slick-net` isn't
  needed but the other three have to be installed. `slick-stacker` is fetched only for the strategy
  plugins (`order_stacker` needs it).
- **GTest** (vcpkg), for the tests only.

## Building

Configure (first time, or after `CMakeLists.txt` changes):

```bash
"C:\Program Files\Microsoft Visual Studio\2022\Professional\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe" \
  -S . -B build \
  -DCMAKE_TOOLCHAIN_FILE=Y:/repo/vcpkg/scripts/buildsystems/vcpkg.cmake
```

Build:

```bash
"C:\Program Files\Microsoft Visual Studio\2022\Professional\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe" \
  --build build --config Debug --target ALL_BUILD -j 16
```

This produces:
- `build/src/Debug/slick-trader.exe` — the main engine executable
- `build/strategies/Debug/*.dll` — strategy plugins (e.g. `market_maker.dll`, `order_stacker.dll`)
- `build/tests/Debug/slick-trader-tests.exe` — the regression test suite

### Tests

```bash
ctest --test-dir build -C Debug --output-on-failure
# or run the binary directly:
build/tests/Debug/slick-trader-tests.exe
```

The suite covers behaviour that only reproduces across a module boundary: that a plugin loaded
through `StrategyLoader` observes the host's `BrokerStatusRegistry`, and that a strategy ignores
order events belonging to other strategies. It also checks that every broker built into the binary
is registered under its config name, that each market data subscription a strategy declares
reaches its broker, futures accounting, the market-by-order book and queue position, multi-leg
fills, and positions across a restart - the position store, and a broker's fill journal replayed
without a fill booked twice. An out-of-tree broker's own tests are compiled in too. Requires GTest
(`find_package(GTest CONFIG)`).

### Build Options

| Option | Default | Effect |
|---|---|---|
| `SLICK_TRADER_BUILD_STRATEGIES` | ON when top-level, OFF as a subproject | Build the example strategy plugins. When OFF, `slick-stacker` is not fetched either — it is needed only by `order_stacker`. The engine is unaffected: plugins are `dlopen`ed at runtime, never linked. |
| `SLICK_TRADER_DISABLE_CXX_MODULE_SCAN` | ON | Skip C++ module dependency scanning for faster MSVC builds |
| `SLICK_TRADER_FAST_FETCHCONTENT` | ON | Skip FetchContent update checks on every configure |
| `SLICK_TRADER_SUPPRESS_VS_REGEN` | ON | Disable `ZERO_CHECK` auto-regeneration for Visual Studio generators |
| `SLICK_TRADER_ENABLE_PYTHON_STRATEGY` | ON | Look for Python3 (development headers) and, when found, define `SLICK_TRADER_PYTHON_SUPPORT`. Reserved for script-based strategies: nothing in this release uses it |
| `SLICK_TRADER_ENABLE_LUA_STRATEGY` | OFF | The same for Lua 5.4 (`SLICK_TRADER_LUA_SUPPORT`) |
| `SLICK_TRADER_BUILD_TESTS` | ON when top-level, OFF as a subproject | Build `slick-trader-tests` and its probe plugin. Requires GTest. |
| `SLICK_TRADER_ENABLE_COINBASE` | ON | Build the Coinbase broker. OFF skips its SDK too |
| `SLICK_TRADER_ENABLE_HYPERLIQUID` | ON | Build the Hyperliquid broker. OFF skips its SDK too |
| `SLICK_TRADER_SANITIZER` | *(empty)* | GCC and Clang: `address,undefined` (ASan with UBSan) or `thread` (TSan). Instruments every target - fetched dependencies and strategy plugins included - in every build type. CI runs both on Linux |
| `SLICK_TRADER_EXTERNAL_BROKERS` | *(empty)* | `;`-separated directories of out-of-tree brokers to build in. Quote the argument when passing several. See below. |

### Brokers and out-of-tree brokers

Each broker is its own OBJECT library under `src/brokers/<name>/`, declared with
`slick_trader_add_broker()` from [cmake/slick_trader_broker.cmake](cmake/slick_trader_broker.cmake),
and registers itself with `BrokerRegistry` under its config `name`:

```cpp
SLICK_TRADER_REGISTER_BROKER("coinbase", CoinbaseBroker);
```

A broker kept in its own repository uses the same two pieces and is built in by pointing the
configure step at its directory; no file in this repository changes:

```cmake
slick_trader_add_broker(mybroker
    SOURCES src/mybroker_broker.cpp ...
    DEPENDS my-sdk
    TESTS   tests/test_mybroker.cpp      # compiled into slick-trader-tests
)
```

```bash
cmake -S . -B build -DSLICK_TRADER_EXTERNAL_BROKERS=/path/to/slick-trader-mybroker
```

Separate several directories with `;` and quote the whole argument. Bash and PowerShell treat a bare
`;` as the end of the command, so CMake gets only the first directory and the shell tries to run the
second one:

```bash
cmake -S . -B build "-DSLICK_TRADER_EXTERNAL_BROKERS=/path/to/broker-a;/path/to/broker-b"
```

A broker can set its own policy for what a stop cancels by overriding `IBroker::begin_stop()`. The
engine calls it on every broker before it stops the strategies, so the broker can filter the cancels
they send as they stop. It does nothing by default. `slick-trader-cme` 0.6.0 and `slick-trader-ice`
0.4.0 use it for `cancel_on_stop_tif`, and need this version or later.

Keep that setting in a `CMakeUserPresets.json`, which `.gitignore` excludes, so a local path never
reaches the repository. Configure prints each directory as it adds it, then the brokers that
directory registered and the version its own `project()` declares, if any. A directory that
registers no broker gets a warning. A `brokers[]` config entry whose `name` has no adapter in the
binary is a fatal startup error that lists the brokers the binary does carry.

`include/slick-trader/brokers/common/` holds the exchange-neutral parts of an exchange broker.
On the market data side there is exact price scaling, a level book, an order-by-order publisher
(subscriptions, per-event levels and orders, snapshots) and a top of book shared with the order
worker for post-only checks. The order side gets a fill journal and a memory-mapped session store
for restarts, event writers, polled socket links and the kill switch loop. In CMake,
`slick_trader_find_codec()` and `slick_trader_require_slick_socket()` find a broker's codec library
and slick-socket.

See [strategies/README.md](strategies/README.md) for how to write and build your own strategy
plugin.

## Running

```bash
build/src/Debug/slick-trader.exe config/config_example.json
```

Each [release](https://github.com/SlickQuant/slick-trader/releases) also attaches a ready-to-run
package for Windows, Linux and macOS: the engine, its strategy plugins under `strategies/`, the
dashboard under `web/static/`, and `config/config_example.json` pointed at those plugins. Run it
from the package directory: `./slick-trader config/config_example.json`.

The example trades on real Coinbase. With `COINBASE_API_KEY` / `COINBASE_API_SECRET` set, orders
from the dashboard or a strategy are live. To try it on a simulator first, see
[Broker configuration](#broker-configuration).

The engine reads a single JSON config path as its only argument. Copy
[`config/config_example.json`](config/config_example.json) to `config/config.json` (gitignored —
only the example is checked in) and adjust it for your environment; on startup it will:

1. Initialize per-broker market data and order connectors as enabled in the config.
2. Scan `strategies.strategy_plugins_folder` for plugins and load each one, matching it to a
   `*.config.json` in `strategies.strategy_configs_folder` by strategy name (see
   [strategies/README.md](strategies/README.md#4-add-a-strategy-config-file)).
3. Start the web dashboard on `web_service.web_server_port` if `web_service.enabled` is true.

Once running, open `http://localhost:<web_server_port>` (default `3000`) for the dashboard.
Shut down gracefully with Ctrl+C (SIGINT/SIGTERM).

### Configuration reference

Top-level keys in `config.json` ([example](config/config_example.json)):

| Key | Purpose |
|---|---|
| `environment` | The venue environment, e.g. `Sim`, `Cert`, `NewRelease` (default `Production`). Venues don't report it, so set it to match the endpoints. Anything but `Production`/`Prod` puts an amber bar naming it across every dashboard window. A value that isn't a string stops startup |
| `sim_control_addr`, `sim_control_port` | slick-sim's address and `cli.port`. Required when `environment` is `Sim`, where startup stops without them, and ignored otherwise. Use an IPv4 address: resolving a host name holds up the dashboard. See [Simulator](#simulator) |
| `log_file_path`, `log_level` | Log output path and verbosity (`trace`/`debug`/`info`/...) |
| `event_queue_size`, `order_request_queue_size`, `md_request_queue_size` | Lock-free queue capacities (entries). `md_request_queue_size` is per broker |
| `brokers[]` | Per-broker `{name, enabled, market_data:{...}, order:{...}}` — see below |
| `strategies` | `enabled`, `strategy_plugins_folder`, `strategy_configs_folder`, plus TOB (top-of-book) queue sizing, and `md_request_stall_timeout_ms` (5000): how long a market data connector can go without reading a request before it is logged, and before `stop()` gives up on it |
| `position_store` | Optional. `path` (default `state/positions.dat`) and `capacity` (positions, default `1024`): keeps positions across restarts — see [below](#positions-across-restarts) |
| `web_service` | `enabled`, `web_server_port`, `web_server_cors`, `web_server_static_path`, `web_server_ladder_release_ms` (how long a ladder's instrument stays subscribed after the last ladder leaves it, default 5000), `web_server_workspaces_file` (saved window layouts, default `state/workspaces.json`), `web_server_allow_popups` (opt-in `{"ip", "port"}`: on Windows, lists `http://<ip>:<port>` in this user's Edge and Chrome `PopupsAllowedForUrls` policy so workspaces open every window at once), `web_server_secure_origin` (opt-in, same shape: lists it in their `OverrideSecurityRestrictionsOnInsecureOrigin` policy, the "Insecure origins treated as secure" flag, needed to place windows on other screens over plain http from any address but localhost), `ladder_config` (default order size, per-instrument overrides), `config_queue_size`/`config_control_size` (event-bus producer the dashboard publishes strategy parameter updates through) |

### Broker configuration

- **Coinbase** — `market_data.websocket_url` (default `wss://advanced-trade-ws.coinbase.com`) and
  `order.rest_url` / `order.websocket_url` for the authenticated order channel. Order submission
  requires `COINBASE_API_KEY` / `COINBASE_API_SECRET` environment variables to be set.
- **Hyperliquid** — `market_data.api_url` / `order.api_url` (default
  `https://api.hyperliquid.xyz`). Order execution needs a wallet private key wired up to the
  order connector (see [`hyperliquid_order_connector.cpp`](src/brokers/hyperliquid/hyperliquid_order_connector.cpp));
  it is disabled (`order.enabled: false`) in both sample configs until that's configured.

To run against [slick-sim](https://github.com/SlickQuant/slick-sim) instead, set Coinbase
`order.rest_url` to `http://localhost:4000` and `order.websocket_url` to `ws://localhost:4001`
(its default ports), and the keys under [Simulator](#simulator) so the dashboard shows it isn't
production.

### Simulator

In the `Sim` environment the engine keeps a link to
[slick-sim](https://github.com/SlickQuant/slick-sim)'s CLI port, given in slick-sim's own top-level
`cli` block:

```json
"environment": "Sim",
"sim_control_addr": "127.0.0.1",
"sim_control_port": 17400
```

The engine asks slick-sim which market-data feeds it has, and only slick-sim 0.10.0 or later
answers. With a live feed the environment becomes `Live Sim`, with only pcap feeds `Historical Sim`,
and with none it stays `Sim`. One exchange's feeds are all live or all pcap, but exchanges can differ,
and then it says `Live Sim`. The dashboard shows slick-sim's version, which the 0.10.0 release
doesn't give. For pcap feeds it polls each one once a second and shows its state and progress, with a
Start replay button that works once every one is `READY`; with no feed it asks nothing more.
slick-sim may start after the engine or restart under it: the link retries every 5 s. With
`web_service` off there is no link.

### Positions across restarts

Without `position_store` positions live in memory: a restart starts every strategy flat, whatever
it holds at the broker. With it —

```json
"position_store": { "path": "state/positions.dat", "capacity": 1024 }
```

— each position (quantity, average price, realized PnL and fees, contract multiplier, and its open
FIFO lots) is written to a slot of a memory-mapped file as its fills are booked, and read back at
startup before any strategy runs. Realized PnL carries over with it, so a strategy's loss limit
keeps counting across the restart.

- **Cost.** Recording a fill is a copy into mapped memory on the thread that books it: no system
  call, no wait for the disk.
- **What survives.** A fill that was booked is in the file even if the process is killed the next
  instant; only the machine going down can lose the last moments. A slot holds two copies of its
  position and switches between them, so a process that dies mid-update leaves the position as
  it was before the fill, never half written. A fill still on its way from a broker's thread to
  the strategy thread when the process dies was not booked, and is not there - unless the broker
  journals its fills (`OrderFillEvent::journal_seq`): it replays its journal at startup, and the
  store keeps how far into each broker's journal the strategies had got, with each position
  recording the fill it was last booked from. A replayed fill the strategies had is
  dropped before it reaches them; one they never had is booked, once. Without a store a replay is
  dropped whole: the positions started flat. A replay comes before the instruments' definitions
  do, so a broker's fill can carry its contract multiplier (`OrderFillEvent::contract_multiplier`),
  which values it - and the instrument from then on - whatever the tracker knew before.
- **Limits.** A slot keeps 32 open lots; a position built from more keeps the oldest 31 as they
  are and the rest as one lot at their average price. A file that is not a position store is
  refused at startup, never overwritten, and startup stops if the store cannot be opened.
- **Starting flat.** Stop the engine and delete the file.

The store holds what the framework booked. It does not know what a broker holds: an order filled
while the engine was down reaches it only if the broker reports that fill after the restart.

## Web Dashboard

The dashboard (`web/static/`) uses Preact and htm, vendored in `web/static/lib`, and needs no
build step. It connects over
WebSocket for live position/PnL/order updates and hits a REST API for everything else. PnL is
pushed when a subscribed instrument's top of book moves - `StrategyManager` publishes it on the
event bus as a `TOB` record - at most four times a second. Key endpoints (see
[`web_server.cpp`](src/web/web_server.cpp)):

- `GET /api/health`, `GET /api/brokers`, `GET /api/strategies`
- `GET /api/positions[/:strategy_id]`, `GET /api/pnl[/:strategy_id]`
- `GET /api/orders`, `POST /api/orders`, `PUT|DELETE /api/orders/:strategy_id/:order_id`, `DELETE /api/orders/cancel-all`
- `GET /api/fills` (the last 1,000)
- `POST /api/strategies/:strategy_id/{control,halt,resume}`
- `GET|PUT /api/strategies/:strategy_id/{risk,config}`
- `GET|PUT /api/ladder-config`
- `GET|PUT|DELETE /api/workspaces`, `PUT /api/workspaces/last`

The dashboard is a toolbar that opens each tool (ladder, order ticket, orders, fills, positions,
P&L, log) in a popup window of its own. It saves the open windows as named workspaces and reopens
them where they were. If the browser runs on a different Windows PC than the engine, run
[scripts/slick-trader-web.bat](scripts/slick-trader-web.bat) on that PC. It lets the dashboard
open popups and act as a secure origin, and adds a Desktop and Start menu app for it whose windows
come to the front together. On the engine's PC, run it with `localhost` for the app. Its
click-to-trade ladder uses `slick-ladder`, an `@slickquant` npm package (see
[package.json](package.json)), and each ladder's ⚙ sets its own order confirmation (on by
default), auto-center, the Work and LTQ columns, empty rows on CME and ICE, and row height. The
Work column shows MANUAL's resting orders and cancels them on a click, and the LTQ column shows
the last trade. The built-in `ManualStrategy` owns manual orders. A ladder lists the instruments
brokers define (CME, ICE, Coinbase and Hyperliquid publish definitions), and MANUAL subscribes an
instrument's book and trades only while a ladder shows it. MANUAL's config narrows the list, for
example in `config/manual.config.json`:

```json
{ "name": "MANUAL", "parameters": { "instruments": ["ZNZ6", "ZB*"] } }
```

Entries are symbols, or prefixes ending in `*`. With no `instruments` parameter ladders list
everything, and with `[]` nothing. A list sent through `PUT /api/strategies/MANUAL/config` replaces the old one and
picks up what brokers have already defined. See [web/static/README.md](web/static/README.md),
[CONTROLS_GUIDE.md](web/static/CONTROLS_GUIDE.md) and [FEATURES.md](web/static/FEATURES.md).

## Project Layout

```
include/slick-trader/   Public headers (.hpp), organized by domain:
  core/                  TradingEngine, StrategyManager, PositionTracker, PositionStore,
                         PnLCalculator, RiskManager, BrokerRegistry, BrokerStatusRegistry,
                         StrategyLoader
  brokers/               IBroker, the connector interfaces, and the built-in brokers' headers
                         (coinbase/, hyperliquid/)
  strategy/              IStrategy, StrategyBase, ManualStrategy, plugin export macro
  events/                Wire event types (trades, quotes, order book, market by order,
                         order lifecycle)
  market_data/           Order book types, queue position
  web/                   WebServer
  utils/                 Fixed-point price/qty types, time helpers, fee structures, MappedFile
src/                     Implementation (.cpp) mirroring include/ - each broker under
                         src/brokers/<name>/ - plus main.cpp
cmake/                   Build helpers: slick_trader_add_broker() and the external-broker hook
strategies/              Strategy plugins, built as shared libraries (see its README)
tests/                   GTest regression suite, plus a probe plugin for cross-module tests
web/static/              Dashboard frontend (HTML/CSS/JS)
config/                  Runtime JSON configs (only config_example.json is checked in)
```

## Strategy Development

Strategies inherit from [`StrategyBase`](include/slick-trader/strategy/strategy_base.hpp), which
provides order submission/cancellation/modification helpers with built-in pre-trade risk checks
and broker-connectivity checks, automatic FIFO position tracking on fills, and order-state
tracking (`get_order`, `get_open_orders`, `close_all_positions`, ...). The full plugin guide —
project setup, `CMakeLists.txt` wiring, config schema, loading, and troubleshooting — lives in
[strategies/README.md](strategies/README.md). [`strategies/market_maker.cpp`](strategies/market_maker.cpp)
is a production-style reference implementation (configurable fair value, inventory skew, trend
detection, book-imbalance adjustment, post-only quoting via a per-side state machine).
[`strategies/order_stacker.cpp`](strategies/order_stacker.cpp) is the reference for integrating a
third-party order-management library: it maintains a two-sided ladder of resting orders offset a
configurable number of ticks from the top of book, driving `slick-stacker` through an executor
adapter over `StrategyBase`.

## Dependencies

| Library | Role |
|---|---|
| [slick-logger](https://github.com/SlickQuant/slick-logger) | Logging |
| [slick-orderbook](https://github.com/SlickQuant/slick-orderbook) | L2 order book maintenance |
| [slick-stacker](https://github.com/SlickQuant/slick-stacker) | Header-only resting-order ladder engine (used by the `order_stacker` strategy plugin) |
| [slick-net](https://github.com/SlickQuant/slick-net) | Networking (fetched transitively by the broker SDKs) |
| [slick-socket](https://github.com/SlickQuant/slick-socket) | The TCP link to slick-sim |
| [slick-queue](https://github.com/SlickQuant/slick-queue) / `stream_buffer_multiplexer` | Lock-free single-producer event queues, multiplexed for broadcast to strategies/web |
| [coinbase-advanced-cpp](https://github.com/SlickQuant/coinbase-advanced-cpp) | Coinbase Advanced Trade API client |
| [hyperliquid-cpp](https://github.com/SlickQuant/hyperliquid-cpp) | Hyperliquid API client |
| [uWebSockets](https://github.com/uNetworking/uWebSockets) (via vcpkg) | REST + WebSocket server |
| [nlohmann/json](https://github.com/nlohmann/json) (via vcpkg) | JSON parsing/serialization |

## Conventions

- Headers use the `.hpp` extension throughout.
- New non-trivial state is single-writer/lock-free by design rather than mutex-protected — see
  [Architecture](#architecture).
- Bug fixes should come with a regression test.

## License

MIT — see [LICENSE](LICENSE).

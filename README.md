# SlickTrader

[![C++23](https://img.shields.io/badge/C%2B%2B-23-blue.svg)](https://en.cppreference.com/w/cpp/23)
[![License: MIT](https://img.shields.io/badge/License-MIT-yellow.svg)](https://opensource.org/licenses/MIT)
[![CI](https://github.com/SlickQuant/slick-trader/actions/workflows/ci.yml/badge.svg)](https://github.com/SlickQuant/slick-trader/actions/workflows/ci.yml)
[![Sanitizers](https://github.com/SlickQuant/slick-trader/actions/workflows/sanitizers.yml/badge.svg)](https://github.com/SlickQuant/slick-trader/actions/workflows/sanitizers.yml)
[![GitHub release](https://img.shields.io/github/v/release/SlickQuant/slick-trader)](https://github.com/SlickQuant/slick-trader/releases)

A multi-broker algorithmic trading engine written in modern C++23. SlickTrader connects to
exchanges over WebSocket/REST, routes market data and order events through a lock-free
messaging core, runs trading strategies as plugins, and serves a real-time web dashboard for
monitoring and manual trading.

> **Status**: 0.11.0. The Coinbase and Hyperliquid brokers are built in, and more can be built in
> from their own repositories. Order execution needs broker credentials. The sample config is
> production (`"environment": "Production"`): Coinbase market data and orders go to the real
> exchange. See [Known gaps](https://slickquant.github.io/slick-trader/known-gaps/) before you
> rely on any of this.

## Features

- Multi-broker: Coinbase Advanced Trade and Hyperliquid today. Market data and order
  execution are separate per-broker connectors behind the
  [`IBroker`](include/slick-trader/brokers/ibroker.hpp) interface.
- Lock-free messaging core: connectors, the strategy manager and the web server exchange
  events through [slick-queue](https://github.com/SlickQuant/slick-queue) and a
  `stream_buffer_multiplexer`.
- Strategy plugins: strategies are shared libraries (`.dll`, `.so`, `.dylib`) loaded when
  the engine starts, so no engine rebuild is needed to change strategy logic. Parameters can be
  changed live from the dashboard. Replacing a plugin binary needs a restart.
- Python strategies: a `.py` file runs on its own thread when a strategy config names it, under the
  same risk limits and halts. See [Python strategies](https://slickquant.github.io/slick-trader/python-strategy-guide/).
- Positions, PnL and risk: FIFO lots, realized and unrealized PnL, futures multipliers and
  pre-trade limits (position, order value, order rate, max loss). Positions can survive a restart.
- **Market-by-order books and queue position** for brokers whose feed carries every order.
- Live web dashboard: a Preact frontend with no build step, served over uWebSockets with a
  REST API. A click-to-trade ladder and other tools open in popup windows that save as named
  workspaces.
- Manual and automated trading side by side: a built-in `ManualStrategy` owns orders placed
  from the dashboard, under the same risk and position tracking as plugin strategies.

## Quick start

Requirements: a C++23 compiler (MSVC 2022, GCC 14 or Apple clang from Xcode 16), CMake 3.28 or
newer, and [vcpkg](https://github.com/microsoft/vcpkg) for `uWebSockets`, `nlohmann_json` and
GTest. Everything else is found as an installed package or fetched. See
[Building](https://slickquant.github.io/slick-trader/building/) for options and details.

```bash
cmake -S . -B build -DCMAKE_TOOLCHAIN_FILE=<vcpkg-root>/scripts/buildsystems/vcpkg.cmake
cmake --build build --config Debug --parallel
ctest --test-dir build -C Debug --output-on-failure
```

Copy [`config/config_example.json`](config/config_example.json) to `config/config.json`
(gitignored) and edit it, then run the engine with the config path as its only argument:

```bash
build/src/Debug/slick-trader config/config.json
```

Open `http://localhost:<web_server_port>` for the dashboard and stop the engine with Ctrl+C.
Each [release](https://github.com/SlickQuant/slick-trader/releases) also ships a ready-to-run
package for Windows, Linux and macOS.

The example trades on real Coinbase. To try it against a simulator first, see
[Simulator](https://slickquant.github.io/slick-trader/simulator/) and
[slick-sim](https://github.com/SlickQuant/slick-sim).

## Documentation

Full documentation is published at **<https://slickquant.github.io/slick-trader/>**:

- Internals: [architecture and threading](https://slickquant.github.io/slick-trader/architecture/), [order lifecycle](https://slickquant.github.io/slick-trader/order-lifecycle/), [market data](https://slickquant.github.io/slick-trader/market-data/), [positions, PnL and risk](https://slickquant.github.io/slick-trader/positions-pnl-risk/)
- Strategies: [writing a strategy](https://slickquant.github.io/slick-trader/strategy-guide/), [Python strategies](https://slickquant.github.io/slick-trader/python-strategy-guide/), [strategy reference](https://slickquant.github.io/slick-trader/strategies-reference/)
- Brokers: [brokers](https://slickquant.github.io/slick-trader/brokers/), [adding a broker](https://slickquant.github.io/slick-trader/extending/)
- Integration: [configuration reference](https://slickquant.github.io/slick-trader/configuration/), [REST API](https://slickquant.github.io/slick-trader/web-api/), [WebSocket](https://slickquant.github.io/slick-trader/web-websocket/), [web dashboard](https://slickquant.github.io/slick-trader/web-dashboard/), [simulator](https://slickquant.github.io/slick-trader/simulator/)
- Build and test: [building](https://slickquant.github.io/slick-trader/building/), [testing](https://slickquant.github.io/slick-trader/testing/)
- [Known gaps](https://slickquant.github.io/slick-trader/known-gaps/): stubs, half-wired paths and sharp edges. Read it before you debug anything surprising
- [API reference](https://slickquant.github.io/slick-trader/api/): Doxygen

The sources live in [`docs/`](docs/) and render on GitHub too.

### Building the documentation locally

```bash
# narrative docs, live preview on http://127.0.0.1:8000
pip install -r requirements-docs.txt
mkdocs serve

# API reference (needs doxygen and graphviz on PATH), output in doxygen-out/html
cmake -S . -B build
cmake --build build --target docs
```

The `docs` target only appears when `find_package(Doxygen)` succeeds. A normal build is
unaffected without Doxygen.

## Project layout

```text
include/slick-trader/   Public headers (.hpp): core, brokers, strategy, events, market_data, web, utils
src/                    Implementation, each broker under src/brokers/<name>/, plus main.cpp
cmake/                  Build helpers such as slick_trader_add_broker()
strategies/             Strategy plugins built as shared libraries, with example configs
tests/                  GoogleTest suite and fixtures
web/static/             Dashboard frontend (HTML, CSS, JS)
config/                 Runtime configs (only config_example.json is checked in)
docs/                   MkDocs sources for the documentation site
```

## Conventions

- Headers use the `.hpp` extension.
- Shared state is single-writer and lock-free by design where it can be. See
  [Architecture](https://slickquant.github.io/slick-trader/architecture/) for where it is not.
- Bug fixes come with a regression test.

## License

MIT, see [LICENSE](LICENSE).

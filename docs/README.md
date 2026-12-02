# Slick Trader

`slick-trader` is a multi-broker trading engine written in C++23. Broker connectors publish market data
and order events onto lock-free queues. A single strategy-manager thread consumes them, runs your
strategies and owns positions, PnL and risk. A web server on its own thread serves a live dashboard and a REST
and WebSocket API.

Strategies are shared libraries. The engine loads them once at startup, and their parameters can then
change live through the API without a restart. Any SlickQuant broker can be built in from its own
repository.

What it does today:

- Brokers: Coinbase Advanced Trade and Hyperliquid are built in. Each broker is a market data
  connector and an order connector with its own threads. Out-of-tree brokers plug in through the same
  interface.
- Strategies: plugins inherit `StrategyBase`, which checks every order against the risk manager and the
  brokers' connection status. `market_maker` and `order_stacker` ship as examples. A built-in `MANUAL`
  strategy owns the orders you place by hand.
- Positions, PnL and risk: FIFO lots, realized and unrealized PnL with contract multipliers, and pre-trade
  limits for position size, order value, order rate and loss. Positions can persist across restarts.
- Dashboard: a click-to-trade ladder and other tools, each in its own window, saved as workspaces.
- Simulator link: in the `Sim` environment the engine talks to
  [slick-sim](https://github.com/SlickQuant/slick-sim) to show its feeds and start pcap replay.

## Understanding the system

Read in this order if you are new to the codebase.

| Page | What it covers |
| --- | --- |
| [Architecture](architecture.md) | The threads, the queues that connect them, startup and shutdown order, and the component map |
| [Order lifecycle](order-lifecycle.md) | One order traced from a strategy or the dashboard through risk checks and a connector to its fills |
| [Market data](market-data.md) | Subscriptions, per-broker request queues, the event types connectors publish and how books are built |
| [Positions, PnL and risk](positions-pnl-risk.md) | FIFO position tracking, PnL arithmetic, risk limits and halts, and the position store |

## Writing strategies and adding brokers

| Page | What it covers |
| --- | --- |
| [Writing a strategy](strategy-guide.md) | The plugin ABI, `StrategyBase` hooks, building and loading a plugin, and testing it |
| [Strategy reference](strategies-reference.md) | The example strategies, their parameters and risk limits |
| [Brokers](brokers.md) | The two built-in brokers: what each connector supports and how it behaves |
| [Adding a broker](extending.md) | The `IBroker` interface, registration, build wiring and shared building blocks for a new venue |

## Integrating and operating

| Page | What it covers |
| --- | --- |
| [Configuration](configuration.md) | Every configuration key the code reads, with defaults and source references |
| [REST API](web-api.md) | The HTTP routes for positions, PnL, orders, strategies, risk and workspaces |
| [WebSocket](web-websocket.md) | The live feed the dashboard uses: channels, message shapes and subscriptions |
| [Web dashboard](web-dashboard.md) | The browser tools, ladder controls, workspaces and Windows popup setup |
| [Simulator](simulator.md) | Running against slick-sim: the `Sim` environment, the control link and pcap replay |
| [Building](building.md) | Toolchain, dependencies, build options, sanitizers, CI and releases |
| [Testing](testing.md) | The GoogleTest suite, its fixtures and a map of what each file covers |

## Before you rely on any of this

`slick-trader` is under active development. Some code paths are stubs or behave differently from what
you would expect, and one broker's order entry cannot connect yet. Check [Known gaps](known-gaps.md) before
you run it against real money or while investigating unexpected behaviour.

## Elsewhere

- [API reference](https://slickquant.github.io/slick-trader/api/): Doxygen-generated C++ reference for `include/` and `src/`.
- [Repository README](https://github.com/SlickQuant/slick-trader/blob/master/README.md): overview, quick start and project layout.
- [Changelog](https://github.com/SlickQuant/slick-trader/blob/master/CHANGELOG.md): what changed in each release.

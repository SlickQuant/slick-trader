# v0.13.0 - 12-11-2026

## Added

- Strategies in Python. A `.py` file in the plugins folder runs as a strategy when an enabled strategy
  config names it in `script` (optionally pinned by `sha256`). It runs on its own Python thread in the
  new `slick_trader_python` module, and the engine treats it like any strategy: risk limits, order
  ownership, positions, REST control and halts all apply. Market data and orders cross lock-free queues,
  so a slow script loses quotes (they conflate) and never stalls the engine. An exception or a callback
  over `callback_budget_ms` halts that strategy and cancels its orders. See `docs/python-strategy-guide.md`
  and the examples `strategies/python/quoter.py` and `market_maker.py`.

## Changed

- `SLICK_TRADER_ENABLE_PYTHON_STRATEGY` now builds that module, with pybind11, when Python 3.10+ is found.
  It no longer defines `SLICK_TRADER_PYTHON_SUPPORT`.

# v0.12.0 - 12-07-2026

## Added

- Backtest mode. With `"sim_backtest": true` in a Sim config, the engine sends slick-sim's `replay 0`
  by itself once every pcap feed is ready in Historical Sim, so the replay runs unpaced with no click.
  It does nothing in Live Sim. A replay start can now carry a speed, in the request's `arg`.

# v0.11.0 - 12-02-2026

## Added

- With pcap feeds the engine sends slick-sim's new CLI `watch` once, and slick-sim sends the feeds'
  status as it changes, so the engine stops asking every second while captures load. A slick-sim
  without the command (0.10.1 and before) still gets polled. When slick-sim closes a watched link for
  its silence, the engine makes it again and the dashboard shows no drop.

- A documentation site, built with MkDocs Material and Doxygen like slick-sim's, from `docs/`, including
  a Known gaps page listing the stubs and sharp edges found by reading the code. The `docs` CMake target
  builds the API reference, and a Documentation workflow publishes the site.

## Changed

- The README is now an overview and quick start. Its long sections, `strategies/README.md` and the
  guides in `web/static/` moved into `docs/`, corrected against the code (for instance, plugins are
  loaded once at startup and only their parameters change live).

# v0.10.0 - 12-01-2026

## Added

- The Simulator panel shows slick-sim's version, and `/api/sim` has it as `version`; slick-sim 0.10.0
  doesn't give one.

## Changed

- When slick-sim has no pcap feed, the engine no longer asks it for its feeds every second. slick-sim
  closes the idle link each `cli.idle_timeout`, and the engine makes it again without the dashboard
  showing a drop.

# v0.9.0 - 11-30-2026

## Added

- In the `Sim` environment the engine keeps a link to slick-sim's CLI port, at the config's
  `sim_control_addr` and `sim_control_port`. When slick-sim (newer than 0.9.0) has a live feed, the
  environment becomes `Live Sim` in `/api/health` and every dashboard window. With only pcap feeds it
  becomes `Historical Sim`. A Simulator panel in the main window names the live feeds and shows each
  pcap feed's state and progress, and its Start replay button turns on once every feed is ready.
  `GET /api/sim` and `POST /api/sim/replay` do the same over REST.
- A ladder's ⚙ can hide its Work and LTQ columns, under Show columns.

## Changed

- **Breaking**: `"environment": "Sim"` needs `sim_control_addr` and `sim_control_port`. Without them
  startup stops with an error.
- slick-socket (1.4.0 or later) is now a dependency of the engine, where only some out-of-tree brokers
  needed it.
- The ladder's TIF stays as you pick it from one order to the next. It used to go back to the
  venue's default after each order. Hiding the qty, price and TIF boxes still puts it back, and a
  switch to a crypto instrument turns DAY into GTC, since those brokers reject DAY.
- The Empty price rows setting shows only on a CME or ICE ladder, as Show or Hide. Other venues
  have no fixed grid of levels and never show empty rows now.
- A ladder's instrument box shrinks in a narrow window, so ⚙ and ▾ stay on its row.

## Fixed

- A reject reason that isn't UTF-8, as one cut inside a character isn't, stopped the web server.
- On Windows, a right click on a ladder's Work cell opened the browser's menu over the orders
  list. The menu comes after the click, and by then the list is under the mouse.

# v0.8.0 - 11-27-2026

## Added

- `IBroker::begin_stop()`, which does nothing by default. The engine calls it on every broker before
  it stops the strategies, so a broker can apply its own policy to the cancels they send as they
  stop. `slick-trader-cme` 0.6.0 and `slick-trader-ice` 0.4.0 override it, and need this version or
  later.

## Fixed

- `cancel_all_orders()` skipped an order with a modify in flight, since `is_open()` leaves
  `PENDING_MODIFY` out, so such a quote or ladder order stayed working when its strategy stopped. It
  now cancels it. Orders still waiting for their first ack have no broker order id and are skipped,
  as before.
- MarketMaker cancelled each quote with a modify in flight twice when it stopped: its stop hook
  cancelled each slot, and `cancel_all_orders()` then did too. It now calls `cancel_all_orders()`
  alone.

# v0.7.0 - 11-24-2026

## Added

- A ladder asks before a click sends an order. The dialog shows side, qty, instrument, price, type
  and TIF, and sends on Buy/Sell or Enter. Confirms in its first 500 ms are ignored, so a
  double-click can't send. "Confirm orders" in the ladder's ⚙ turns it off for that ladder, saved
  like its other settings. It's on for a new ladder and for one saved before it existed.
- A dashboard window brought to the front brings the rest of its dashboard along, right under it.
  The app `slick-trader-web.bat` adds now opens through `slick-trader-app.exe`, which the script
  builds into `%LOCALAPPDATA%\SlickTrader`. It watches the front window from outside the browser,
  so a click, the title bar, the taskbar and Alt+Tab all work. Run the script again to get it.
  Each launch opens at `/app/<token>/`, which the engine sends on to the dashboard. Edge and Chrome
  name an app's windows after that path, so two dashboards, on one host or two of its ports, keep
  apart. Opened any other way, the dashboard does it itself on the first click or key in the
  window: a page may raise windows only then.
- A ladder's Work column shows MANUAL's resting orders on each row as total qty and count, green
  for buys and red for sells. A left click on a Work cell cancels that row's orders at once, and a
  right click lists them so you can cancel one or all. The LTQ column shows the last trade's qty,
  colored by who crossed the spread.
- The engine streams trades to the ladders watching an instrument as `trade` messages, and sends
  the last one after each book snapshot. MANUAL now subscribes a ladder's trades along with its
  book, and skips any feed a strategy already streams. Acks now carry `strategy_id`,
  `client_order_id` and `remaining_qty`, which the ladder needs to cancel an order.

## Changed

- slick-ladder 0.6.0, up from 0.5.0, for the Work and LTQ columns and a header row. The gold
  outline on levels with our orders is gone, since Work shows them. The Volume bars setting is gone
  too, because 0.6.0 draws bars only in MBO mode and the ladder runs in Price Level mode. A ladder
  window now opens 420 px wide to fit the two new columns.

## Fixed

- Coinbase acked a new order up to three times (the REST response, then the user channel's
  pending and open updates) and reported a cancel up to three times. The channel's acks also
  had qty 0, since it gives no base size, and that set a strategy's own record of the order to 0.
  Each ack and cancel now goes out once per change of status, price, stop or qty, with the
  order's qty.
- A cancel asked for from the dashboard went to every window at once as `CANCELLED @` and dropped
  the order, so the broker's own cancel came after it as `CANCELLED 0@0`. An order now stays
  listed until its broker says it's cancelled, after Cancel all too. The Log shows each change
  once, and an ack's status is the broker's (`PENDING_NEW` until the order opens), not always
  `ACKNOWLEDGED`. An ack without a client order ID, as Coinbase's open can be, finds its order by
  order ID.
- Closing the main window left its tool windows open when the main window was on the browser's
  error page, as after a reload while the engine was down: that page runs nothing to tell them.
  Tool windows now also check each second whether the main window is still open.
- Coinbase trades went out with no aggressor side, and `is_buyer_maker` was backwards. Coinbase's
  `market_trades` side is the maker's, so the engine now reports the other side as the aggressor
  and sets `is_buyer_maker` when the maker was a buyer.

# v0.6.0 - 11-18-2026

## Added

- A top-level `environment` in the config (`Sim`, `Cert`, `NewRelease`, ..., default `Production`),
  since venues don't report which one a session is on. Off production every dashboard window,
  tool windows included, shows an amber bar naming it and puts it in the title. The engine logs it
  at start and `/api/health` returns it.
- A ⚙ right of a ladder's instrument dropdown opens its settings: auto-center, volume bars, empty
  price rows (on CME and ICE, always or never) and row height. They apply to that ladder only,
  last through a reload and are saved with it in a workspace. A new ladder starts on the defaults,
  with auto-center off, since it moves rows under the mouse.

## Changed

- slick-ladder 0.5.0, up from 0.1.8. It redraws only the rows that change, and Space or a
  middle-click on a ladder centers it. With empty rows hidden, a row cut off at the bottom shows
  its level instead of staying blank. Only a left click on a level trades: 0.5.0 passes middle
  and right clicks to the ladder's handler too.
- CMake shows a codec's version (cme-cpp, ice-cpp) when it comes from a source tree or its
  repository, not only from an installed package.
- The sample config is production (`"environment": "Production"`). Coinbase orders go to the
  real exchange, as its market data already did, so they're live once credentials are set. It
  used to send them to slick-sim but listen for their updates on real Coinbase. The README says
  how to point it at slick-sim.

# v0.5.0 - 11-16-2026

## Added

- Workspaces. The toolbar's Workspaces menu saves the open tool windows under a name, with each
  one's position and size and a ladder's instrument, and opening a saved one replaces what's open.
  `Default` always exists. When the main window starts with no tool window up, it opens the last
  used one. Unless popups are allowed for the site, the browser opens one window per click, so a
  dialog opens the rest one click at a time. Each window opens inside one screen, and one saved on
  a screen that's gone opens on the main window's. The engine keeps workspaces, with names
  trimmed, in `web_server_workspaces_file` (default `state/workspaces.json`) behind
  `GET|PUT|DELETE /api/workspaces` and `PUT /api/workspaces/last`.
- Closing the main window closes the tool windows it opened. Reloading it keeps them.
- `web_server_allow_popups` (`{"ip", "port"}`, opt-in, Windows): the engine lists that origin in
  this user's Edge and Chrome `PopupsAllowedForUrls` policy as it starts, so a workspace opens all
  its windows at once. `web_server_secure_origin`, same shape, does the same for
  `OverrideSecurityRestrictionsOnInsecureOrigin` (the "Insecure origins treated as secure" flag),
  so windows go on other screens when the dashboard is opened by IP over http.
- `scripts/slick-trader-web.bat` sets both policies for a browser on another Windows PC when run
  there, and adds a Desktop and Start menu shortcut that opens the dashboard as an app. `remove`
  undoes it.

## Changed

- The Order window is now the Ticket, and the main window's Brokers panel is now Venues.
- An order from a ladder or the Ticket starts at the instrument's `default_qty` in `ladder_config`,
  else the smallest order its broker takes, else the config's `default_qty`. A qty typed in a
  ladder becomes that instrument's default. The `instruments` WebSocket list carries each
  instrument's min qty: `[<broker id>, <tick>, <min qty>]`.
- The time in force starts at DAY on CME and ICE and GTC elsewhere, in ladders and in the Ticket,
  which now lists DAY. A ladder's market order left on GTC or DAY goes IOC. A ladder used to start
  on IOC and send a limit left there as GTC.
- A ladder's qty, price and TIF boxes sit behind a toggle, hidden at first, and the ladder
  remembers the choice. Hiding them clears a typed price.
- `StrategyBase::submit_order` drops `post_only` for CME and ICE orders. Neither has a post-only
  instruction, so their order entry would only check the order against its own view of the book
  and reject it.
- The strategy table shows no buttons for MANUAL, which always runs.

## Fixed

- Two dashboards open on one host, in two tabs or main windows, shared one message bus: each
  main window's log took the other's tool messages, a Ticket prefill reached both Tickets, and
  Clear in one Log window cleared both logs. A main window and the tool windows it opened now
  form a dashboard of their own, and a workspace saves and replaces only that dashboard's windows.
- A resized ladder clipped its ask column.
- On CME and ICE, a ladder click on a price with nothing on it went out as a market order. It now
  trades at that row's price. A book that starts one-sided now centers on the side it has instead
  of around 100.

# v0.4.0 - 11-10-2026

## Changed

- The main dashboard window is a toolbar plus broker status, P&L totals and strategy control.
  Ladder, Order, Orders, Fills, Positions, P&L and Log each open in their own popup window, and
  each Ladder click opens another ladder. The frontend uses Preact and htm, vendored in
  `web/static/lib` with Chart.js, and needs no build step.
- MANUAL subscribes nothing at startup. Its `instruments` parameter now only narrows what ladders
  list, and with no parameter ladders list every instrument brokers define. When a ladder shows an
  instrument, the web server has MANUAL subscribe it. MANUAL unsubscribes it
  `web_server_ladder_release_ms` (5000) after the last ladder on it closes or switches away. If a
  strategy already streams the instrument's book (LEVEL2 or ORDER_BOOK), the ladder uses that
  stream and MANUAL subscribes nothing.
  `ManualStrategy::adopt()`, `for_each_adopted()` and `adopted_count()` are now `add_listing()`,
  `for_each_listed()` and `listed_count()`. `EventType::LADDER_SUBSCRIPTION` is new and last.
- The WebSocket sends the instrument list only to a client that subscribes to the `instruments`
  channel. Its format is now `{"instruments":{<name>:[<broker id>,<tick>]}}`.
- Coinbase and Hyperliquid publish instrument definitions when they start, so ladders list their
  products with real ticks. Coinbase reads products from `market_data.rest_url` (default
  `https://api.coinbase.com`). `MdEventWriter::definition()` now calls the new free function
  `publish_definition()`, which connectors without an `MdEventWriter` use too.
- `GET /api/fills` returns the last 1,000 fills. Fill messages carry `seq`, `strategy_id`,
  `client_order_id`, `fill_id`, `fee` and `timestamp_ns`. When the order isn't tracked, they take
  the instrument and side from the fill itself.
- The order ticket drops its strategy field. The server always booked dashboard orders to MANUAL.
- A dashboard window keeps reconnecting while the engine is down. It used to give up after ten
  tries.
- The main window shows the engine's version, which `GET /api/health` now returns and the startup
  banner prints.

# v0.3.0 - 11-09-2026

## Changed

- `ManualStrategy` adopts the instruments its config lists as brokers define them and subscribes
  their level 2 books, so the ladder works with no plugin loaded. The list is the `instruments`
  parameter of a `<name>.config.json` that names `MANUAL`: symbols, or prefixes ending in `*`
  (`"*"` for all). A list sent at runtime replaces it. The strategy manager keeps no book of these,
  so strategies get no book or quote for them, and a position in one is marked at its fills.
- `IStrategy::on_order_book()` takes the book's instrument. Every strategy is still handed the books
  any strategy subscribed, so a plugin should check the name. `IStrategy::initialize()` drops
  `md_request_queue`. `StrategyBase::submit_order()` takes an optional `refusal` string that gets
  the reason when it refuses an order.
- Plugins name the `STRATEGY_API_VERSION` they were built against (`SLICK_TRADER_EXPORT_STRATEGY`).
  The loader refuses any other version, including every plugin built before this change, so
  rebuild them.
- The strategy manager keeps no L2 book of an instrument no strategy subscribed. Past 65,536 book
  ids it refuses one rather than let two share a book.
- Each broker has its own market data request queue (`MdRequestQueues`), in shared memory
  `<md_request_queue_shm_name>_<BROKER>` if named, and its factory gets that one. A configured
  broker whose name matches no `BrokerId` fails startup.
- A market data connector reports how far it read its queue with
  `BrokerStatusRegistry::set_md_request_cursor()`, as `process_md_request()` does for it. Its
  requests wait until it does. `process_md_request()` now logs a request it cannot read before
  dropping it.
- The ladder's instruments, each with its broker, come over the WebSocket: all of them as
  `instruments` on connect, then MANUAL's new ones as `instruments_added`, at most every 250 ms.
  `/api/strategies` lists no instruments and gives MANUAL's type as `builtin`.
- The web server reads the event bus for up to 1 ms a pass, not 100 events, and writes level 2
  messages with no JSON tree.
- Building needs slick-logger 2.4.0 and hyperliquid-cpp 0.4.2 or later.

## Fixed

- The Submit Order dialog listed Coinbase, Alpaca and Simulated whatever was built, and "Simulated"
  sent to Hyperliquid. It now lists the brokers the engine registered. A ladder click sent every
  order to Coinbase. It now goes to the instrument's broker, or to the `default_broker_id` of its
  `per_instrument` entry. A `default_broker_id` at the top of `ladder_config` is ignored.
- API errors went out as 200 OK, and no status line had a reason phrase. An order for a broker the
  engine lacks, or one taking no orders now, is refused with the reason, and an order that risk
  limits turn down gets a 422.
- Browsers kept the dashboard's scripts for an hour, so a reload after a restart could run old ones.
- An API request body that arrived in more than one piece was parsed from its last piece alone, so
  a long one, such as a MANUAL list, was refused as invalid JSON or applied cut short.
- A plugin whose config file had no `parameters` was never initialized, and its first order
  crashed the engine.
- A dashboard that subscribed after a book's snapshot got only later changes. The web server keeps
  every streamed book and sends it whole on subscribe, empty while its broker's market data is
  down. A client watches at most 1,024 books.
- A dashboard too far behind lost the messages uWS dropped. uWS now buffers up to 16 MB per client.
  Past that the server closes the connection, and the dashboard reconnects to a fresh list and book.
- A subscription request bigger than the market data request queue threw, and a burst bigger than
  the queue overwrote requests their connector had not read. Requests are now split and held until
  their connector has room. A connector that reads nothing holds up only its own requests. It is
  logged after `md_request_stall_timeout_ms` (5000), and only `stop()` gives up on it.
- The dashboard built a hidden ladder for every instrument and streamed every book. It now builds
  only the selected instrument's ladder and streams that one book.
- A reconnected dashboard kept ladders for instruments the server no longer lists.
- The strategy manager's worker never yielded its core once it had handled an event.
- In `NLEVEL_WMID` mode, the market maker took its fair value from whichever book ticked last, for
  any instrument. It now uses only its own instrument's book.

# v0.2.0 - 11-02-2026

## Added

- **Broker building blocks** under `brokers/common`, for brokers kept out of tree: exact price
  scaling, a level book, a top of book shared with the order worker, post-only policy, rate limit
  and fees, a fill journal and a memory-mapped session store, an order-by-order book publisher,
  market data and order event writers, polled socket links and the kill switch loop. CMake gains
  `slick_trader_find_codec()` and `slick_trader_require_slick_socket()`.
- `BrokerId::ICE` (6).

## Fixed

- A connector routed a modify or cancel to whichever of its sessions knew the client order id,
  whatever broker the request was for. `dispatch_order_request()` checks the broker first.

# v0.1.0 - 10-17-2026

First release.

## Added

### Engine

- **Lock-free messaging core.** Broker connectors, the strategy manager and the web server exchange
  events and requests through slick-queue rings multiplexed by a `stream_buffer_multiplexer`, with
  no mutex on the path between them.
- **Single-writer trading state.** `StrategyManager` is the only thread that writes
  `PositionTracker`, `PnLCalculator` and `RiskManager`. It dispatches market data and order events
  to every strategy and forwards each order request to its broker's order connector alone.
- `TradingEngine` reads one JSON config and owns the lifecycle of the brokers, the strategies and
  the web server. It shuts down on SIGINT/SIGTERM.

### Brokers

- **Coinbase Advanced Trade** (market data and order entry) and **Hyperliquid** (market data;
  order entry needs a wallet key wired in). Each broker is a market data connector and an order
  connector, each on its own thread, behind `IBroker`. Setting `SLICK_TRADER_ENABLE_COINBASE` or
  `SLICK_TRADER_ENABLE_HYPERLIQUID` to OFF leaves that broker and its SDK out of the build.
- **Brokers register themselves by name.** `SLICK_TRADER_REGISTER_BROKER("name", Type)` puts a
  broker in `BrokerRegistry`, and a `brokers[]` config entry names the one it wants. An entry naming
  no broker in the binary stops startup with the list of those it carries. A broker whose
  constructor throws is reported, not left to terminate the process.
- **Out-of-tree brokers.** `-DSLICK_TRADER_EXTERNAL_BROKERS=<dir>[;<dir>...]` builds brokers kept in
  their own repositories into the binary. Each calls `slick_trader_add_broker()` as an in-tree
  broker does, and its `TESTS` are compiled into `slick-trader-tests`. Configure prints each
  directory as it is added, then the brokers it registered and the version its own `project()`
  declares. A directory that registers none gets a warning.
- `BrokerStatusRegistry`: each broker's market data and order connectors' enabled and connected
  state, lock-free. `StrategyBase::submit_order` checks it before queueing an order, and the
  dashboard shows it.

### Strategies

- **Strategy plugins.** A strategy is a shared library (`.dll`/`.so`) that `StrategyLoader` loads at
  startup and matches to a `*.config.json` by name. The host injects its logger and
  `BrokerStatusRegistry` into every plugin.
- `StrategyBase`: order submission, modification and cancellation with pre-trade risk and broker
  connectivity checks; order-state tracking (`get_order`, `get_open_orders`,
  `close_all_positions`); and FIFO position tracking on fills. Order events are broadcast to
  every strategy, and each takes its own by the `<strategy-name>_` prefix on `client_order_id`.
  An order a broker restates after a reconnect or a restart is taken up by that prefix, and so is
  a fill for an order the strategy no longer tracks.
- Strategy parameters can be changed at runtime from the dashboard, through the event bus.
- Reference plugins: **MarketMaker** (fair value, inventory skew, trend detection, book-imbalance
  adjustment, post-only quoting) and **OrderStacker** (a two-sided ladder of resting orders, driven
  by slick-stacker).
- `ManualStrategy` owns the orders placed by hand from the dashboard.

### Market data

- Trades, quotes, level 2 updates and order books, as subscribed per instrument.
- **Market-by-order books and queue position.** A strategy subscribed `SubscriptionType::MBO` is
  handed the instrument's order-by-order book (`on_order_book_l3`), and `queue_position()` says how
  many orders, and how much quantity, stand ahead of one of its own orders.
- `InstrumentDefinitionEvent`: each instrument's tick size and contract multiplier, as its broker
  defines it.
- `InstrumentStatusEvent`: an instrument's trading state - pre-open, open, halted, closed - handed to
  strategies through `on_instrument_status`.

### Positions, PnL and risk

- FIFO-lot positions with realized and unrealized PnL, and fees from the fill or from the broker's
  fallback `FeeStructure` (`FeeType::PER_UNIT` for per-contract fees).
- **Futures accounting.** A per-instrument contract multiplier scales PnL and order-value risk
  checks. A `DAY` time in force, and zero and negative prices (calendar spreads), are supported.
- **Multi-leg fills.** A fill of an order for a multi-leg instrument comes as the order's own fill
  (`FillScope::ORDER`) followed by one fill per leg (`FillScope::LEG`): the order moves at the
  spread's price, and the positions booked are the legs'.
- Pre-trade risk: position limits, order-value limits, per-second rate limits, and loss limits that
  halt a strategy.
- **Positions across restarts.** With `position_store` configured, every position and its open lots
  is kept in a memory-mapped file: recording a fill is a copy into memory, a process killed
  mid-update leaves the position as it was, and a restart carries on with what was held.
- **Fill journal replay.** A broker that journals its fills (`OrderFillEvent::journal_seq`) replays
  them at startup. The position store keeps how far into each broker's journal the strategies had
  got, so a fill they had is dropped and one still on its way when the process died is booked
  once. A fill can carry its contract multiplier (`OrderFillEvent::contract_multiplier`), which
  values a replayed fill before the instrument's definition arrives.

### Web dashboard

- A vanilla-JS dashboard served by uWebSockets: positions, PnL, orders and broker status pushed
  over WebSocket, PnL at most four times a second as the top of book moves.
- REST API for health, brokers, strategies, positions, PnL and orders, strategy control (start,
  stop, halt, resume), risk limits and parameters, and the ladder configuration.
- A price ladder for click-to-trade manual orders.

### Build

- C++23, CMake 3.28 or later, on Windows (MSVC), Linux (GCC 14) and macOS (Apple clang).
  Dependencies are used as installed packages when found and fetched otherwise; uWebSockets and
  nlohmann_json come from vcpkg.
- `SLICK_TRADER_SANITIZER` builds with ASan and UBSan (`address,undefined`) or TSan (`thread`).
- `slick-trader-tests`, a GTest regression suite, run by CI on all three platforms and under ASan,
  UBSan and TSan on Linux. Each release
  attaches a ready-to-run package for each: the engine, the strategy plugins, the dashboard and
  the sample config.

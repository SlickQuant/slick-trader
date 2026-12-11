# Python strategies

A strategy can be a `.py` file. It runs on a Python thread of its own, and the engine treats it as
any other strategy: the risk limits, order ownership, position booking, REST control, config updates,
halts and auto-pause are the ones every strategy has.

The examples are [`quoter.py`](https://github.com/SlickQuant/slick-trader/blob/master/strategies/python/quoter.py),
the shortest one, and [`market_maker.py`](https://github.com/SlickQuant/slick-trader/blob/master/strategies/python/market_maker.py),
which quotes both sides, leans against its position and moves resting orders with `modify_order`.

## Trust

A script is trusted code. Importing it runs its top-level code in the engine's process, and Python can
reach anything in that process (`ctypes` included). Put only reviewed scripts in the plugins folder.
Do not run generated code there.

Two rules narrow what loads:

- A script is imported only when an **enabled** strategy config names it in `script`. Any other `.py`
  in the folder, and any file starting with `_`, is skipped before it is read.
- `sha256` in the config pins the file. The module hashes the bytes it compiles, so the file cannot
  change between the check and the import. A mismatch refuses the script.

The class's `name` has to equal the config's `name`, or the script is dropped.

## Setup

Build with Python 3.10 or newer (`SLICK_TRADER_ENABLE_PYTHON_STRATEGY`, on by default). That makes
`slick_trader_python` next to the executable. Core and the engine do not link Python. The module is
loaded only when a config names a script. A release binary needs the Python minor version it was
built with.

1. Put the script in `strategy_plugins_folder`.
2. Make `<name>.config.json` in the configs folder:

```json
{
  "name": "PyQuoter",
  "script": "quoter.py",
  "enabled": true,
  "sha256": "optional hex digest of quoter.py",
  "parameters": { "instrument": "BTC-USD", "broker": "COINBASE" },
  "risk_limits": { "max_order_value": 500.0, "max_position_size": 0.01 }
}
```

Settings for the module are in `strategies.python`:

| Key | Default | Notes |
| --- | --- | --- |
| `host_library` | next to the executable | Path of `slick_trader_python` |
| `executable` | none | A venv's `python`, so its packages are found |
| `home` | none | Python's prefix, when it is not found by itself |
| `dll_directory` | none | Windows: where `python3xx.dll` is, when it is not on `PATH` |
| `callback_budget_ms` | `250` | See below. `0` turns the watchdog off |
| `stop_timeout_ms` | `2000` | How long `on_stop` may take before the engine cancels the orders |
| `init_timeout_ms` | `30000` | How long loading and `on_initialize` may take |

The strategy's own parameters can also set `book_depth` (levels per side in `on_order_book`, up to 32, default 10).

## Writing one

```python
import slick_trader as st

class Quoter(st.Strategy):
    name, version = "PyQuoter", "1.0.0"

    def on_config(self, params):
        self.instrument = params.get("instrument", "BTC-USD")

    def get_subscriptions(self):
        return [st.Subscription("COINBASE", st.QUOTE, [self.instrument])]

    def on_quote(self, q):
        if self.is_running and q.bid_price is not None and not self.get_open_orders():
            self.submit_order(self.instrument, "COINBASE", st.BUY, 0.001, price=q.bid_price)

    def on_stop(self):
        self.cancel_all_orders()
```

One `Strategy` subclass per file, with the class attributes `name` and `version`. A subclass need not call
`super().__init__()`.

**Callbacks.** `on_config`, `on_initialize`, `on_start`, `on_stop`, `on_shutdown`, `on_trade`, `on_quote`,
`on_order_book`, `on_instrument_definition`, `on_instrument_status`, `on_ack`, `on_fill`, `on_leg_fill`,
`on_reject`, `on_cancel`. Only those a script defines are called. `on_initialize` returns `False` to refuse
to start. `get_subscriptions()` is read after it.

**Actions.** `submit_order(instrument, broker, side, quantity, price=None, order_type=None,
time_in_force=GTC, post_only=False)` returns the client order id at once. `modify_order`, `cancel_order(id)`,
`cancel_all_orders`, `close_all_positions`, `halt(reason)`, `get_order`, `get_orders`, `get_open_orders`,
`prune_done_orders`, `position(instrument)`, `positions`, `get_parameter(key, default)`, `config`, `log(text,
level)`, `now()`, `is_running`.

**Types.** Prices and quantities are floats, and `None` is no price. NaN, infinity and values too large for
the engine's fixed point raise `ValueError`. Enums `Side` (`BUY`, `SELL`), `OrderType` (`MARKET`, `LIMIT`),
`TimeInForce`, `OrderStatus` and `SubscriptionType` (`TRADE`, `QUOTE`, `LEVEL2`, `ORDER_BOOK`) are also at module level.
Order events carry the order and, for a fill, the position as they were after it.

`now()` is UTC nanoseconds from the system clock. Use it instead of `time.time()`, so a later engine
clock can replace it.

## How it differs from C++

- Orders go out on the engine's worker, not from the script. `submit_order` checks its arguments and queues
  the order. A refusal by the risk manager comes back later as `on_reject`.
- Quotes and books **conflate**: the callback sees the newest. Trades queue, and are dropped and counted
  (a warning in the log) if the script falls behind. Order events are never dropped. A script that lets
  them pile up is halted and its orders cancelled.
- There is no ordering between market data and order events.
- `close_all_positions` cancels, then sends IOC orders through the risk check, sliced to `max_order_value`.
  A refused slice arrives as `on_reject`.
- Not in this version: market-by-order books, queue position, and a PnL accessor.

## Failure

- An exception in a callback is logged with its traceback, the strategy is **halted** and its orders
  cancelled. Resume it over REST and start it again.
- A callback that runs past `callback_budget_ms` halts its script once it returns, and the log names it.
  All scripts share one thread, so a slow script delays the others, and this stops it.
- A callback that never returns stalls every script. The engine keeps running, and the stop deadline
  cancels the stuck script's orders. Restart the engine.
- A stop does not block the engine. If `on_stop` has not returned within `stop_timeout_ms`, the engine cancels
  the strategy's orders itself. A cancel sent after the stop still goes through.
- The interpreter is started once and never shut down. Python's `atexit` handlers do not run.

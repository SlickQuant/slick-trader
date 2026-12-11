# SlickTrader Strategy Plugins

This directory holds the example strategy plugins, built as shared libraries and loaded by the
engine at startup:

- [`market_maker.cpp`](market_maker.cpp) with [`market_maker.json`](market_maker.json)
- [`order_stacker.cpp`](order_stacker.cpp) with [`order_stacker.json`](order_stacker.json)
- [`python/quoter.py`](python/quoter.py) with [`python/quoter.json`](python/quoter.json), a Python strategy
  (see [Python strategies](https://slickquant.github.io/slick-trader/python-strategy-guide/))
- [`python/market_maker.py`](python/market_maker.py) with [`python/market_maker.json`](python/market_maker.json),
  a two-sided Python market maker with inventory skew and in-place reprices

Copy a `.json` file to `<name>.config.json` in the configs folder to use it. Add a plugin with
`slick_trader_add_strategy()` in [`CMakeLists.txt`](CMakeLists.txt).

The plugin guide, the parameter reference and the lifecycle rules live in the documentation:

- [Writing a strategy](https://slickquant.github.io/slick-trader/strategy-guide/)
- [Strategy reference](https://slickquant.github.io/slick-trader/strategies-reference/)

The sources are in [`docs/`](../docs/).

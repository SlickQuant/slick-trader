#pragma once

namespace slick::trader {

// A strategy that has work of its own for the StrategyManager worker between events.
// The manager finds it with dynamic_cast, so it is no part of IStrategy.
class IPolledStrategy {
public:
    virtual ~IPolledStrategy() = default;

    // Each pass of the worker loop, and from poll_strategies(). Never blocks. True when it did something.
    virtual bool poll() = 0;

    // After stop() at shutdown, with the worker joined: finishes what the strategy still has to
    // send. May wait, for a bounded time.
    virtual void drain() = 0;
};

} // namespace slick::trader

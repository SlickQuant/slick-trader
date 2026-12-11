"""Example Python strategy: a two-sided post-only market maker, a small cousin of market_maker.cpp.

It quotes around a size-weighted mid, leans against its inventory and toward the heavier side of the
book, and moves a resting order with modify_order when the target drifts.

Setup: copy this file to the plugins folder, and market_maker.json to PyMarketMaker.config.json in the
configs folder. The config names the script, so nothing else in the folder is imported.

Parameters (all optional):
  instrument, broker      BTC-USD on COINBASE
  order_size              size of each quote (0.001)
  max_inventory           quote only the side that does not take the position past this (0.005)
  min_profit_usd          profit wanted from a round trip, which sets the spread (0.1)
  fee_rate                taker fee as a fraction of price, added to the half spread (0)
  inventory_skew_factor   0 to 1, how hard to lean against inventory (0.3)
  imbalance_sensitivity   0 to 1, how far to lean toward the heavier side of the book (0.3)
  refresh_threshold_bps   move a resting order when its target is this far away (1.0)
"""
import slick_trader as st

SIDES = (st.BUY, st.SELL)
# Orders whose price or fate the venue has not confirmed yet. The script waits for the event.
PENDING = (st.OrderStatus.PENDING_NEW, st.OrderStatus.PENDING_MODIFY, st.OrderStatus.PENDING_CANCEL)


class MarketMaker(st.Strategy):
    name = "PyMarketMaker"
    version = "1.0.0"

    def on_config(self, params):
        self.instrument = params.get("instrument", "BTC-USD")
        self.broker = params.get("broker", "COINBASE")
        self.size = float(params.get("order_size", 0.001))
        self.max_inventory = float(params.get("max_inventory", 0.005))
        self.min_profit = float(params.get("min_profit_usd", 0.1))
        self.fee_rate = float(params.get("fee_rate", 0.0))
        self.skew = float(params.get("inventory_skew_factor", 0.3))
        self.imbalance = float(params.get("imbalance_sensitivity", 0.3))
        self.refresh = float(params.get("refresh_threshold_bps", 1.0)) / 10000.0

    def get_subscriptions(self):
        return [st.Subscription(self.broker, st.QUOTE, [self.instrument])]

    def on_start(self):
        # Per side: the id of the order, and the price a modify asked for while it is unconfirmed.
        self.order_id = {st.BUY: None, st.SELL: None}
        self.asked = {st.BUY: None, st.SELL: None}

    def on_stop(self):
        self.cancel_all_orders()

    def on_quote(self, quote):
        if not self.is_running or quote.instrument != self.instrument:
            return
        bid, ask = quote.bid_price, quote.ask_price
        if bid is None or ask is None or bid <= 0 or bid >= ask:
            return

        # The mid leans toward the thinner side, and the book imbalance leans the quotes the other way.
        total = quote.bid_quantity + quote.ask_quantity
        if total > 0:
            fair = (bid * quote.ask_quantity + ask * quote.bid_quantity) / total
            imbalance = (quote.bid_quantity - quote.ask_quantity) / total
        else:
            fair, imbalance = (bid + ask) / 2, 0.0

        half_spread = self.min_profit / (2 * self.size) + fair * self.fee_rate
        inventory = self.position(self.instrument).quantity
        lean = -max(-1.0, min(1.0, inventory / self.max_inventory)) * self.skew + imbalance * self.imbalance
        mid = fair + lean * half_spread

        # A side is quoted only while its fill would stay inside the inventory limit.
        self.quote_side(st.BUY, mid - half_spread, inventory + self.size <= self.max_inventory)
        self.quote_side(st.SELL, mid + half_spread, inventory - self.size >= -self.max_inventory)

    def quote_side(self, side, target, allowed):
        order = self.get_order(self.order_id[side]) if self.order_id[side] else None
        if order is None or order.is_done:
            # Nothing resting on this side: it was never sent, or it filled, was cancelled or refused.
            self.order_id[side] = self.asked[side] = None
            if allowed and target > 0:
                self.order_id[side] = self.submit_order(self.instrument, self.broker, side, self.size,
                                                        price=target, post_only=True)
        elif order.status in PENDING or self.asked[side] is not None:
            return
        elif not allowed:
            self.asked[side] = order.price
            self.cancel_order(order.client_order_id)
        elif abs(target - order.price) > order.price * self.refresh:
            self.asked[side] = target
            self.modify_order(order.client_order_id, price=target)

    def on_ack(self, event):
        # While a modify is out the venue may still report the old price. Only an ack at the price
        # asked for lets the next quote touch the order again.
        for side in SIDES:
            asked = self.asked[side]
            if (self.order_id[side] == event.client_order_id and asked is not None
                    and event.price is not None and abs(event.price - asked) <= asked * self.refresh / 2):
                self.asked[side] = None

    def on_reject(self, event):
        # A refused modify or cancel leaves the order resting, so it may be tried again.
        self.log(f"rejected: {event.reason}", "warn")
        for side in SIDES:
            if self.order_id[side] == event.client_order_id:
                self.asked[side] = None

    def on_fill(self, event):
        self.log(f"filled {event.fill_quantity} at {event.fill_price}, position {event.position.quantity}")

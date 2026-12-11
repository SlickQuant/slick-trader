"""Example Python strategy: one resting bid at the best bid, moved when the market does.

Setup: copy this file to the plugins folder, and quoter.json to PyQuoter.config.json in the
configs folder. The config names the script, so nothing else in the folder is imported.
"""
import slick_trader as st


class Quoter(st.Strategy):
    name = "PyQuoter"
    version = "1.0.0"

    def on_config(self, params):
        self.instrument = params.get("instrument", "BTC-USD")
        self.broker = params.get("broker", "COINBASE")
        self.size = float(params.get("order_size", 0.001))
        self.order_id = None
        self.price = None

    def get_subscriptions(self):
        return [st.Subscription(self.broker, st.QUOTE, [self.instrument])]

    def on_quote(self, quote):
        # Only a running strategy places orders. A halted or paused one is stopped by the engine.
        if not self.is_running or quote.bid_price is None or quote.bid_price == self.price:
            return
        if self.order_id is not None:
            self.cancel_order(self.order_id)
        self.price = quote.bid_price
        self.order_id = self.submit_order(self.instrument, self.broker, st.BUY, self.size,
                                          price=self.price, post_only=True)

    def on_start(self):
        self.order_id = None
        self.price = None

    def on_fill(self, event):
        self.log(f"filled {event.fill_quantity} at {event.fill_price}, position {event.position.quantity}")

    def on_stop(self):
        self.cancel_all_orders()

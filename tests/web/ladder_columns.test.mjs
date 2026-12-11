// fitColumns (web/static/js/tools/ladder-columns.js) on the vendored slick-ladder, run by node's
// test runner with a stand-in canvas: a monospace font whose glyphs are 0.6em wide. Run with
// `node --test tests/web/ladder_columns.test.mjs`, or through ctest when CMake finds node 18.1+.

import { test } from 'node:test';
import assert from 'node:assert/strict';
import { createRequire } from 'node:module';
import { fileURLToPath } from 'node:url';

const GLYPH_EM = 0.6;
const contexts = [];   // every 2D context made, in order

// A 2D context that keeps its font, measures text in it and logs each fillText with the font then.
// Anything else it is asked to do, it does nothing.
function fakeContext() {
    const state = { font: '10px sans-serif', drawn: [], measured: 0 };
    const pxOf = (font) => parseFloat(/([\d.]+)px/.exec(font)[1]);
    const methods = {
        measureText(text) {
            state.measured++;
            return { width: text.length * pxOf(state.font) * GLYPH_EM };
        },
        fillText(text) {
            state.drawn.push({ text, font: state.font });
        },
    };
    const ctx = new Proxy(state, {
        get: (target, key) => (key in methods ? methods[key] : key in target ? target[key] : () => {}),
        set: (target, key, value) => {
            target[key] = value;
            return true;
        },
    });
    contexts.push(ctx);
    return ctx;
}

// addEventListener's bookkeeping, capture listeners kept apart from the rest.
class FakeTarget {
    constructor() {
        this.listeners = [];
    }
    addEventListener(type, listener, options) {
        const capture = options === true || options?.capture === true;
        this.listeners.push({ type, listener, capture });
    }
    removeEventListener(type, listener, options) {
        const capture = options === true || options?.capture === true;
        this.listeners = this.listeners.filter((l) => l.type !== type || l.listener !== listener || l.capture !== capture);
    }
    call(event, capture) {
        for (const l of this.listeners.filter((l) => l.type === event.type && l.capture === capture)) {
            l.listener(event);
        }
    }
}

// How each browser tells where a mouse event came from: Chrome says if it was made up from touch,
// Firefox names the device, Safari says nothing. Tests run in Chrome unless inBrowser says else.
const MOUSE_SOURCE = {
    chrome: (source) => ({ sourceCapabilities: { firesTouchEvents: source !== 'mouse' } }),
    firefox: (source) => ({ mozInputSource: { mouse: 1, pen: 2, touch: 5 }[source] }),
    safari: () => ({}),
};
const BROWSERS = Object.keys(MOUSE_SOURCE);
let browser = 'chrome';
const inBrowser = (name, run) => {
    browser = name;
    try {
        run();
    } finally {
        browser = 'chrome';
    }
};
const POINTER_IDS = { mouse: 1, touch: 2, pen: 3 };
const BUTTON_BITS = [1, 4, 2];   // a button's bit in `buttons`: left, middle, right
let mouseButtons = 0;            // the mouse's buttons held down, as `buttons` gives them
let tapButtons = 1;              // a tap's made-up mousedown's `buttons`: older WebKit gives 0

// The `buttons` of a mouse event: the mouse's held ones, with a mousedown's own in and a mouseup's
// out. A tap's made-up mousedown holds the left button alone, or says none.
const buttonsOf = (type, button, source) => {
    if (source !== 'mouse') {
        return type === 'mousedown' ? tapButtons : 0;
    }
    if (type === 'mousedown') {
        mouseButtons |= BUTTON_BITS[button];
    } else if (type === 'mouseup') {
        mouseButtons &= ~BUTTON_BITS[button];
    }
    return mouseButtons;
};

// `source` is the device: 'mouse', 'touch' or 'pen'. A pointer event carries it as its pointerType,
// a mouse event as its browser does.
const mouseEvent = (type, target, x, y, button, source) => ({
    type, target, clientX: x, clientY: y, button, preventDefault() {},
    ...(type.startsWith('pointer')
        ? { pointerType: source, pointerId: POINTER_IDS[source], isPrimary: true }
        : { buttons: buttonsOf(type, button, source), ...MOUSE_SOURCE[browser](source) }),
});

// The window: what the page sees first (capture) and what lands outside the ladder.
class FakeWindow extends FakeTarget {
    // A mouse event outside the ladder
    fire(type, button = 0, source = 'mouse') {
        const event = mouseEvent(type, OUTSIDE, -1, -1, button, source);
        this.call(event, true);
        this.call(event, false);
    }
}
const OUTSIDE = new FakeTarget();
const fakeWindow = new FakeWindow();

class FakeCanvas extends FakeTarget {
    constructor(width = 300, height = 150) {
        super();
        this.width = width;
        this.height = height;
        this.style = {};
    }
    getContext() {
        return fakeContext();
    }
    // A mouse event at (x, y) on the canvas: the window's capture listeners, the canvas's own in the
    // order they were added, then the window's others as it bubbles up
    fire(type, x, y, button = 0, source = 'mouse') {
        const event = mouseEvent(type, this, x, y, button, source);
        fakeWindow.call(event, true);
        this.call(event, true);
        this.call(event, false);
        fakeWindow.call(event, false);
    }
    focus() {}
    getBoundingClientRect() {
        return { left: 0, top: 0, width: this.width, height: this.height };
    }
    remove() {}
}

globalThis.self = globalThis;
globalThis.window = fakeWindow;
globalThis.OffscreenCanvas = FakeCanvas;
globalThis.localStorage = { getItem: () => null, setItem() {}, removeItem() {} };
globalThis.document = { createElement: () => new FakeCanvas() };
globalThis.requestAnimationFrame = () => 1;   // frames are rendered by hand
globalThis.cancelAnimationFrame = () => {};

const require = createRequire(import.meta.url);
globalThis.SlickLadder = require(fileURLToPath(new URL('../../web/static/js/slick-ladder.js', import.meta.url)));
const { CELL_PADDING, dropMovedClicks, fitColumns } = await import('../../web/static/js/tools/ladder-columns.js');
const { BID, ASK } = SlickLadder.Side;

// The width fitColumns gives a column whose widest text is `chars` long.
const widthFor = (chars, fontSize) => Math.ceil(chars * fontSize * GLYPH_EM) + CELL_PADDING;
const titleWidths = (fontSize) => ({
    work: widthFor('Work'.length, fontSize),
    qty: widthFor('Bid'.length, fontSize),
    price: widthFor('Price'.length, fontSize),
    ltq: widthFor('LTQ'.length, fontSize),
});

// A ladder made the way ladder.js makes one, with fitColumns and dropMovedClicks applied unless
// `fit` is false. Its `clicks` logs what reached the app: [kind, price, side or button].
function makeLadder({ fontSize = 14, showWork = true, showLtq = true, fit = true } = {}) {
    mouseButtons = 0;   // a test that leaves a button down does not hold it in the next
    const clicks = [];
    const ladder = new SlickLadder.PriceLadder({
        container: { appendChild() {}, replaceChildren() {} },
        height: 400,
        rowHeight: 20,
        tickSize: 0.25,
        mode: 'PriceLevel',
        removalMode: 'removeRow',
        autoCenter: true,
        showWorkColumn: showWork,
        showLtqColumn: showLtq,
        showOrderCount: false,
        minQuantityThreshold: 0.0001,
        onLevelClick: (price, side) => {
            clicks.push(['level', price, side]);
            return true;
        },
        onWorkClick: (price, button) => {
            clicks.push(['work', price, button]);
            return true;
        },
    });
    ladder.clicks = clicks;
    if (fit) {
        fitColumns(ladder.renderer, fontSize);
        ladder.undropClicks = dropMovedClicks(ladder);
    }
    return ladder;
}

const render = (ladder) => ladder.renderNow();
const level = (price, quantity, side) => ({ price, quantity, side, numOrders: 1 });
const book = (ladder, bidQty = 2, askQty = 3) => {
    ladder.processBatch([level(10, bidQty, BID), level(9.75, 1, BID), level(10.25, askQty, ASK), level(10.5, 1, ASK)]);   // prices no wider than 'Price'
    render(ladder);
};
const widths = (r) => ({ work: r.workColWidth, qty: r.qtyColWidth, price: r.priceColWidth, ltq: r.ltqColWidth });

test('an empty ladder fits each column to its title, narrower than the library default', () => {
    const ladder = makeLadder();
    const r = ladder.renderer;
    const titles = titleWidths(14);
    assert.deepEqual(widths(r), titles);
    assert.equal(r.width, titles.work + 2 * titles.qty + titles.price + titles.ltq);
    assert.ok(r.width < 5 * SlickLadder.COL_WIDTH, `${r.width} px`);
    render(ladder);
    assert.deepEqual(widths(r), titles, 'a render with no book keeps them');
});

test('a small book stays at the titles\' widths', () => {
    const ladder = makeLadder();
    book(ladder);
    assert.deepEqual(widths(ladder.renderer), titleWidths(14));
});

test('the quantity column widens for a large size and narrows back', () => {
    const ladder = makeLadder();
    const r = ladder.renderer;
    book(ladder, 1234567);
    assert.equal(r.qtyColWidth, widthFor(r.formatQuantity(1234567).length, 14));
    ladder.processBatch([level(10, 2, BID)]);
    render(ladder);
    assert.equal(r.qtyColWidth, titleWidths(14).qty);
});

test('the price column fits the widest price on screen', () => {
    const ladder = makeLadder();
    const r = ladder.renderer;
    ladder.processBatch([level(12345.25, 1, BID), level(12345.5, 1, ASK)]);
    render(ladder);
    assert.equal(r.priceColWidth, widthFor('12345.50'.length, 14));
});

test('Work and LTQ fit their cells\' text', () => {
    const ladder = makeLadder();
    const r = ladder.renderer;
    book(ladder);
    ladder.setWorkingOrders(10, BID, 1500, 12);
    ladder.processTrade({ price: 10.25, quantity: 123456, aggressor: BID });
    render(ladder);
    assert.equal(r.workColWidth, widthFor(r.workText(1500, 12).length, 14));
    assert.equal(r.ltqColWidth, widthFor(r.formatQuantity(123456).length, 14));
    assert.equal(r.width, r.workColWidth + 2 * r.qtyColWidth + r.priceColWidth + r.ltqColWidth);
});

test('hidden Work and LTQ columns take no width', () => {
    const ladder = makeLadder({ showWork: false, showLtq: false });
    book(ladder);
    const titles = titleWidths(14);
    assert.equal(ladder.renderer.width, 2 * titles.qty + titles.price);
});

test('every font size sizes the columns from its own glyphs', () => {
    let previous = 0;
    for (const fontSize of [10, 11, 12, 13, 14, 16, 18]) {
        const ladder = makeLadder({ fontSize });
        book(ladder);
        assert.deepEqual(widths(ladder.renderer), titleWidths(fontSize), `${fontSize}px`);
        assert.ok(ladder.renderer.width > previous, `${fontSize}px is wider than the size before it`);
        previous = ladder.renderer.width;
    }
});

// The library's constructor draws an empty header in 14px first. fitColumns replaces that canvas.
test('the font reaches every context, including those a resize makes', () => {
    const ladder = makeLadder({ fit: false });
    const r = ladder.renderer;
    const first = contexts.length;
    fitColumns(r, 12);
    const fitted = contexts.length;
    assert.ok(fitted > first, 'fitColumns drew on a new offscreen context');
    book(ladder, 99999999);   // widens the quantity column: the canvas resizes
    assert.ok(contexts.length > fitted, 'the book\'s resize made another');
    assert.equal(r.offscreenCtx.font, '12px monospace');
    assert.equal(r.ctx.font, '12px monospace');
    const drawn = contexts.slice(first).flatMap((ctx) => ctx.drawn);
    assert.ok(drawn.some((d) => d.text === 'Price'), 'the header was drawn');
    assert.ok(drawn.some((d) => d.text === '10.25'), 'the prices were drawn');
    const others = drawn.filter((d) => d.font !== '12px monospace');
    assert.deepEqual(others, [], 'all text in the chosen font');
});

test('clicks find the narrower columns', () => {
    const ladder = makeLadder();
    book(ladder);
    const r = ladder.renderer;
    const t = widths(r);
    assert.ok(r.width < 5 * SlickLadder.COL_WIDTH, `${r.width} px`);
    const column = (x) => r.screenXToColumn(x);
    assert.equal(column(t.work - 1), r.getWorkColumn());
    assert.equal(column(t.work + 1), r.getBidQtyColumn());
    assert.equal(column(t.work + t.qty + 1), r.getPriceColumn());
    assert.equal(column(t.work + t.qty + t.price + 1), r.getAskQtyColumn());
    assert.equal(column(t.work + 2 * t.qty + t.price + 1), r.getLtqColumn());
});

test('each text is measured once while the book does not change its widest text', () => {
    const ladder = makeLadder();
    book(ladder);
    const ctx = () => ladder.renderer.offscreenCtx;
    const before = ctx().measured;
    for (let i = 0; i < 20; i++) {
        ladder.processBatch([level(10, 2 + (i % 2), BID)]);
        render(ladder);
    }
    assert.equal(ctx().measured, before);
});

test('a smaller quantity with longer text sizes the quantity column', () => {
    const ladder = makeLadder({ fontSize: 12 });
    const r = ladder.renderer;
    ladder.processBatch([level(10, 3, BID), level(10.25, 1.2345, ASK)]);
    render(ladder);
    assert.equal(r.qtyColWidth, widthFor('1.2345'.length, 12));
    ladder.processBatch([level(10.25, 0, ASK), level(10.5, 2, ASK)]);   // the long one goes
    render(ladder);
    assert.equal(r.qtyColWidth, titleWidths(12).qty);
});

test('every quantity drawn fits its column', () => {
    const ladder = makeLadder({ fontSize: 12 });
    const r = ladder.renderer;
    const quantities = [3, 1.2345, 25, 0.5, 1234, 0.00005, 7];
    ladder.processBatch(quantities.map((q, i) => level(10 + (i % 2 ? 0.25 * (i + 1) : -0.25 * i), q, i % 2 ? ASK : BID)));
    render(ladder);
    for (const q of quantities) {
        const text = r.formatQuantity(q);
        assert.ok(widthFor(text.length, 12) <= r.qtyColWidth, `${text} in ${r.qtyColWidth} px`);
    }
});

// A row's y on the canvas: below the header, in its middle.
const rowY = (r, price) => {
    for (let y = 30; y < r.height; y += 20) {
        if (r.rowPrice(r.screenYToRow(y)) === price) {
            return y;
        }
    }
    throw new Error(`no row for ${price}`);
};
const clickType = (button) => (button === 0 ? 'click' : 'auxclick');
// A mouse click as a browser sends it, `between` running while the button is down.
const click = (ladder, x, y, button = 0, between = () => {}) => {
    const canvas = ladder.canvas;
    canvas.fire('pointerdown', x, y, button);
    canvas.fire('mousedown', x, y, button);
    between();
    canvas.fire('pointerup', x, y, button);
    canvas.fire('mouseup', x, y, button);
    canvas.fire(clickType(button), x, y, button);
};
// A tap: the pointer events come as the finger touches and lifts, and the mouse events are made up
// after the lift, in one go (W3C Touch Events, "Interaction with mouse events and click").
const tap = (ladder, x, y, between = () => {}, source = 'touch') => {
    const canvas = ladder.canvas;
    canvas.fire('pointerdown', x, y, 0, source);
    between();
    canvas.fire('pointerup', x, y, 0, source);
    for (const type of ['mousedown', 'mouseup', 'click']) {
        canvas.fire(type, x, y, 0, source);
    }
};
// `button` clicked at (x, y) while `held` is down, as only a mouse does it: `held` goes down first,
// on the canvas at `heldAt` or outside the ladder when it is null, and comes up outside it. Only
// `held` has a pointerdown: `button` has just its mouse events.
const chordedClick = (ladder, x, y, button, held, heldAt = null) => {
    const canvas = ladder.canvas;
    for (const type of ['pointerdown', 'mousedown']) {
        if (heldAt) {
            canvas.fire(type, heldAt.x, heldAt.y, held);
        } else {
            fakeWindow.fire(type, held);
        }
    }
    canvas.fire('mousedown', x, y, button);
    canvas.fire('mouseup', x, y, button);
    canvas.fire(clickType(button), x, y, button);
    fakeWindow.fire('mouseup', held);
    fakeWindow.fire('pointerup', held);
};
const addWork = (ladder) => {
    ladder.setWorkingOrders(10, BID, 1, 1);   // '1 (1)' is wider than 'Work'
    render(ladder);
};

test('a click on Bid trades, and one on Work reaches the Work handler', () => {
    const ladder = makeLadder();
    book(ladder);
    const r = ladder.renderer;
    addWork(ladder);
    const y = rowY(r, 10);
    click(ladder, r.workColWidth + 1, y);
    click(ladder, r.workColWidth - 1, y);
    assert.deepEqual(ladder.clicks, [['level', 10, BID], ['work', 10, 0]]);
});

test('a click whose column widens under it between press and release is dropped', () => {
    const ladder = makeLadder();
    book(ladder);
    const r = ladder.renderer;
    const y = rowY(r, 10);
    const x = r.workColWidth + 1;   // on Bid, one pixel right of Work
    click(ladder, x, y, 0, () => {
        addWork(ladder);
        assert.ok(r.workColWidth > x, 'Work now covers the press');
    });
    assert.deepEqual(ladder.clicks, [], 'neither a cancel nor a trade');
    click(ladder, x, y);   // the next click, pressed and released on Work, goes through
    assert.deepEqual(ladder.clicks, [['work', 10, 0]]);
});

test('a column that moves but stays under the pointer keeps the click', () => {
    const ladder = makeLadder();
    book(ladder);
    const r = ladder.renderer;
    const y = rowY(r, 10);
    const x = r.workColWidth + r.qtyColWidth - 2;   // on Bid, near Price
    click(ladder, x, y, 0, () => addWork(ladder));
    assert.deepEqual(ladder.clicks, [['level', 10, BID]]);
});

test('a middle click on a moved column still reaches the app', () => {
    const ladder = makeLadder();
    book(ladder);
    const r = ladder.renderer;
    const x = r.workColWidth + 1;
    const y = rowY(r, 10);
    click(ladder, x, y, 1, () => addWork(ladder));
    assert.deepEqual(ladder.clicks, [['work', 10, 1]]);
});

// Every browser, with a finger and a pen
const eachTapper = (run) => {
    for (const name of BROWSERS) {
        for (const source of ['touch', 'pen']) {
            inBrowser(name, () => run(source, `${source} in ${name}`));
        }
    }
};

test('a tap on Bid whose Work widens before the finger lifts is dropped', () => {
    eachTapper((source, where) => {
        const ladder = makeLadder();
        book(ladder);
        const r = ladder.renderer;
        const y = rowY(r, 10);
        const x = r.workColWidth + 1;   // on Bid, one pixel right of Work
        tap(ladder, x, y, () => {
            addWork(ladder);
            assert.ok(r.workColWidth > x, 'Work now covers the touch');
        }, source);
        assert.deepEqual(ladder.clicks, [], `${where}: the made-up mousedown on Work did not count`);
    });
});

test('a tap that nothing moves under trades', () => {
    eachTapper((source, where) => {
        const ladder = makeLadder();
        book(ladder);
        const r = ladder.renderer;
        tap(ladder, r.workColWidth + 1, rowY(r, 10), () => {}, source);
        assert.deepEqual(ladder.clicks, [['level', 10, BID]], where);
    });
});

test('a button pressed while another is held still clicks', () => {
    const ladder = makeLadder();
    book(ladder);
    addWork(ladder);
    const r = ladder.renderer;
    const y = rowY(r, 10);
    chordedClick(ladder, r.workColWidth - 1, y, 2, 0, { x: r.workColWidth + 1, y });   // left held on Bid
    assert.deepEqual(ladder.clicks, [['work', 10, 2]]);
});

// Left down on Work, dragged out and up outside: no click comes for it. Then right down on the
// ladder, and left clicked on Bid while it is held.
test('a press released outside the ladder does not stand in for a later one', () => {
    const ladder = makeLadder();
    book(ladder);
    addWork(ladder);
    const r = ladder.renderer;
    const y = rowY(r, 10);
    ladder.canvas.fire('pointerdown', r.workColWidth - 1, y);
    ladder.canvas.fire('mousedown', r.workColWidth - 1, y);
    fakeWindow.fire('mouseup');
    fakeWindow.fire('pointerup');
    chordedClick(ladder, r.workColWidth + 1, y, 0, 2, { x: r.workColWidth + r.qtyColWidth + 1, y });
    assert.deepEqual(ladder.clicks, [['level', 10, BID]]);
});

// A touch on Work that slides away gets no mouse events. Then right goes down outside the ladder
// and comes onto it, and left is clicked on Bid.
test('a touch with no mouse events does not stand in for a mouse press', () => {
    for (const name of BROWSERS) {
        inBrowser(name, () => {
            const ladder = makeLadder();
            book(ladder);
            addWork(ladder);
            const r = ladder.renderer;
            const y = rowY(r, 10);
            ladder.canvas.fire('pointerdown', r.workColWidth - 1, y, 0, 'touch');
            ladder.canvas.fire('pointerup', r.workColWidth - 1, y, 0, 'touch');
            chordedClick(ladder, r.workColWidth + 1, y, 0, 2);
            assert.deepEqual(ladder.clicks, [['level', 10, BID]], name);
        });
    }
});

// Right held outside the ladder from the start. A touch goes down on Work and then `touchEnds`
// (the left press may come before it), and left goes down on Bid with no pointerdown of its own.
// Work widens under it and it comes up there: no cancel may reach the app.
const touchThenChordedPress = (touchEnds, pressFirst = false) => {
    const ladder = makeLadder();
    book(ladder);
    const r = ladder.renderer;
    const canvas = ladder.canvas;
    const y = rowY(r, 10);
    const bidX = r.workColWidth + 1;
    fakeWindow.fire('pointerdown', 2);
    fakeWindow.fire('mousedown', 2);
    canvas.fire('pointerdown', r.workColWidth - 1, y, 0, 'touch');
    if (pressFirst) {
        canvas.fire('mousedown', bidX, y);
        touchEnds(canvas, y);
    } else {
        touchEnds(canvas, y);
        canvas.fire('mousedown', bidX, y);
    }
    addWork(ladder);
    assert.ok(r.workColWidth > bidX, 'Work now covers the press');
    canvas.fire('mouseup', bidX, y);
    canvas.fire('click', bidX, y);
    fakeWindow.fire('mouseup', 2);
    fakeWindow.fire('pointerup', 2);
    return ladder.clicks;
};
const cancelTouch = (canvas, y) => canvas.fire('pointercancel', 1, y, 0, 'touch');
const liftTouch = (canvas, y) => canvas.fire('pointerup', 1, y, 0, 'touch');

test('a cancelled touch does not stand in for a mouse press', () => {
    for (const name of BROWSERS) {
        inBrowser(name, () => assert.deepEqual(touchThenChordedPress(cancelTouch), [], name));
    }
});

test('a mouse press while a touch is down records its own column', () => {
    for (const name of BROWSERS) {
        inBrowser(name, () => assert.deepEqual(touchThenChordedPress(liftTouch, true), [], name));
    }
});

// The touch lifts with no tap. Chrome and Firefox say whether the left press came from the mouse.
// In Safari, the held right button tells the two apart.
test('a lifted touch goes only to a mousedown the browser made up from it', () => {
    for (const name of BROWSERS) {
        inBrowser(name, () => assert.deepEqual(touchThenChordedPress(liftTouch), [], name));
    }
});

// A finger or pen goes down on Bid and stays while another device presses somewhere else, outside
// the ladder or on its Price column: the mouse clicks, or the other of finger and pen taps. Work
// widens over the one held down, then it lifts.
test('another device\'s press while a touch or pen is down leaves it its column', () => {
    for (const name of BROWSERS) {
        for (const held of ['touch', 'pen']) {
            for (const other of ['mouse', 'touch', 'pen'].filter((source) => source !== held)) {
                for (const onLadder of [false, true]) {
                    inBrowser(name, () => {
                        const ladder = makeLadder();
                        book(ladder);
                        const r = ladder.renderer;
                        const canvas = ladder.canvas;
                        const y = rowY(r, 10);
                        const bidX = r.workColWidth + 1;
                        const priceX = r.workColWidth + r.qtyColWidth + 1;
                        canvas.fire('pointerdown', bidX, y, 0, held);
                        if (!onLadder) {
                            const order = other === 'mouse'
                                ? ['pointerdown', 'mousedown', 'pointerup', 'mouseup', 'click']
                                : ['pointerdown', 'pointerup', 'mousedown', 'mouseup', 'click'];
                            for (const type of order) {
                                fakeWindow.fire(type, 0, other);
                            }
                        } else if (other === 'mouse') {
                            click(ladder, priceX, y);
                        } else {
                            tap(ladder, priceX, y, () => {}, other);
                        }
                        addWork(ladder);
                        assert.ok(r.workColWidth > bidX, 'Work now covers the one held down');
                        canvas.fire('pointerup', bidX, y, 0, held);
                        for (const type of ['mousedown', 'mouseup', 'click']) {
                            canvas.fire(type, bidX, y, 0, held);
                        }
                        const where = `${name}: ${held} held, ${other} ${onLadder ? 'on' : 'off'} the ladder`;
                        assert.deepEqual(ladder.clicks, [], where);
                    });
                }
            }
        }
    }
});

// A finger on Work and a pen on Bid, both down. The finger slides off and lifts with no tap, Work
// widens over the pen, and the pen lifts: its tap's mousedown takes the pen's column, the latest
// lifted, even where the browser can't tell a pen's mouse events from a finger's.
test('a tap takes the column of the latest lifted touch or pen', () => {
    for (const name of BROWSERS) {
        inBrowser(name, () => {
            const ladder = makeLadder();
            book(ladder);
            const r = ladder.renderer;
            const canvas = ladder.canvas;
            const y = rowY(r, 10);
            const bidX = r.workColWidth + 1;
            canvas.fire('pointerdown', r.workColWidth - 1, y, 0, 'touch');
            canvas.fire('pointerdown', bidX, y, 0, 'pen');
            canvas.fire('pointerup', r.workColWidth - 1, y, 0, 'touch');
            addWork(ladder);
            assert.ok(r.workColWidth > bidX, 'Work now covers the pen');
            canvas.fire('pointerup', bidX, y, 0, 'pen');
            for (const type of ['mousedown', 'mouseup', 'click']) {
                canvas.fire(type, bidX, y, 0, 'pen');
            }
            assert.deepEqual(ladder.clicks, [], name);
        });
    }
});

// Right held outside the ladder from the start. A tap on Work goes through, then left goes down on
// Bid with no pointerdown of its own, Work widens under it, and it comes up there.
test('a tap\'s column goes to its own mousedown only', () => {
    for (const name of BROWSERS) {
        inBrowser(name, () => {
            const ladder = makeLadder();
            book(ladder);
            const r = ladder.renderer;
            const canvas = ladder.canvas;
            const y = rowY(r, 10);
            const bidX = r.workColWidth + 1;
            fakeWindow.fire('pointerdown', 2);
            fakeWindow.fire('mousedown', 2);
            tap(ladder, r.workColWidth - 1, y);
            canvas.fire('mousedown', bidX, y);
            addWork(ladder);
            assert.ok(r.workColWidth > bidX, 'Work now covers the press');
            canvas.fire('mouseup', bidX, y);
            canvas.fire('click', bidX, y);
            fakeWindow.fire('mouseup', 2);
            fakeWindow.fire('pointerup', 2);
            assert.deepEqual(ladder.clicks, [['work', 10, 0]], `${name}: the tap only`);
        });
    }
});

test('a tap whose mousedown says no button is held is still a tap in Safari', () => {
    inBrowser('safari', () => {
        tapButtons = 0;
        try {
            const ladder = makeLadder();
            book(ladder);
            const r = ladder.renderer;
            const y = rowY(r, 10);
            const x = r.workColWidth + 1;
            tap(ladder, x, y, () => addWork(ladder));
            assert.deepEqual(ladder.clicks, [], 'the tap kept its Bid column');
        } finally {
            tapButtons = 1;
        }
    });
});

test('a pen\'s mousedown in Firefox does not take a touch\'s column', () => {
    inBrowser('firefox', () => {
        const ladder = makeLadder();
        book(ladder);
        const r = ladder.renderer;
        const canvas = ladder.canvas;
        const y = rowY(r, 10);
        const bidX = r.workColWidth + 1;
        canvas.fire('pointerdown', bidX, y, 0, 'touch');
        canvas.fire('pointerup', bidX, y, 0, 'touch');
        addWork(ladder);
        canvas.fire('mousedown', bidX, y, 0, 'pen');   // on Work now, as is the release
        canvas.fire('mouseup', bidX, y, 0, 'pen');
        canvas.fire('click', bidX, y, 0, 'pen');
        assert.deepEqual(ladder.clicks, [['work', 10, 0]]);
    });
});

// Right held all along, outside the ladder. Left goes down on Work and comes up outside, then goes
// down on Bid, Work widens under it, and it comes up there. Neither left press has a pointerdown.
test('every mouse press records its own column, with another button held too', () => {
    const ladder = makeLadder();
    book(ladder);
    const r = ladder.renderer;
    const canvas = ladder.canvas;
    const y = rowY(r, 10);
    const bidX = r.workColWidth + 1;
    fakeWindow.fire('pointerdown', 2);
    fakeWindow.fire('mousedown', 2);
    canvas.fire('mousedown', r.workColWidth - 1, y);
    fakeWindow.fire('mouseup');
    canvas.fire('mousedown', bidX, y);
    addWork(ladder);
    assert.ok(r.workColWidth > bidX, 'Work now covers the press');
    canvas.fire('mouseup', bidX, y);
    canvas.fire('click', bidX, y);
    fakeWindow.fire('mouseup', 2);
    fakeWindow.fire('pointerup', 2);
    assert.deepEqual(ladder.clicks, [], 'no cancel');
});

test('the function it returns takes its listeners off the window', () => {
    const before = fakeWindow.listeners.length;
    const ladder = makeLadder();
    assert.equal(fakeWindow.listeners.length, before + 3);
    ladder.undropClicks();
    assert.equal(fakeWindow.listeners.length, before);
});

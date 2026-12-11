// The ladder's column widths and font. slick-ladder draws in 14px monospace and keeps every column at
// least COL_WIDTH (66.7px) wide, so a ladder of small sizes is as wide as one of large sizes, and the
// library offers no way to change that. fitColumns() patches a ladder's renderer, the way ladder.js
// patches its centring, to draw in a chosen size and fit each column to its title and the widest text
// on screen. Columns that move as their text changes can move under a still pointer, so
// dropMovedClicks() keeps a click to the column it was pressed on. Both need the SlickLadder global
// (js/slick-ladder.js) loaded.

// Both sides of a cell's text together, in px.
export const CELL_PADDING = 10;

// Patches `renderer`, a new PriceLadder's, before its first book: PriceLadder makes a new renderer
// only when a column or the header is toggled on it, which the ladder window never does (it makes
// a new PriceLadder instead). The canvas follows the widths, so the ladder gets narrower too.
export function fitColumns(renderer, fontSize) {
    const font = `${fontSize}px monospace`;
    // A resize makes a new offscreen context and sets it up again: the font has to come back with it.
    const setup = renderer.setupContext.bind(renderer);
    renderer.setupContext = (ctx) => {
        setup(ctx);
        ctx.font = font;
    };

    // Cached like the library's, but holding the column width, not the text's.
    const widths = renderer.textWidths;
    widths.clear();
    const widthOf = (text) => {
        let width = widths.get(text);
        if (width === undefined) {
            if (widths.size >= 256) {
                widths.clear();
            }
            renderer.offscreenCtx.font = font;
            width = Math.ceil(renderer.offscreenCtx.measureText(text).width) + CELL_PADDING;
            widths.set(text, width);
        }
        return width;
    };
    renderer.columnWidthFor = widthOf;

    // Each column's narrowest, its title's.
    const qtyMin = Math.max(widthOf('Bid'), widthOf('Ask'));
    const priceMin = widthOf('Price');
    const workMin = widthOf('Work');
    const ltqMin = widthOf('LTQ');

    // The library measures the largest quantity, but a smaller one can have longer text: 1.2345 is
    // wider than 3. So every level on screen counts. The font is monospace, so the longest text is
    // the widest and only it is measured.
    renderer.calculateQuantityColumnWidth = () => {
        let longest = '';
        const take = (level) => {
            if (level.present) {
                const text = renderer.quantityText(level.quantity, level.numOrders, level.side);
                if (text.length > longest.length) {
                    longest = text;
                }
            }
        };
        for (const row of renderer.nextRows) {
            take(row.bid);
            take(row.ask);
            if (row.overlaps) {
                row.overlaps.forEach(take);
            }
        }
        return longest ? Math.max(qtyMin, widthOf(longest)) : qtyMin;
    };
    // With no price on screen the library answers COL_WIDTH. Every width widthOf gives is whole.
    const priceWidth = renderer.calculatePriceColumnWidth.bind(renderer);
    renderer.calculatePriceColumnWidth = () => {
        const width = priceWidth();
        return width === SlickLadder.COL_WIDTH ? priceMin : Math.max(priceMin, width);
    };
    // The library's starts both at COL_WIDTH, so it is done again from the titles' widths.
    renderer.calculateCellColumnWidths = () => {
        let work = workMin;
        let ltq = ltqMin;
        for (const row of renderer.nextRows) {
            if (row.workCount > 0) {
                work = Math.max(work, widthOf(renderer.workText(row.workQuantity, row.workCount)));
            }
            if (row.ltqQuantity > 0) {
                ltq = Math.max(ltq, widthOf(renderer.formatQuantity(row.ltqQuantity)));
            }
        }
        return [work, ltq];
    };

    // The empty ladder was drawn at COL_WIDTH in 14px before this: size it and draw it again. The
    // resize sets the font on the new offscreen context, and on the main one here.
    renderer.qtyColWidth = qtyMin;
    renderer.priceColWidth = priceMin;
    renderer.workColWidth = workMin;
    renderer.ltqColWidth = ltqMin;
    renderer.setupContext(renderer.ctx);
    renderer.resize(renderer.calculateCanvasWidth(), renderer.height);
}

// Firefox's MouseEvent.mozInputSource for a mouse event made up from each kind of pointer
const MOZ_SOURCE = { pen: 2, touch: 5 };

// Whether a mouse event could be one made up from a touch or pen of this type. Chrome reports that
// directly, and Firefox names the source. Safari reports neither, so there a mousedown counts only
// if no button but the left is held. A tap presses the left button alone. A mouse press gets past a
// lifted touch without a pointerdown only when another button is held.
function madeUpFrom(event, type) {
    if (event.sourceCapabilities) {
        return event.sourceCapabilities.firesTouchEvents;
    }
    if (event.mozInputSource !== undefined) {
        return event.mozInputSource === MOZ_SOURCE[type];
    }
    return (event.buttons & ~1) === 0;
}

// The library acts on the column under a click's release. A column that widens between the press
// and the release, as Work does when an order comes in at that price, can put another column under
// a pointer that never moved: a press on Bid would cancel the Work orders. Such a click is dropped.
// A middle click only re-centers, so it is left alone. Call it on a new PriceLadder.
//
// The press is the mousedown: every button sends one, even one pressed while another is held,
// which has no pointerdown. A tap's mousedown is made up after the finger lifts, so it would see
// the layout at the lift: a primary touch or pen keeps the column it went down on for that
// mousedown to take. Touch and pen each have a primary pointer, so each keeps its own, by pointer
// id. It hands it over only once lifted, and only to a mousedown the browser says it could have
// made up, the latest lifted first. A cancelled touch makes no mouse events, so it keeps nothing.
// The next primary of its own type replaces it. Any other press leaves one that is still down
// alone, but drops a lifted one: its mousedown would have come at once. Listening on the window
// sees all of those wherever they land.
// Returns the function that removes the window's listeners: call it when the ladder goes.
export function dropMovedClicks(ladder) {
    const { Middle } = SlickLadder.ClickButton;
    const canvas = ladder.canvas;
    const handler = ladder.interactionHandler;
    // Per button (left, middle, right): the column under its press, as laid out then, null for none
    const pressed = [null, null, null];
    // By pointer id, the primary touch and pen that went down on the ladder: { type, column, lifted },
    // lifted being 0 while down, then the order of the lifts
    const touches = new Map();
    let lifts = 0;
    const columnAt = (event) => ladder.renderer.screenXToColumn(event.clientX - canvas.getBoundingClientRect().left);
    const listeners = {
        pointerdown: (event) => {
            const primary = event.pointerType !== 'mouse' && event.isPrimary;
            for (const [id, touch] of touches) {
                if (touch.lifted || (primary && touch.type === event.pointerType)) {
                    touches.delete(id);
                }
            }
            if (primary && event.target === canvas) {
                touches.set(event.pointerId, { type: event.pointerType, column: columnAt(event), lifted: 0 });
            }
        },
        pointerup: (event) => {
            const touch = touches.get(event.pointerId);
            if (touch) {
                touch.lifted = ++lifts;
            }
        },
        pointercancel: (event) => touches.delete(event.pointerId),
    };
    for (const [type, listener] of Object.entries(listeners)) {
        window.addEventListener(type, listener, true);
    }
    canvas.addEventListener('mousedown', (event) => {
        if (event.button >= pressed.length) {
            return;
        }
        let tap = null;   // the id of the touch or pen this mousedown is made up from
        if (event.button === 0) {
            for (const [id, touch] of touches) {
                if (touch.lifted > (touches.get(tap)?.lifted ?? 0) && madeUpFrom(event, touch.type)) {
                    tap = id;
                }
            }
        }
        if (tap === null) {
            pressed[event.button] = columnAt(event);
        } else {
            pressed[0] = touches.get(tap).column;
            touches.delete(tap);
        }
    });
    const pressedOn = (column, button) => {
        const at = pressed[button];
        pressed[button] = null;
        return button === Middle || at === column;
    };

    // Returning true says the click was handled, so the library does nothing more with it.
    const levelClick = handler.onPriceClick;
    handler.onPriceClick = (price, side, button) => {
        const r = ladder.renderer;
        const column = side === SlickLadder.Side.BID ? r.getBidQtyColumn() : r.getAskQtyColumn();
        return pressedOn(column, button) ? levelClick(price, side, button) : true;
    };
    const workClick = handler.onWorkClick;
    handler.onWorkClick = (price, button) =>
        pressedOn(ladder.renderer.getWorkColumn(), button) ? workClick(price, button) : true;

    return () => {
        for (const [type, listener] of Object.entries(listeners)) {
            window.removeEventListener(type, listener, true);
        }
    };
}

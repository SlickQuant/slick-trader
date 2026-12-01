// Small hooks every view uses.
import { useEffect, useMemo, useRef, useState } from './html.js';

// Calls fn() every `ms` while mounted.
export function useInterval(fn, ms) {
    const latest = useRef(fn);
    latest.current = fn;
    useEffect(() => {
        const id = setInterval(() => latest.current(), ms);
        return () => clearInterval(id);
    }, [ms]);
}

// A function that calls fn() once, `ms` after the first of a burst of calls: a burst of order
// updates reloads the orders once.
export function useCoalesced(fn, ms) {
    const latest = useRef(fn);
    latest.current = fn;
    const timer = useRef(null);
    useEffect(() => () => clearTimeout(timer.current), []);
    return useMemo(() => () => {
        if (timer.current === null) {
            timer.current = setTimeout(() => {
                timer.current = null;
                latest.current();
            }, ms);
        }
    }, [ms]);
}

// One value shared by every view in this window: set() gives it to each that use()s it.
export function shared(value) {
    const listeners = new Set();
    return {
        set(next) {
            value = next;
            listeners.forEach(fn => fn(next));
        },
        use() {
            const [current, setCurrent] = useState(value);
            useEffect(() => {
                listeners.add(setCurrent);
                setCurrent(value);   // it may have come between the render and here
                return () => listeners.delete(setCurrent);
            }, []);
            return current;
        },
    };
}

// The window's title: the environment bar's prefix off production, then the view's own.
let titleBase = document.title;
let titlePrefix = '';
const applyTitle = () => { document.title = titlePrefix + titleBase; };

export function setTitle(title) {
    titleBase = title;
    applyTitle();
}

export function setTitlePrefix(prefix) {
    titlePrefix = prefix;
    applyTitle();
}

// Sets the title while mounted, and as it changes.
export function useTitle(title) {
    useEffect(() => setTitle(title), [title]);
}

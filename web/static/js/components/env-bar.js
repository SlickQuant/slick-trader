// A bar across the top of every window while the engine runs against anything but production: a
// simulator, or a venue's cert or new release environment. Venues don't say which one a session is
// on, so the config's top-level "environment" names it. A Sim whose slick-sim has live feeds is a Live
// Sim, or with pcap feeds a Historical Sim: the engine says so as it finds out. The window's title
// carries it too.
import { html, useEffect } from '../core/html.js';
import { useHealth } from '../core/health.js';
import { setTitlePrefix } from '../core/hooks.js';
import { useSim } from '../core/sim.js';

export function EnvBar() {
    const health = useHealth();
    const sim = useSim();
    // Only when the engine says so: nothing while it hasn't answered.
    const env = sim?.environment ?? (health?.production === false ? health.environment || '?' : '');
    useEffect(() => setTitlePrefix(env && `[${env}] `), [env]);
    if (!env) {
        return null;
    }
    const why = sim?.live_feeds.length ? 'slick-sim has live feeds'
        : sim?.pcap ? 'slick-sim has pcap feeds'
        : "set by the config's environment";
    return html`
        <div class="env-bar" role="status" title=${`Not production: ${why}`}>
            <strong>${env}</strong> environment
        </div>`;
}

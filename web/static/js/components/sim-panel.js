// In a Sim environment: the engine's link to slick-sim, the live feeds it has and, when it has pcap
// feeds, each one's status and the button that starts their replay once all are ready.
import { html, useEffect, useRef, useState } from '../core/html.js';
import { api } from '../core/api.js';
import { useWs } from '../core/connection.js';
import { notify } from '../core/notify.js';
import { useSim } from '../core/sim.js';

const LOG_LEVELS = { ERROR: 'error', UNKNOWN: 'warning', READY: 'success', REPLAYING: 'success' };

// "2026-11-06T14:00:00.000Z" as "2026-11-06 14:00:00", as slick-sim gives it in UTC.
const utc = (time) => time.replace('T', ' ').replace(/(\.\d+)?Z$/, '');

function FeedRow({ feed }) {
    const known = feed.state !== 'UNKNOWN';
    return html`
        <tr>
            <td class="mono">${feed.name}</td>
            <td><span class=${`status-badge feed-${feed.state.toLowerCase()}`}>${feed.state}</span></td>
            <td>${known && html`
                <div class="feed-progress">
                    <progress max="100" value=${feed.progress}></progress>
                    <span class="mono">${feed.progress.toFixed(1)}%</span>
                </div>`}</td>
            <td class="mono">${known && utc(feed.capture)}</td>
            <td class="mono">${known && html`${utc(feed.begin)} – ${utc(feed.end)}`}</td>
            <td class="num">${known && (feed.speed === '0' ? 'max' : `${feed.speed}x`)}</td>
            <td class="feed-message">${feed.message}</td>
        </tr>`;
}

export function SimPanel({ log }) {
    const sim = useSim();
    const [sending, setSending] = useState(false);
    const states = useRef(new Map());   // feed -> the state last logged

    useEffect(() => {
        for (const { name, state, message } of sim?.feeds ?? []) {
            if (states.current.get(name) !== state) {
                states.current.set(name, state);
                log(`slick-sim feed ${name}: ${state}${message && ` (${message})`}`, LOG_LEVELS[state] ?? 'info');
            }
        }
    }, [sim]);

    const failed = (message) => {
        log(`Replay failed to start: ${message}`, 'error');
        notify(`Replay failed to start: ${message}`, 'error');
    };
    useWs('sim_replay', ({ ok, message }) => (ok ? log('slick-sim started the replay', 'success') : failed(message)));

    if (!sim) {
        return null;
    }

    const start = async () => {
        setSending(true);
        try {
            await api.startReplay();
            log('Replay start sent to slick-sim', 'info');
        } catch (error) {
            failed(error.message);
        } finally {
            setSending(false);
        }
    };

    const { connected, pcap, feeds } = sim;
    const problem = !connected ? `Not connected to slick-sim at ${sim.address}, retrying…`
        : sim.error ? `slick-sim: ${sim.error}`
        : '';
    const note = problem || (sim.live_feeds.length ? `Live feeds: ${sim.live_feeds.join(', ')}`
        : !pcap ? 'No feeds: the books hold only the orders sent to slick-sim'
        : '');
    return html`
        <section class="panel">
            <div class="panel-header">
                <h3>Simulator</h3>
                <span class="connector" title=${connected ? 'Connected' : 'Disconnected'}>
                    <span class=${`dot ${connected ? 'connected' : 'disconnected'}`}></span>slick-sim ${connected && sim.version && html`
                        <span class="version" title="slick-sim version">v${sim.version}</span>`}
                    ${sim.address}
                </span>
                <span class="spacer"></span>
                ${pcap && sim.backtest && html`
                    <span class="muted" title="Starts the replay unpaced once every feed is ready">Backtest</span>`}
                ${pcap && html`
                    <span class="muted">${!problem && sim.start_blocked}</span>
                    <button class="btn btn-primary" disabled=${!sim.can_start || sending} onClick=${start}
                            title=${sim.start_blocked || 'Start the replay of every pcap feed'}>▶ Start replay</button>`}
            </div>
            ${note && html`<div class="panel-body muted">${note}</div>`}
            ${sim.backtest_note && html`<div class="panel-body muted">${sim.backtest_note}</div>`}
            ${feeds.length > 0 && html`
                <div class="table-wrap">
                    <table class="data-table">
                        <thead><tr>
                            <th>Feed</th><th>Status</th><th>Progress</th><th>Capture time (UTC)</th>
                            <th>Window (UTC)</th><th class="num">Speed</th><th>Message</th>
                        </tr></thead>
                        <tbody>${feeds.map(feed => html`<${FeedRow} key=${feed.name} feed=${feed} />`)}</tbody>
                    </table>
                </div>`}
        </section>`;
}

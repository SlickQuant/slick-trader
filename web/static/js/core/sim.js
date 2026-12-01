// slick-sim's state, as the engine sends it in a Sim environment: to each window as it connects,
// and on each change. Shared by every view in this window.
import { ws } from './connection.js';
import { shared } from './hooks.js';

const sim = shared(null);

// Another engine may answer a reconnect, one not in Sim, which sends none. Cleared at its welcome, just
// ahead of the state: clearing it on connect instead left the panel gone for a round trip.
ws.on('welcome', () => sim.set(null));
ws.on('sim_status', sim.set);

// { enabled, address, environment, connected, version, live_feeds: [name], pcap, can_start,
// start_blocked, starting, error, feeds: [{ name, state, progress, capture, begin, end, speed,
// message }] }, or null off Sim. `version` is slick-sim's, empty off the link or when it's too old to
// say. `feeds` are the pcap ones, and `pcap` whether it has any, known while disconnected too.
export const useSim = sim.use;

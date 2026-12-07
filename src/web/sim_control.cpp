#include <slick-trader/web/sim_control.hpp>
#include <slick/logger.hpp>   // before slick-socket's headers, which log through the LOG_ macros they find
#include <slick/socket/polled_tcp_client.h>
#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cstring>
#include <format>

namespace slick::trader {

namespace {

constexpr std::string_view TARGET = "pcap";
constexpr std::string_view FEED_PREFIX = "pcap/";
constexpr std::string_view LIVE_PREFIX = "live ";
constexpr std::string_view PCAP_PREFIX = "pcap ";
// How slick-sim refuses a command it doesn't have.
constexpr std::string_view NO_COMMAND = "unknown command";
// A backtest replays unpaced.
constexpr std::string_view BACKTEST_SPEED = "0";
// The first slick-sim whose `replay` takes a speed.
constexpr std::array<unsigned, 3> SPEED_VERSION{0, 10, 3};

// "major.minor.patch[-prerelease][+build]" as numbers. False when it isn't that. A prerelease is
// older than its release, and may not have what the release has.
bool parse_version(std::string_view text, std::array<unsigned, 3>& out, bool& prerelease) {
    prerelease = false;
    for (size_t i = 0; i < out.size(); ++i) {
        const char* const end = text.data() + text.size();
        const auto [next, error] = std::from_chars(text.data(), end, out[i]);
        if (error != std::errc()) {
            return false;
        }
        text.remove_prefix(static_cast<size_t>(next - text.data()));
        if (i + 1 < out.size()) {
            if (text.empty() || text.front() != '.') {
                return false;
            }
            text.remove_prefix(1);
        }
    }
    prerelease = text.starts_with('-');
    return text.empty() || prerelease || text.starts_with('+');
}

struct StateName {
    std::string_view name;
    SimFeedState state;
};
constexpr std::array STATES{
    StateName{"IDLE", SimFeedState::IDLE},
    StateName{"LOADING", SimFeedState::LOADING},
    StateName{"SYNCING", SimFeedState::SYNCING},
    StateName{"READY", SimFeedState::READY},
    StateName{"REPLAYING", SimFeedState::REPLAYING},
    StateName{"FINISHED", SimFeedState::FINISHED},
    StateName{"ERROR", SimFeedState::FAILED},
};

// Takes what is before `delimiter` off `text`, and the delimiter: all of it when there is none.
std::string_view take(std::string_view& text, std::string_view delimiter) {
    const size_t at = text.find(delimiter);
    const std::string_view taken = text.substr(0, at);
    text.remove_prefix(at == std::string_view::npos ? text.size() : at + delimiter.size());
    return taken;
}

// The state `answer` starts with, UNKNOWN when none.
SimFeedState leading_state(std::string_view answer) {
    const auto it = std::ranges::find(STATES, answer.substr(0, answer.find(' ')), &StateName::name);
    return it == STATES.end() ? SimFeedState::UNKNOWN : it->state;
}

// "12.3%" in permille.
uint32_t to_permille(std::string_view percent) {
    uint32_t whole = 0;
    uint32_t tenth = 0;
    const char* const end = percent.data() + percent.size();
    const auto [next, error] = std::from_chars(percent.data(), end, whole);
    if (error == std::errc() && next != end && *next == '.') {
        std::from_chars(next + 1, end, tenth);
    }
    return std::min(whole, 100u) * 10 + std::min(tenth, 9u);
}

// "<STATE> <pct>%, capture <t>, window <t>..<t>, speed <n>[ - <message>]" into `feed`.
void parse_answer(std::string_view answer, SimFeed& feed) {
    feed.state = leading_state(answer);
    if (feed.state == SimFeedState::UNKNOWN) {
        feed.message = answer;
        return;
    }
    take(answer, " ");
    feed.permille = to_permille(take(answer, ", capture "));
    feed.capture = take(answer, ", window ");
    feed.begin = take(answer, "..");
    feed.end = take(answer, ", speed ");
    feed.speed = take(answer, " - ");
    feed.message = answer;
}

// The length of the feed's name at the front of "<name>: <answer>". A name may hold a ": " of its
// own, so the one before a state wins. npos when there is none.
size_t name_length(std::string_view line) {
    const size_t first = line.find(": ");
    for (size_t at = first; at != std::string_view::npos; at = line.find(": ", at + 1)) {
        if (leading_state(line.substr(at + 2)) != SimFeedState::UNKNOWN) {
            return at;
        }
    }
    return first;
}

bool loaded(const SimFeed& feed) {
    return feed.state == SimFeedState::READY || feed.state == SimFeedState::REPLAYING ||
           feed.state == SimFeedState::FINISHED;
}

bool has_state(const std::vector<SimFeed>& feeds, SimFeedState state) {
    return std::ranges::find(feeds, state, &SimFeed::state) != feeds.end();
}

} // namespace

std::string_view to_string(SimFeedState state) noexcept {
    const auto it = std::ranges::find(STATES, state, &StateName::state);
    return it == STATES.end() ? "UNKNOWN" : it->name;
}

std::vector<SimFeed> parse_sim_feeds(std::string_view text) {
    std::vector<SimFeed> feeds;
    while (!text.empty()) {
        std::string_view line = take(text, "\n");
        if (!line.starts_with(FEED_PREFIX)) {
            continue;
        }
        line.remove_prefix(FEED_PREFIX.size());
        const size_t length = name_length(line);
        if (length == std::string_view::npos) {
            continue;
        }
        const std::string_view name = line.substr(0, length);
        const std::string_view answer = line.substr(length + 2);
        // A line break in what a feed said: slick-sim names the feed again on the next line.
        if (!feeds.empty() && feeds.back().name == name && leading_state(answer) == SimFeedState::UNKNOWN) {
            feeds.back().message += ' ';
            feeds.back().message += answer;
            continue;
        }
        SimFeed& feed = feeds.emplace_back();
        feed.name = name;
        parse_answer(answer, feed);
    }
    return feeds;
}

SimFeedList parse_sim_feed_list(std::string_view text) {
    SimFeedList list;
    while (!text.empty()) {
        std::string_view line = take(text, "\n");
        if (line.starts_with(PCAP_PREFIX)) {
            list.pcap = true;
        } else if (line.starts_with(LIVE_PREFIX)) {
            line.remove_prefix(LIVE_PREFIX.size());
            if (std::ranges::find(list.live, line) == list.live.end()) {   // an instance may have several
                list.live.emplace_back(line);
            }
        }
    }
    return list;
}

SimControl::Pending SimControl::send(uint8_t command, uint64_t now_ns, std::string_view arg) {
    if (++last_request_id_ == 0) {
        ++last_request_id_;   // 0 says none is pending
    }
    sim_cli::Request request{};
    request.header = {static_cast<uint16_t>(sizeof(request)), sim_cli::REQUEST};
    request.request_id = last_request_id_;
    request.command = command;
    if (command != sim_cli::LIST_FEEDS && command != sim_cli::GET_VERSION) {   // these have no target
        std::memcpy(request.target, TARGET.data(), TARGET.size());
    }
    if (!arg.empty()) {   // a default string_view has no data to copy
        std::memcpy(request.arg, arg.data(), std::min(arg.size(), sizeof(request.arg) - 1));   // NUL-terminated
    }
    transport_.send(reinterpret_cast<const uint8_t*>(&request), sizeof(request));
    return {last_request_id_, now_ns};
}

void SimControl::send_poll(uint64_t now_ns) {
    poll_command_ = !(listed_ && list_.pcap) ? sim_cli::LIST_FEEDS
                    : can_watch_             ? sim_cli::WATCH_STATUS
                                             : sim_cli::PCAP_STATUS;
    poll_ = send(poll_command_, now_ns);
    next_poll_ns_ = now_ns + POLL_NS;
}

void SimControl::on_connected(uint64_t now_ns) {
    held_ = false;
    version_unanswered_ = false;
    version_confirmed_ = false;
    version_request_ = send(sim_cli::GET_VERSION, now_ns);   // first, to be known once connected
    send_poll(now_ns);
}

size_t SimControl::on_data(const uint8_t* data, size_t size, uint64_t now_ns) {
    size_t used = 0;
    while (size - used >= sizeof(sim_cli::Reply)) {
        sim_cli::Reply reply;
        std::memcpy(&reply, data + used, sizeof(reply));
        const size_t length = reply.header.length;
        if (reply.header.type != sim_cli::REPLY || length < sizeof(reply)) {
            LOG_WARN("SimControl: malformed reply from slick-sim, reconnecting");
            transport_.close();
            return size;
        }
        if (size - used < length) {
            break;
        }
        const std::string_view text(reinterpret_cast<const char*>(data) + used + sizeof(reply),
                                    length - sizeof(reply));
        const bool ok = reply.status == sim_cli::STATUS_OK;
        if (poll_.is(reply.request_id)) {
            poll_ = {};
            if (poll_command_ == sim_cli::WATCH_STATUS && ok) {
                watch_id_ = reply.request_id;   // each change comes under it
            }
            on_poll(poll_command_, ok, text, now_ns);
        } else if (watch_id_ != 0 && reply.request_id == watch_id_) {
            on_poll(sim_cli::WATCH_STATUS, ok, text, now_ns);
        } else if (replay_.is(reply.request_id)) {
            replay_ = {};
            on_replay(ok, text, now_ns);
        } else if (version_request_.is(reply.request_id)) {
            version_request_ = {};
            version_confirmed_ = true;
            version_unanswered_ = false;   // a late one still counts
            version_ = ok ? text : std::string_view();
            changed_ = true;   // the backtest note turns on it, though the version may read the same
            auto_start(now_ns);
        }
        used += length;
    }
    return used;
}

void SimControl::on_timer(uint64_t now_ns) {
    if (poll_.expired(now_ns) || replay_.expired(now_ns)) {
        LOG_WARN("SimControl: no reply from slick-sim, reconnecting");
        transport_.close();
        return;
    }
    if (poll_.request_id == 0 && now_ns >= next_poll_ns_ && !settled()) {
        send_poll(now_ns);
    }
    if (!version_unanswered_ && version_request_.expired(now_ns)) {
        // The rest works without it, but a backtest can't know the speed would be taken: say so, once.
        // The request stays, so a late answer still confirms the version.
        LOG_WARN("SimControl: slick-sim did not answer its version");
        version_unanswered_ = true;
        changed_ = true;
        auto_start(now_ns);
    }
    if (starting_ && replay_.request_id == 0 && now_ns - started_ns_ >= STARTING_NS) {
        starting_ = false;
        changed_ = true;
        need_fresh_status_ = true;
    }
    // A refused start, say, and a watch that sends nothing while the feeds stay READY: look again, on
    // a status that came after the start, which may have left them.
    if (backtest_ && now_ns >= next_auto_ns_) {
        next_auto_ns_ = now_ns + POLL_NS;
        if (!need_fresh_status_) {
            auto_start(now_ns);
        } else if (poll_.request_id == 0 && connected_) {
            poll_command_ = sim_cli::PCAP_STATUS;
            poll_ = send(poll_command_, now_ns);
        }
    }
}

void SimControl::on_disconnected() {
    held_ = settled() && poll_.request_id == 0;
    if (replay_.request_id != 0) {
        replay_answer_ = ReplayAnswer{false, "the link to slick-sim dropped before it answered"};
    }
    poll_ = {};
    replay_ = {};
    version_request_ = {};
    watch_id_ = 0;
    can_watch_ = true;
    starting_ = false;
    need_fresh_status_ = false;   // the new connection's status is fresh
    listed_ = false;
    last_command_ = 0;
    last_text_.clear();
    if (!held_) {
        on_lost();
    }
}

void SimControl::on_lost() {
    if (connected_ || !version_.empty()) {
        changed_ = true;
    }
    held_ = false;
    connected_ = false;
    error_.clear();
    version_.clear();
    speed_warned_ = false;
    feeds_.clear();
}

void SimControl::on_poll(uint8_t command, bool ok, std::string_view text, uint64_t now_ns) {
    if (command == sim_cli::WATCH_STATUS && !ok && text.starts_with(NO_COMMAND)) {
        can_watch_ = false;   // too old to: asked each second instead
        send_poll(now_ns);
        return;
    }
    if (connected_ && command == last_command_ && ok == last_ok_ && text == last_text_ && !need_fresh_status_) {
        return;
    }
    changed_ = true;
    last_command_ = command;
    last_ok_ = ok;
    last_text_ = text;
    error_.clear();
    if (command == sim_cli::LIST_FEEDS) {
        on_list(ok, text, now_ns);
    } else {
        on_status(ok, text, now_ns);
    }
}

void SimControl::on_list(bool ok, std::string_view text, uint64_t now_ns) {
    // A failed list: this one's feeds aren't known, whatever the one before it had.
    list_ = ok ? parse_sim_feed_list(text) : SimFeedList{};
    if (!list_.pcap) {
        feeds_.clear();   // kept through a held link, which another slick-sim may have taken
    }
    if (!ok) {
        connected_ = true;
        listed_ = text.starts_with(NO_COMMAND);
        error_ = listed_ ? std::string_view("too old to list its feeds, update it") : text;
        return;
    }
    listed_ = true;
    if (list_.pcap) {
        send_poll(now_ns);   // connected with their status, rather than shown without it
    } else {
        connected_ = true;
    }
}

void SimControl::on_status(bool ok, std::string_view text, uint64_t now_ns) {
    connected_ = true;
    if (auto feeds = parse_sim_feeds(text); !feeds.empty()) {
        // Only a status that succeeded is current. A failed one lists feeds too, as UNKNOWN, one that
        // didn't answer in time, say: asked again.
        need_fresh_status_ = !ok;   // a failed one is no reason to start, and a quiet watch never replaces it
        status_ok_ = ok;
        feeds_ = std::move(feeds);
        // Only one that succeeded shows what the feeds did with the start.
        if (ok && !has_state(feeds_, SimFeedState::READY)) {
            starting_ = false;   // every feed took the start
        }
    } else {
        // Busy, say, which tells nothing of the feeds.
        status_ok_ = false;
        need_fresh_status_ = true;
        error_ = text.empty() ? std::string_view("slick-sim gave no status") : text;
    }
    auto_start(now_ns);
}

bool SimControl::speed_supported() const noexcept {
    std::array<unsigned, 3> version{};
    bool prerelease = false;
    // The version this connection gave: a held link keeps the last one, of a slick-sim that may be gone.
    return version_confirmed_ && parse_version(version_, version, prerelease) &&
           (version > SPEED_VERSION || (version == SPEED_VERSION && !prerelease));
}

std::string SimControl::backtest_note() const {
    if (!backtest_active() || !connected_) {
        return {};
    }
    if (version_unanswered_) {
        return "slick-sim did not answer its version, so a backtest can't tell it takes a speed";
    }
    if (version_request_.request_id != 0) {
        return {};   // still on its way
    }
    if (speed_supported()) {
        return {};
    }
    return version_.empty() ? "Backtest needs slick-sim 0.10.3 or later, update it"
                            : std::format("Backtest needs slick-sim 0.10.3 or later, it is {}", version_);
}

void SimControl::auto_start(uint64_t now_ns) {
    // An unpaced start only when every feed waits at READY: one already replaying is another run's.
    // Not on a status the retry doesn't trust: one from before a refused start, or a failed one.
    if (!backtest_active() || need_fresh_status_ || (version_request_.request_id != 0 && !version_unanswered_) ||
        feeds_.empty() ||
        !std::ranges::all_of(feeds_, [](const SimFeed& f) { return f.state == SimFeedState::READY; })) {
        return;
    }
    if (!speed_supported()) {
        if (!speed_warned_) {   // slick-sim would take the start and ignore the speed
            speed_warned_ = true;
            LOG_ERROR("SimControl: {}, no backtest started", backtest_note());
        }
        return;
    }
    if (start_replay(now_ns, BACKTEST_SPEED)) {
        LOG_INFO("SimControl: backtest, every feed is ready: starting the replay at speed {}", BACKTEST_SPEED);
    }
}

void SimControl::on_replay(bool ok, std::string_view text, uint64_t now_ns) {
    // None READY: a status has shown it already. Feeds from a failed status show nothing: starting
    // until one that succeeded says, or STARTING_NS.
    starting_ = ok && (!status_ok_ || has_state(feeds_, SimFeedState::READY));
    need_fresh_status_ = !ok;
    started_ns_ = now_ns;
    changed_ = true;
    next_poll_ns_ = now_ns;   // what it did shows at once
    replay_answer_ = ReplayAnswer{ok, std::string(text)};
    std::string line(text);
    std::ranges::replace(line, '\n', ';');
    if (ok) {
        LOG_INFO("SimControl: replay started: {}", line);
    } else {
        LOG_ERROR("SimControl: slick-sim refused the replay: {}", line);
    }
}

std::string SimControl::start_blocked() const {
    if (!connected_) {
        return "Not connected to slick-sim";
    }
    if (!error_.empty()) {
        return error_;
    }
    if (feeds_.empty()) {
        return list_.pcap ? "Waiting for the feeds' status" : "slick-sim has no pcap feed";
    }
    if (!status_fresh()) {
        // Held, or made again and not yet given the feeds' status, which may have changed meanwhile.
        return "Reconnecting to slick-sim";
    }
    if (starting_ || replay_.request_id != 0) {   // not again while the first one's answer is out
        return "Starting";
    }
    if (const auto failed = std::ranges::find(feeds_, SimFeedState::FAILED, &SimFeed::state); failed != feeds_.end()) {
        return failed->name + " is in ERROR";
    }
    if (const auto count = std::ranges::count_if(feeds_, loaded); static_cast<size_t>(count) != feeds_.size()) {
        return std::format("{} of {} feeds ready", count, feeds_.size());
    }
    if (!has_state(feeds_, SimFeedState::READY)) {
        return has_state(feeds_, SimFeedState::REPLAYING) ? "Replaying" : "Finished";
    }
    return {};
}

bool SimControl::start_replay(uint64_t now_ns, std::string_view speed) {
    if (!start_blocked().empty()) {
        return false;
    }
    replay_ = send(sim_cli::START_REPLAY, now_ns, speed);
    starting_ = true;
    changed_ = true;
    return true;
}

nlohmann::json SimControl::to_json() const {
    auto feeds = nlohmann::json::array();
    for (const auto& feed : feeds_) {
        feeds.push_back({
            {"name", feed.name},
            {"state", to_string(feed.state)},
            {"progress", feed.permille / 10.0},
            {"capture", feed.capture},
            {"begin", feed.begin},
            {"end", feed.end},
            {"speed", feed.speed},
            {"message", feed.message}
        });
    }
    const std::string blocked = start_blocked();
    return {
        {"connected", connected_},
        {"version", version_},
        {"live_feeds", list_.live},
        {"pcap", list_.pcap},
        {"can_start", blocked.empty()},
        {"start_blocked", blocked},
        {"starting", starting_},
        {"backtest", backtest_active()},
        {"backtest_note", backtest_note()},
        {"error", error_},
        {"feeds", std::move(feeds)}
    };
}

struct SimControlLink::Impl {
    using Client = slick::socket::PolledTCPClient;

    static constexpr uint64_t RECONNECT_NS = 5'000'000'000;

    static std::unique_ptr<Client> make_client(const SimControlConfig& config) {
        slick::socket::PolledTCPClientConfig tcp;
        tcp.server_address = config.addr;
        tcp.server_port = config.port;
        tcp.connection_timeout = std::chrono::milliseconds(3000);
        tcp.send_timeout = std::chrono::milliseconds(100);   // a wait here holds up the event loop
        return std::make_unique<Client>("SimControl", tcp);
    }

    explicit Impl(const SimControlConfig& config) : link(make_client(config), RECONNECT_NS) {}

    PolledLink<Client> link;
    SimControl control{link};
    std::array<uint8_t, 16384> buffer;
};

SimControlLink::SimControlLink(const SimControlConfig& config)
    : impl_(std::make_unique<Impl>(config))
    , address_(std::format("{}:{}", config.addr, config.port))
{
    impl_->control.set_backtest(config.backtest);
}

SimControlLink::~SimControlLink() = default;

void SimControlLink::service(uint64_t now_ns) {
    next_service_ns_ = now_ns + SERVICE_NS;
    auto& [link, control, buffer] = *impl_;
    const bool was_connected = link.connected();
    link.service(control, now_ns, buffer);
    if (control.held()) [[unlikely]] {
        if (was_connected) {
            link.connect_now();
        } else if (link.client().state() == Impl::Client::State::Disconnected) {
            control.on_lost();   // tried, and failed
        }
    }
}

void SimControlLink::disconnect() {
    impl_->link.disconnect();
    impl_->control.on_disconnected();
    impl_->control.on_lost();
}

SimControl& SimControlLink::control() noexcept { return impl_->control; }
const SimControl& SimControlLink::control() const noexcept { return impl_->control; }

} // namespace slick::trader

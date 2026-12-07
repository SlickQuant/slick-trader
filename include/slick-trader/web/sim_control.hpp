#pragma once

#include <slick-trader/brokers/common/polled_link.hpp>
#include <slick-trader/core/environment.hpp>
#include <nlohmann/json.hpp>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace slick::trader {

// slick-sim's CLI wire format (its docs/cli.md): packed, little-endian, `length` the whole message.
namespace sim_cli {

static_assert(std::endian::native == std::endian::little);

inline constexpr uint8_t REQUEST = 3;
inline constexpr uint8_t REPLY = 4;
inline constexpr uint8_t START_REPLAY = 7;
inline constexpr uint8_t PCAP_STATUS = 8;
inline constexpr uint8_t LIST_FEEDS = 9;
inline constexpr uint8_t GET_VERSION = 10;
inline constexpr uint8_t WATCH_STATUS = 11;   // PCAP_STATUS's answer, then again under its id on each change
inline constexpr uint8_t STATUS_OK = 0;

#pragma pack(push, 1)
struct Header {
    uint16_t length;
    uint8_t type;
};
struct Request {
    Header header;
    uint32_t request_id;   // echoed in the reply
    uint8_t command;
    uint8_t flag;
    char target[32];       // NUL-padded, as is arg
    char arg[64];
};
struct Reply {   // then UTF-8 text, a line per feed
    Header header;
    uint32_t request_id;
    uint8_t status;
};
#pragma pack(pop)

static_assert(sizeof(Header) == 3);
static_assert(sizeof(Request) == 105);
static_assert(sizeof(Reply) == 8);

} // namespace sim_cli

// A feed's state as slick-sim names it. FAILED is its ERROR, a macro of windows.h. UNKNOWN is a feed
// that gave none.
enum class SimFeedState : uint8_t { UNKNOWN, IDLE, LOADING, SYNCING, READY, REPLAYING, FINISHED, FAILED };

std::string_view to_string(SimFeedState state) noexcept;

// One pcap feed, as slick-sim's `status` reports it.
struct SimFeed {
    std::string name;       // "<venue>/<feed>"
    SimFeedState state{SimFeedState::UNKNOWN};
    uint32_t permille{0};   // through the window
    std::string capture;    // the capture time reached, and the window, UTC
    std::string begin;
    std::string end;
    std::string speed;
    std::string message;    // the reason in ERROR, or what it said instead of a state
};

// The feeds in the text of a `status` reply, one a line. A line that names no feed is skipped.
std::vector<SimFeed> parse_sim_feeds(std::string_view text);

// The feeds slick-sim runs, as its `feeds` lists them.
struct SimFeedList {
    std::vector<std::string> live;   // "<venue>[/<instance or feed>]", each once
    bool pcap{false};
};

// The text of a `feeds` reply. A line of neither kind is skipped.
SimFeedList parse_sim_feed_list(std::string_view text);

// The engine's end of slick-sim's CLI port, as PolledLink's session: asks its version and which feeds
// it runs, then watches the pcap feeds' status and starts their replay. slick-sim sends a watched
// status as it changes, so nothing more is asked unless the watch fails. With no pcap feed the feeds
// don't change while slick-sim is up, so nothing more is asked either. A slick-sim too old to watch
// (0.10.1 and before) gets asked for the status each POLL_NS.
// Single-threaded: the WebServer's event loop owns it.
class SimControl {
public:
    static constexpr uint64_t POLL_NS = 1'000'000'000;
    // slick-sim answers within 2 s, even when a feed doesn't.
    static constexpr uint64_t REPLY_TIMEOUT_NS = 5'000'000'000;
    // How long a start it took may go without showing before another may be sent.
    static constexpr uint64_t STARTING_NS = 5'000'000'000;

    struct ReplayAnswer {
        bool ok;
        std::string text;
    };

    explicit SimControl(ByteTransport& transport) : transport_(transport) {}

    // PolledLink's session.
    void on_connected(uint64_t now_ns);
    size_t on_data(const uint8_t* data, size_t size, uint64_t now_ns);
    void on_timer(uint64_t now_ns);
    void on_disconnected();
    bool ready_to_connect(uint64_t) const noexcept { return true; }

    // The link dropped with nothing left to ask, as slick-sim closes a silent one after its
    // cli.idle_timeout. SimControlLink makes it again at once, and shows the drop only if that fails.
    bool held() const noexcept { return held_; }
    // A held link couldn't be made again, or won't be.
    void on_lost();

    // slick-sim has answered on this connection what feeds it has, and their status when it has pcap
    // ones. Its version alone doesn't count. Kept while held().
    bool connected() const noexcept { return connected_; }
    // slick-sim's version on this connection, known by connected(). Empty from one too old to say
    // (0.10.0 and before).
    const std::string& version() const noexcept { return version_; }
    // What a Sim environment is with the feeds slick-sim runs, empty with none. Kept through a
    // dropped link, so the environment doesn't change with it.
    std::string_view environment() const noexcept {
        return !list_.live.empty() ? LIVE_SIM_ENVIRONMENT : list_.pcap ? HISTORICAL_SIM_ENVIRONMENT : std::string_view();
    }
    const SimFeedList& list() const noexcept { return list_; }
    // Its pcap feeds' status. Held through a drop, and until the link made again answers.
    const std::vector<SimFeed>& feeds() const noexcept { return feeds_; }

    // Why the replay can't be started now, empty when it can: every feed READY, or past it when one
    // was started on its own.
    std::string start_blocked() const;
    // Sends the start, at `speed` ("0" is unpaced) in place of the feeds' configured one when given.
    // False, sending nothing, while start_blocked().
    bool start_replay(uint64_t now_ns, std::string_view speed = {});

    // Backtest mode: in Historical Sim, starts the replay at speed 0 once every feed is READY (stricter
    // than start_blocked(), which also lets a manual start through while some feed replays), on a status
    // that came after any refused start, and when a start that never showed times out. Playback is one-shot, so a
    // new run is a fresh slick-sim session: its link drops and returns with the feeds at READY.
    // Needs slick-sim 0.10.3 or later, the first to take the speed: an older one would replay at the
    // configured speed, so none is started and backtest_note() says why.
    void set_backtest(bool on) noexcept { backtest_ = on; }
    bool backtest() const noexcept { return backtest_; }
    // Backtest mode is on and acts on this slick-sim: Historical Sim, whatever its version.
    bool backtest_active() const noexcept { return backtest_ && environment() == HISTORICAL_SIM_ENVIRONMENT; }
    // Why an active backtest can't start, empty when it can.
    std::string backtest_note() const;

    // Whether to_json() or environment() may have changed since the last call.
    bool take_changed() noexcept { return std::exchange(changed_, false); }
    // slick-sim's answer to a start, once.
    std::optional<ReplayAnswer> take_replay_answer() { return std::exchange(replay_answer_, std::nullopt); }

    nlohmann::json to_json() const;

private:
    struct Pending {
        uint32_t request_id{0};   // 0: none waits for its reply
        uint64_t sent_ns{0};

        bool is(uint32_t id) const noexcept { return request_id != 0 && request_id == id; }
        bool expired(uint64_t now_ns) const noexcept {
            return request_id != 0 && now_ns - sent_ns >= REPLY_TIMEOUT_NS;
        }
    };

    // Nothing is left to ask.
    bool settled() const noexcept { return listed_ && (!list_.pcap || watch_id_ != 0); }
    // Whether the status came on this connection. One kept through a held drop is stale until then.
    bool status_fresh() const noexcept {
        return last_command_ == sim_cli::WATCH_STATUS || last_command_ == sim_cli::PCAP_STATUS;
    }
    Pending send(uint8_t command, uint64_t now_ns, std::string_view arg = {});
    void auto_start(uint64_t now_ns);
    bool speed_supported() const noexcept;
    void send_poll(uint64_t now_ns);
    void on_poll(uint8_t command, bool ok, std::string_view text, uint64_t now_ns);
    void on_list(bool ok, std::string_view text, uint64_t now_ns);
    void on_status(bool ok, std::string_view text, uint64_t now_ns);
    void on_replay(bool ok, std::string_view text, uint64_t now_ns);

    ByteTransport& transport_;
    uint32_t last_request_id_{0};
    Pending poll_;
    uint8_t poll_command_{0};   // what poll_ asks
    uint8_t last_command_{0};   // and the last poll answered did
    uint32_t watch_id_{0};      // the watch slick-sim took on this connection, 0 for none
    bool can_watch_{true};      // false once this connection's slick-sim refused it
    Pending replay_;
    Pending version_request_;
    uint64_t next_poll_ns_{0};
    uint64_t started_ns_{0};
    uint64_t next_auto_ns_{0};   // the backtest's next look at whether a start is due, when no status comes
    bool starting_{false};
    bool backtest_{false};
    bool speed_warned_{false};
    bool status_ok_{true};   // the feeds_ came from a status that succeeded
    bool version_unanswered_{false};   // on this connection
    bool version_confirmed_{false};    // version_ is this connection's, not a held one's
    // A start was refused or never showed: the status on hand is what it was sent on, so another start
    // waits for one that came after.
    bool need_fresh_status_{false};
    bool connected_{false};
    bool listed_{false};   // the feeds, on this connection, or slick-sim can't
    bool held_{false};
    bool changed_{false};
    bool last_ok_{false};
    std::string last_text_;   // the last poll's reply: the same again changes nothing
    std::string error_;
    std::string version_;
    SimFeedList list_;
    std::vector<SimFeed> feeds_;
    std::optional<ReplayAnswer> replay_answer_;
};

// The connection SimControl talks over, kept up while serviced. Single-threaded, as it is.
class SimControlLink {
public:
    explicit SimControlLink(const SimControlConfig& config);
    ~SimControlLink();

    // Whether to call service() now, as every SERVICE_NS.
    bool due(uint64_t now_ns) const noexcept { return now_ns >= next_service_ns_; }
    // Connects, reads and polls.
    void service(uint64_t now_ns);
    void disconnect();

    SimControl& control() noexcept;
    const SimControl& control() const noexcept;
    const std::string& address() const noexcept { return address_; }

private:
    static constexpr uint64_t SERVICE_NS = 10'000'000;

    struct Impl;   // the socket, whose headers stay out of this one
    std::unique_ptr<Impl> impl_;
    std::string address_;   // "<addr>:<port>"
    uint64_t next_service_ns_{0};
};

} // namespace slick::trader

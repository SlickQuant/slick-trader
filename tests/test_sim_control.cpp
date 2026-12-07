// The engine's end of slick-sim's CLI port: what it asks, what it reads out of the answers, and when
// the replay may be started. Driven with a fake transport.

#include <gtest/gtest.h>
#include <slick-trader/web/sim_control.hpp>
#include <algorithm>
#include <cstring>
#include <string>
#include <vector>

using namespace slick::trader;

namespace {

constexpr uint8_t STATUS = 8;   // slick-sim's command codes, as its docs/cli.md has them
constexpr uint8_t REPLAY = 7;
constexpr uint8_t FEEDS = 9;
constexpr uint8_t VERSION = 10;
constexpr uint8_t WATCH = 11;
constexpr uint64_t SECOND = 1'000'000'000;

struct FakeTransport : ByteTransport {
    void send(const uint8_t* data, size_t size) override {
        sent.emplace_back(reinterpret_cast<const char*>(data), size);
    }
    void close() override { ++closes; }

    std::vector<std::string> sent;
    int closes = 0;
};

uint32_t request_id(const std::string& request) {
    uint32_t id = 0;
    std::memcpy(&id, request.data() + 3, sizeof(id));
    return id;
}

std::string reply(uint32_t id, bool ok, const std::string& text, uint8_t type = 4) {
    const size_t length = 8 + text.size();
    std::string out;
    out += static_cast<char>(length & 0xFF);
    out += static_cast<char>(length >> 8);
    out += static_cast<char>(type);
    for (int shift = 0; shift < 32; shift += 8) {
        out += static_cast<char>((id >> shift) & 0xFF);
    }
    out += static_cast<char>(ok ? 0 : 1);
    return out + text;
}

std::string feed(const std::string& name, const std::string& state, const std::string& message = "") {
    return "pcap/" + name + ": " + state +
           " 12.3%, capture 2026-11-06T00:37:00.000Z, window 2026-11-06T00:30:00.000Z..2026-11-06T01:30:00.000Z, speed 1" +
           (message.empty() ? "" : " - " + message);
}

// Connected, and slick-sim asked its version and what feeds it has, neither answered.
class SimControlListTest : public ::testing::Test {
protected:
    void SetUp() override { control_.on_connected(now_); }

    size_t receive(const std::string& bytes) {
        return control_.on_data(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), now_);
    }
    // Answers the last request sent.
    void answer(bool ok, const std::string& text) { receive(reply(request_id(transport_.sent.back()), ok, text)); }
    // Lets the next status go out, and answers it.
    void status(bool ok, const std::string& text) {
        now_ += SECOND;
        control_.on_timer(now_);
        ASSERT_EQ(transport_.sent.back()[7], STATUS);
        answer(ok, text);
    }
    int sent(uint8_t command) const {
        return static_cast<int>(std::ranges::count_if(transport_.sent, [&](const std::string& request) {
            return static_cast<uint8_t>(request[7]) == command;
        }));
    }

    uint64_t now_ = 100 * SECOND;
    FakeTransport transport_;
    SimControl control_{transport_};
};

// Settled, and dropped: slick-sim closes a connection that stays silent. That isn't shown unless the
// link fails to come back.
class SimControlSettledTest : public SimControlListTest {
protected:
    void SetUp() override {
        SimControlListTest::SetUp();
        version(true, "0.11.0");
        answer(true, "live coinbase");
        (void)control_.take_changed();
        control_.on_disconnected();
        EXPECT_FALSE(control_.take_changed());
        expect_held();
    }
    void expect_held() const {
        EXPECT_TRUE(control_.held());
        expect_connected();
    }
    void expect_connected() const {
        EXPECT_TRUE(control_.connected());
        EXPECT_EQ(control_.version(), "0.11.0");
        EXPECT_EQ(control_.start_blocked(), "slick-sim has no pcap feed");
    }
    void expect_lost() {
        EXPECT_FALSE(control_.held());
        EXPECT_FALSE(control_.connected());
        EXPECT_EQ(control_.version(), "");
        EXPECT_EQ(control_.environment(), "Live Sim");
        EXPECT_TRUE(control_.take_changed());
    }
    void reconnect() {
        control_.on_connected(now_);
        EXPECT_FALSE(control_.held());
        ASSERT_EQ(transport_.sent.back()[7], FEEDS);
    }
    // Answers the version, asked just before the list.
    void version(bool ok, const std::string& text) {
        receive(reply(request_id(*(transport_.sent.end() - 2)), ok, text));
    }
};

// It has a pcap feed and is too old to watch it, so the feed's first status is asked for and not yet
// answered.
class SimControlTest : public SimControlListTest {
protected:
    void SetUp() override {
        SimControlListTest::SetUp();
        answer(true, "pcap cme/310");
        ASSERT_EQ(transport_.sent.back()[7], WATCH);
        answer(false, "unknown command 11");
        ASSERT_EQ(transport_.sent.back()[7], STATUS);
        transport_.sent.erase(transport_.sent.begin(), transport_.sent.end() - 1);
        (void)control_.take_changed();
    }
};

// It has a pcap feed, whose watch is asked for and not yet answered.
class SimControlWatchTest : public SimControlListTest {
protected:
    void SetUp() override {
        SimControlListTest::SetUp();
        answer(true, "pcap cme/310");
        ASSERT_EQ(transport_.sent.back()[7], WATCH);
        watch_ = request_id(transport_.sent.back());
        (void)control_.take_changed();
    }
    // What slick-sim sends the watch: its answer, then each change.
    void push(bool ok, const std::string& text) { receive(reply(watch_, ok, text)); }

    uint32_t watch_ = 0;
};

// Historical Sim with a pcap feed, too old to watch, in backtest mode: the status asked is not yet answered.
class SimControlBacktestTest : public SimControlTest {
protected:
    void SetUp() override {
        SimControlTest::SetUp();
        version("0.11.0");
        control_.set_backtest(true);
    }
    // Answers the version, the first request sent on this connection: its id is 1.
    void version(const std::string& text) { receive(reply(1, true, text)); }
    // The arg of the last replay request sent.
    std::string replay_arg() const {
        const auto it = std::ranges::find_if(transport_.sent.rbegin(), transport_.sent.rend(), [](const std::string& r) {
            return static_cast<uint8_t>(r[7]) == REPLAY;
        });
        return it == transport_.sent.rend() ? "<none>" : std::string(it->c_str() + 41);
    }
};

// Backtest on a slick-sim that watches: no periodic poll runs, so a status is asked only when the retry
// logic needs one. The version is answered.
class SimControlWatchBacktestTest : public SimControlWatchTest {
protected:
    void SetUp() override {
        SimControlWatchTest::SetUp();
        receive(reply(1, true, "0.11.0"));   // the first request sent on this connection
        control_.set_backtest(true);
    }
    // The last request of `command` sent.
    const std::string& last(uint8_t command) const {
        return *std::ranges::find_if(transport_.sent.rbegin(), transport_.sent.rend(), [&](const std::string& r) {
            return static_cast<uint8_t>(r[7]) == command;
        });
    }
};

} // namespace

TEST_F(SimControlListTest, AsksItsVersionAndFeedsAsSoonAsItConnectsThenWatchesThePcapOnes) {
    ASSERT_EQ(transport_.sent.size(), 2u);
    answer(true, "pcap cme/310");
    ASSERT_EQ(transport_.sent.size(), 3u);
    for (const std::string& request : transport_.sent) {
        ASSERT_EQ(request.size(), 105u);
        EXPECT_EQ(static_cast<uint8_t>(request[0]), 105);   // length, little-endian
        EXPECT_EQ(request[1], 0);
        EXPECT_EQ(request[2], 3);   // CLI_REQUEST
        EXPECT_NE(request_id(request), 0u);
        EXPECT_EQ(request[8], 0);   // flag
        EXPECT_EQ(request.substr(41), std::string(64, '\0'));
    }
    EXPECT_EQ(transport_.sent[0][7], VERSION);
    EXPECT_EQ(transport_.sent[0].substr(9, 32), std::string(32, '\0'));
    EXPECT_EQ(transport_.sent[1][7], FEEDS);
    EXPECT_EQ(transport_.sent[1].substr(9, 32), std::string(32, '\0'));
    EXPECT_EQ(transport_.sent[2][7], WATCH);
    EXPECT_EQ(transport_.sent[2].substr(9, 32), std::string("pcap") + std::string(28, '\0'));
    EXPECT_NE(request_id(transport_.sent[0]), request_id(transport_.sent[1]));
    EXPECT_NE(request_id(transport_.sent[1]), request_id(transport_.sent[2]));
}

// Asked once a connection: the slick-sim that comes back may be another.
TEST_F(SimControlListTest, KnowsTheVersionOfTheOneConnected) {
    const auto version = [this](bool ok, const std::string& text) {
        receive(reply(request_id(*(transport_.sent.end() - 2)), ok, text));
    };
    EXPECT_EQ(control_.version(), "");
    version(true, "0.11.0");
    EXPECT_EQ(control_.version(), "0.11.0");
    EXPECT_FALSE(control_.connected());   // until it lists its feeds
    answer(true, "live coinbase");
    EXPECT_EQ(control_.to_json()["version"], "0.11.0");
    EXPECT_EQ(sent(VERSION), 1);

    control_.on_disconnected();
    control_.on_lost();
    EXPECT_EQ(control_.to_json()["version"], "");
    control_.on_connected(now_);
    EXPECT_EQ(sent(VERSION), 2);
    version(false, "unknown command 10");   // too old to say, which breaks nothing
    answer(true, "live coinbase");
    EXPECT_TRUE(control_.connected());
    EXPECT_EQ(control_.version(), "");
    EXPECT_EQ(control_.to_json()["error"], "");
}

// One that drops before it lists its feeds takes its version with it, and the windows hear.
TEST_F(SimControlListTest, AVersionLostBeforeTheListIsAChange) {
    receive(reply(request_id(transport_.sent.front()), true, "0.11.0"));
    EXPECT_TRUE(control_.take_changed());
    control_.on_disconnected();
    EXPECT_TRUE(control_.take_changed());
    EXPECT_EQ(control_.version(), "");
}

TEST_F(SimControlListTest, ReadsTheListOfFeeds) {
    const auto list = parse_sim_feed_list("live coinbase\nlive cme/a b\npcap ice/basildon\nlive coinbase\nnew thing\n\nlive");
    EXPECT_EQ(list.live, (std::vector<std::string>{"coinbase", "cme/a b"}));
    EXPECT_TRUE(list.pcap);
    const auto none = parse_sim_feed_list("");
    EXPECT_TRUE(none.live.empty());
    EXPECT_FALSE(none.pcap);
}

// What the environment becomes. Live wins, and a link that drops says nothing.
TEST_F(SimControlListTest, TheFeedsSayWhatASimIs) {
    EXPECT_EQ(control_.environment(), "");
    answer(true, "");
    EXPECT_TRUE(control_.connected());
    EXPECT_EQ(control_.environment(), "");
    EXPECT_EQ(control_.start_blocked(), "slick-sim has no pcap feed");
    const auto reconnect = [this](const std::string& feeds) {
        control_.on_disconnected();
        control_.on_lost();
        control_.on_connected(now_);
        ASSERT_EQ(transport_.sent.back()[7], FEEDS);
        answer(true, feeds);
    };
    reconnect("live coinbase");
    EXPECT_TRUE(control_.connected());
    EXPECT_EQ(control_.environment(), "Live Sim");
    reconnect("pcap cme/310");
    EXPECT_FALSE(control_.connected());   // until their status is in
    EXPECT_EQ(control_.environment(), "Historical Sim");
    answer(true, feed("cme/310", "READY"));
    EXPECT_TRUE(control_.connected());
    reconnect("pcap cme/310\nlive coinbase");
    EXPECT_EQ(control_.environment(), "Live Sim");
    answer(true, feed("cme/310", "READY"));
    EXPECT_EQ(control_.start_blocked(), "");

    control_.on_disconnected();
    control_.on_lost();   // and couldn't be made again
    EXPECT_EQ(control_.environment(), "Live Sim");
    EXPECT_FALSE(control_.connected());
    EXPECT_TRUE(control_.feeds().empty());
    EXPECT_EQ(control_.start_blocked(), "Not connected to slick-sim");
    control_.on_connected(now_);
    answer(true, "");
    EXPECT_EQ(control_.environment(), "");
}

// Every second's answer was the same, so it isn't asked again.
TEST_F(SimControlListTest, WithNoPcapFeedNothingMoreIsAsked) {
    for (const auto& [ok, text] : {std::pair{true, "live coinbase"}, {true, ""}, {false, "unknown command 9"}}) {
        SCOPED_TRACE(text);
        const size_t before = transport_.sent.size();
        answer(ok, text);
        for (int i = 0; i < 600; ++i) {
            now_ += SECOND;
            control_.on_timer(now_);
        }
        EXPECT_EQ(transport_.sent.size(), before);
        EXPECT_EQ(transport_.closes, 0);
        EXPECT_TRUE(control_.connected());
        control_.on_disconnected();
        control_.on_connected(now_);
    }
    EXPECT_EQ(sent(STATUS), 0);
}

// Refused for another reason, which may pass.
TEST_F(SimControlListTest, AListThatFailedIsAskedForAgain) {
    answer(false, "busy");
    EXPECT_EQ(control_.start_blocked(), "busy");
    now_ += SECOND;
    control_.on_timer(now_);
    EXPECT_EQ(sent(FEEDS), 2);
    control_.on_disconnected();
    EXPECT_FALSE(control_.held());
}

TEST_F(SimControlListTest, ALinkDroppedBeforeTheListIsLost) {
    receive(reply(request_id(transport_.sent.front()), true, "0.11.0"));
    (void)control_.take_changed();
    control_.on_disconnected();
    EXPECT_TRUE(control_.take_changed());
    EXPECT_EQ(control_.version(), "");
}

TEST_F(SimControlSettledTest, TheLinkComesBackUnseen) {
    for (int i = 0; i < 3; ++i) {
        reconnect();
        expect_connected();
        version(true, "0.11.0");
        answer(true, "live coinbase");
        expect_connected();
        now_ += 60 * SECOND;
        control_.on_timer(now_);
        control_.on_disconnected();
        expect_held();
    }
    EXPECT_EQ(sent(FEEDS), 4);
    EXPECT_EQ(sent(VERSION), 4);
}

TEST_F(SimControlSettledTest, AFailedTryLosesIt) {
    control_.on_lost();
    expect_lost();
    reconnect();
    EXPECT_FALSE(control_.connected());
    answer(true, "live coinbase");
    EXPECT_TRUE(control_.connected());
}

TEST_F(SimControlSettledTest, OneThatDropsAgainUnansweredIsLost) {
    reconnect();
    control_.on_disconnected();
    expect_lost();
}

// Another slick-sim may have taken its place.
TEST_F(SimControlSettledTest, WhatComesBackIsAskedAnew) {
    reconnect();
    version(false, "unknown command 10");
    EXPECT_EQ(control_.version(), "");
    answer(true, "");
    EXPECT_EQ(control_.environment(), "");
    control_.on_disconnected();
    EXPECT_TRUE(control_.connected());
    reconnect();
    answer(true, "");   // the same empty list, which still settles it
    now_ += SECOND;
    control_.on_timer(now_);
    EXPECT_EQ(sent(FEEDS), 3);
    control_.on_disconnected();
    reconnect();
    answer(true, "pcap cme/310");
    EXPECT_EQ(control_.environment(), "Historical Sim");
    EXPECT_EQ(control_.start_blocked(), "Waiting for the feeds' status");
    ASSERT_EQ(transport_.sent.back()[7], WATCH);
    answer(true, feed("cme/310", "READY"));
    EXPECT_EQ(control_.start_blocked(), "");
    control_.on_disconnected();   // watched, so nothing was left to ask
    EXPECT_TRUE(control_.held());
    EXPECT_TRUE(control_.connected());
}

TEST_F(SimControlListTest, ASlickSimThatCannotListItsFeedsSaysSo) {
    answer(true, "live coinbase");
    control_.on_disconnected();
    control_.on_connected(now_);
    EXPECT_EQ(control_.environment(), "Live Sim");   // until the one that came back answers
    answer(false, "unknown command 9");
    EXPECT_TRUE(control_.connected());
    EXPECT_EQ(control_.environment(), "");
    EXPECT_EQ(control_.start_blocked(), "too old to list its feeds, update it");
    control_.on_disconnected();
    EXPECT_EQ(control_.start_blocked(), "too old to list its feeds, update it");   // while it's made again
    control_.on_connected(now_);
    answer(true, "");
    EXPECT_EQ(control_.to_json()["error"], "");
}

TEST_F(SimControlTest, AsksOnceASecondAndNeverTwiceAtOnce) {
    control_.on_timer(now_ + SECOND);
    EXPECT_EQ(transport_.sent.size(), 1u);   // the first still waits
    answer(true, feed("cme/310", "READY"));
    control_.on_timer(now_ + SECOND - 1);
    EXPECT_EQ(transport_.sent.size(), 1u);
    control_.on_timer(now_ + SECOND);
    EXPECT_EQ(transport_.sent.size(), 2u);
    EXPECT_NE(request_id(transport_.sent[0]), request_id(transport_.sent[1]));
}

TEST_F(SimControlTest, ReadsEveryFieldOfAFeed) {
    EXPECT_FALSE(control_.connected());
    answer(true, feed("cme/224.0.31.1:14310", "LOADING"));
    EXPECT_TRUE(control_.connected());
    ASSERT_EQ(control_.feeds().size(), 1u);
    const SimFeed& f = control_.feeds()[0];
    EXPECT_EQ(f.name, "cme/224.0.31.1:14310");
    EXPECT_EQ(f.state, SimFeedState::LOADING);
    EXPECT_EQ(f.permille, 123u);
    EXPECT_EQ(f.capture, "2026-11-06T00:37:00.000Z");
    EXPECT_EQ(f.begin, "2026-11-06T00:30:00.000Z");
    EXPECT_EQ(f.end, "2026-11-06T01:30:00.000Z");
    EXPECT_EQ(f.speed, "1");
    EXPECT_EQ(f.message, "");
}

TEST_F(SimControlTest, KnowsEveryState) {
    for (const char* state : {"IDLE", "LOADING", "SYNCING", "READY", "REPLAYING", "FINISHED", "ERROR"}) {
        const auto feeds = parse_sim_feeds(feed("cme/310", state));
        ASSERT_EQ(feeds.size(), 1u);
        EXPECT_EQ(to_string(feeds[0].state), state);
    }
}

TEST_F(SimControlTest, ReadsTheMessageAFeedInErrorGives) {
    const auto feeds = parse_sim_feeds(feed("cme/310", "ERROR", "cannot open a - b: no such file") + "\npcap/cme/310: second line\n" +
                                       feed("ice/silo: odd", "READY"));
    ASSERT_EQ(feeds.size(), 2u);
    EXPECT_EQ(feeds[0].state, SimFeedState::FAILED);
    EXPECT_EQ(feeds[0].message, "cannot open a - b: no such file second line");
    EXPECT_EQ(feeds[1].name, "ice/silo: odd");
    EXPECT_EQ(feeds[1].state, SimFeedState::READY);
}

// A feed whose thread didn't answer has no state: it blocks the start rather than going unseen.
TEST_F(SimControlTest, AFeedThatGaveNoStateBlocksTheStart) {
    answer(false, feed("cme/310", "READY") + "\npcap/ice/silo: no answer within 2000 ms");
    ASSERT_EQ(control_.feeds().size(), 2u);
    EXPECT_EQ(control_.feeds()[1].state, SimFeedState::UNKNOWN);
    EXPECT_EQ(control_.feeds()[1].message, "no answer within 2000 ms");
    EXPECT_EQ(control_.start_blocked(), "1 of 2 feeds ready");
}

TEST_F(SimControlTest, PutsTogetherRepliesThatCameInPieces) {
    const std::string whole = reply(request_id(transport_.sent[0]), true, feed("cme/310", "READY"));
    EXPECT_EQ(receive(whole.substr(0, 5)), 0u);
    EXPECT_EQ(receive(whole.substr(0, 40)), 0u);
    EXPECT_FALSE(control_.connected());
    // Whole, behind one to a request this never made, and ahead of the start of another.
    const std::string stray = reply(9999, true, "pcap/x/y: FINISHED 100.0%");
    EXPECT_EQ(receive(stray + whole + whole.substr(0, 9)), stray.size() + whole.size());
    ASSERT_EQ(control_.feeds().size(), 1u);
    EXPECT_EQ(control_.feeds()[0].name, "cme/310");
}

TEST_F(SimControlTest, ClosesOnAMalformedReply) {
    const uint32_t id = request_id(transport_.sent[0]);
    const std::string bad = reply(id, true, "text", 1);
    EXPECT_EQ(receive(bad), bad.size());
    EXPECT_EQ(transport_.closes, 1);
    EXPECT_EQ(receive(std::string("\x03\x00\x04", 3) + std::string(5, '\0')), 8u);   // shorter than its own header
    EXPECT_EQ(transport_.closes, 2);
    EXPECT_FALSE(control_.connected());
}

TEST_F(SimControlTest, ClosesWhenNoReplyComes) {
    control_.on_timer(now_ + SimControl::REPLY_TIMEOUT_NS - 1);
    EXPECT_EQ(transport_.closes, 0);
    control_.on_timer(now_ + SimControl::REPLY_TIMEOUT_NS);
    EXPECT_EQ(transport_.closes, 1);
}

// A status that names no feed leaves those known.
TEST_F(SimControlTest, AStatusRefusedBlocksTheStart) {
    answer(true, feed("cme/310", "READY"));
    status(false, "'pcap' is busy");
    EXPECT_EQ(control_.environment(), "Historical Sim");
    EXPECT_EQ(control_.feeds().size(), 1u);
    EXPECT_EQ(control_.start_blocked(), "'pcap' is busy");
    status(true, feed("cme/310", "READY"));
    EXPECT_EQ(control_.start_blocked(), "");
}

TEST_F(SimControlTest, TheReplayCanStartOnceEveryFeedIsReady) {
    const auto blocked = [&](const std::vector<std::string>& states) {
        std::string text;
        for (size_t i = 0; i < states.size(); ++i) {
            text += (i ? "\n" : "") + feed("cme/" + std::to_string(i), states[i]);
        }
        status(true, text);
        return control_.start_blocked();
    };
    answer(true, feed("cme/0", "IDLE"));
    EXPECT_EQ(blocked({"IDLE", "LOADING"}), "0 of 2 feeds ready");
    EXPECT_EQ(blocked({"READY", "SYNCING"}), "1 of 2 feeds ready");
    EXPECT_EQ(blocked({"READY", "ERROR"}), "cme/1 is in ERROR");
    EXPECT_EQ(blocked({"READY", "READY"}), "");
    // Some started on their own, as from slick-sim's CLI: the rest still can be.
    EXPECT_EQ(blocked({"READY", "REPLAYING", "FINISHED"}), "");
    EXPECT_EQ(blocked({"REPLAYING", "FINISHED"}), "Replaying");
    EXPECT_EQ(blocked({"FINISHED", "FINISHED"}), "Finished");
    EXPECT_FALSE(control_.start_replay(now_));
    EXPECT_EQ(sent(REPLAY), 0);
}

TEST_F(SimControlTest, AStartGoesOutOnceAndSlickSimsAnswerComesBack) {
    answer(true, feed("cme/310", "READY"));
    ASSERT_TRUE(control_.start_replay(now_));
    const std::string request = transport_.sent.back();
    EXPECT_EQ(request[7], REPLAY);
    EXPECT_EQ(request.substr(9, 4), "pcap");
    EXPECT_FALSE(control_.start_replay(now_));   // a double click
    EXPECT_EQ(control_.start_blocked(), "Starting");
    EXPECT_FALSE(control_.take_replay_answer());

    receive(reply(request_id(request), true, "pcap/cme/310: starting; READY 0.0%"));
    const auto result = control_.take_replay_answer();
    ASSERT_TRUE(result);
    EXPECT_TRUE(result->ok);
    EXPECT_EQ(result->text, "pcap/cme/310: starting; READY 0.0%");
    EXPECT_FALSE(control_.take_replay_answer());

    // The status right behind may not show it yet.
    control_.on_timer(now_);
    ASSERT_EQ(transport_.sent.back()[7], STATUS);
    answer(true, feed("cme/310", "READY"));
    EXPECT_FALSE(control_.start_replay(now_));
    status(true, feed("cme/310", "REPLAYING"));
    EXPECT_EQ(control_.start_blocked(), "Replaying");
    EXPECT_EQ(sent(REPLAY), 1);
}

TEST_F(SimControlTest, AStartRefusedOrThatNeverShowsCanBeSentAgain) {
    answer(true, feed("cme/310", "READY"));
    ASSERT_TRUE(control_.start_replay(now_));
    answer(false, "'pcap' is busy");
    const auto result = control_.take_replay_answer();
    ASSERT_TRUE(result);
    EXPECT_FALSE(result->ok);
    ASSERT_TRUE(control_.start_replay(now_));

    answer(true, "pcap/cme/310: starting; READY 0.0%");
    status(true, feed("cme/310", "READY"));
    EXPECT_EQ(control_.start_blocked(), "Starting");
    for (int i = 0; i < 5; ++i) {
        status(true, feed("cme/310", "READY"));
    }
    EXPECT_EQ(control_.start_blocked(), "");
}

// Started by someone else meanwhile, as a status that came ahead of the answer says: nothing is left to wait for.
TEST_F(SimControlTest, AStartWhoseFeedsAlreadyRanIsNotStarting) {
    answer(true, feed("cme/310", "READY"));
    now_ += SECOND;
    control_.on_timer(now_);
    const std::string poll = transport_.sent.back();
    ASSERT_EQ(poll[7], STATUS);
    ASSERT_TRUE(control_.start_replay(now_));
    receive(reply(request_id(poll), true, feed("cme/310", "FINISHED")));
    answer(true, "pcap/cme/310: already finished; FINISHED 100.0%");
    EXPECT_EQ(control_.start_blocked(), "Finished");
}

TEST_F(SimControlTest, AStartTheLinkDropsUnderFails) {
    answer(true, feed("cme/310", "READY"));
    ASSERT_TRUE(control_.start_replay(now_));
    control_.on_disconnected();
    const auto result = control_.take_replay_answer();
    ASSERT_TRUE(result);
    EXPECT_FALSE(result->ok);
    control_.on_connected(now_);
    answer(true, "pcap cme/310");
    answer(true, feed("cme/310", "READY"));
    EXPECT_EQ(control_.start_blocked(), "");
}

TEST_F(SimControlTest, OnlyAChangeIsReported) {
    EXPECT_FALSE(control_.take_changed());
    answer(true, feed("cme/310", "READY"));
    EXPECT_TRUE(control_.take_changed());
    EXPECT_FALSE(control_.take_changed());
    status(true, feed("cme/310", "READY"));
    EXPECT_FALSE(control_.take_changed());
    status(true, feed("cme/310", "REPLAYING"));
    EXPECT_TRUE(control_.take_changed());
    control_.on_disconnected();
    EXPECT_TRUE(control_.take_changed());
    control_.on_disconnected();
    EXPECT_FALSE(control_.take_changed());
}

// While watching it asks nothing and waits for no reply. Each change slick-sim sends is taken.
TEST_F(SimControlWatchTest, AsksNothingMoreAndTakesEachChange) {
    push(true, feed("cme/310", "LOADING"));
    EXPECT_TRUE(control_.connected());
    EXPECT_TRUE(control_.take_changed());
    const size_t before = transport_.sent.size();
    for (int i = 0; i < 600; ++i) {
        now_ += SECOND;
        control_.on_timer(now_);
    }
    EXPECT_EQ(transport_.sent.size(), before);
    EXPECT_EQ(transport_.closes, 0);

    push(true, feed("cme/310", "READY"));
    EXPECT_TRUE(control_.take_changed());
    ASSERT_EQ(control_.feeds().size(), 1u);
    EXPECT_EQ(control_.feeds()[0].state, SimFeedState::READY);
    EXPECT_EQ(control_.start_blocked(), "");
    push(true, feed("cme/310", "READY"));
    EXPECT_FALSE(control_.take_changed());
    EXPECT_EQ(sent(STATUS), 0);
}

TEST_F(SimControlWatchTest, AStartShowsInTheChangeThatFollows) {
    push(true, feed("cme/310", "READY"));
    ASSERT_TRUE(control_.start_replay(now_));
    answer(true, "pcap/cme/310: starting; READY 0.0%");
    EXPECT_EQ(control_.start_blocked(), "Starting");
    push(true, feed("cme/310", "REPLAYING"));
    EXPECT_EQ(control_.start_blocked(), "Replaying");
    now_ += 10 * SECOND;
    control_.on_timer(now_);
    EXPECT_EQ(sent(WATCH) + sent(STATUS), 1);
}

// A drop is held, with the feeds, until the link is made again or can't be. No start goes out meanwhile.
TEST_F(SimControlWatchTest, ADropKeepsTheFeedsWhileHeld) {
    push(true, feed("cme/310", "READY"));
    (void)control_.take_changed();
    control_.on_disconnected();
    EXPECT_TRUE(control_.held());
    EXPECT_FALSE(control_.take_changed());
    EXPECT_TRUE(control_.connected());
    EXPECT_EQ(control_.feeds().size(), 1u);
    EXPECT_EQ(control_.start_blocked(), "Reconnecting to slick-sim");
    EXPECT_FALSE(control_.start_replay(now_));

    control_.on_connected(now_);
    answer(true, "pcap cme/310");
    ASSERT_EQ(transport_.sent.back()[7], WATCH);
    EXPECT_EQ(control_.start_blocked(), "Reconnecting to slick-sim");
    answer(true, feed("cme/310", "REPLAYING"));
    EXPECT_EQ(control_.start_blocked(), "Replaying");

    // Another slick-sim, with no pcap feed, took its place.
    control_.on_disconnected();
    control_.on_connected(now_);
    answer(true, "live coinbase");
    EXPECT_TRUE(control_.feeds().empty());
    EXPECT_EQ(control_.start_blocked(), "slick-sim has no pcap feed");

    // One that can't be made again loses them.
    control_.on_disconnected();
    control_.on_connected(now_);
    answer(true, "pcap cme/310");
    answer(true, feed("cme/310", "READY"));
    control_.on_disconnected();
    control_.on_lost();
    EXPECT_FALSE(control_.connected());
    EXPECT_TRUE(control_.feeds().empty());
    EXPECT_TRUE(control_.take_changed());
}

// The feeds kept through a held drop belong to the old link. The one made again may hold other feeds,
// or the same ones loading again, so no start goes out until it answers with their status.
TEST_F(SimControlWatchTest, AStartWaitsForTheStatusOfTheLinkMadeAgain) {
    push(true, feed("cme/310", "READY"));
    control_.on_disconnected();
    control_.on_connected(now_);
    EXPECT_EQ(control_.start_blocked(), "Reconnecting to slick-sim");
    answer(true, "pcap cme/310");
    ASSERT_EQ(transport_.sent.back()[7], WATCH);
    EXPECT_EQ(control_.feeds()[0].state, SimFeedState::READY);
    EXPECT_FALSE(control_.start_replay(now_));
    answer(false, "'pcap' is busy");   // tells nothing of the feeds
    EXPECT_FALSE(control_.start_replay(now_));
    now_ += SECOND;
    control_.on_timer(now_);
    ASSERT_EQ(transport_.sent.back()[7], WATCH);
    answer(true, feed("cme/310", "LOADING"));
    EXPECT_EQ(control_.start_blocked(), "0 of 1 feeds ready");
    EXPECT_FALSE(control_.start_replay(now_));
    EXPECT_EQ(sent(REPLAY), 0);
    answer(true, feed("cme/310", "READY"));   // a change, under the new watch
    EXPECT_TRUE(control_.start_replay(now_));
}

// slick-sim keeps no watch whose answer failed, so it's asked for again.
TEST_F(SimControlWatchTest, AWatchThatFailedIsAskedForAgain) {
    push(false, feed("cme/310", "READY") + "\npcap/ice/silo: no answer within 2000 ms");
    EXPECT_EQ(control_.feeds().size(), 2u);
    EXPECT_EQ(control_.start_blocked(), "1 of 2 feeds ready");
    now_ += SECOND;
    control_.on_timer(now_);
    EXPECT_EQ(sent(WATCH), 2);
    EXPECT_EQ(transport_.sent.back()[7], WATCH);
    answer(true, feed("cme/310", "READY") + "\n" + feed("ice/silo", "READY"));
    EXPECT_EQ(control_.start_blocked(), "");
    push(false, "pcap/cme/310: no answer within 2000 ms");   // under the first: no longer its
    EXPECT_EQ(control_.start_blocked(), "");
}

// Too old to watch, it is asked each second, first straight away, and the refusal shows in no error.
// The one that reconnects may be newer.
TEST_F(SimControlWatchTest, ASlickSimTooOldToWatchIsAskedEachSecond) {
    answer(false, "unknown command 11");
    EXPECT_FALSE(control_.take_changed());
    ASSERT_EQ(transport_.sent.back()[7], STATUS);
    answer(true, feed("cme/310", "READY"));
    EXPECT_TRUE(control_.connected());
    EXPECT_EQ(control_.to_json()["error"], "");
    now_ += SECOND;
    control_.on_timer(now_);
    EXPECT_EQ(sent(STATUS), 2);
    control_.on_disconnected();
    control_.on_connected(now_);
    answer(true, "pcap cme/310");
    EXPECT_EQ(transport_.sent.back()[7], WATCH);
}

TEST_F(SimControlTest, AManualStartCarriesNoSpeed) {
    answer(true, feed("cme/310", "READY"));
    ASSERT_TRUE(control_.start_replay(now_));
    EXPECT_EQ(std::string(transport_.sent.back().c_str() + 41), "");
}

TEST_F(SimControlTest, ASpeedGoesInTheRequestsArg) {
    answer(true, feed("cme/310", "READY"));
    ASSERT_TRUE(control_.start_replay(now_, "10"));
    EXPECT_EQ(transport_.sent.back().size(), 105u);
    EXPECT_EQ(std::string(transport_.sent.back().c_str() + 41), "10");
}

TEST_F(SimControlTest, BacktestIsOffByDefault) {
    EXPECT_FALSE(control_.backtest());
    answer(true, feed("cme/310", "READY"));
    EXPECT_EQ(sent(REPLAY), 0);
}

TEST_F(SimControlBacktestTest, StartsUnpacedOnceEveryFeedIsReady) {
    status(true, feed("cme/0", "LOADING") + "\n" + feed("cme/1", "READY"));
    EXPECT_EQ(sent(REPLAY), 0);
    status(true, feed("cme/0", "SYNCING") + "\n" + feed("cme/1", "READY"));
    EXPECT_EQ(sent(REPLAY), 0);
    status(true, feed("cme/0", "READY") + "\n" + feed("cme/1", "READY"));
    ASSERT_EQ(sent(REPLAY), 1);
    EXPECT_EQ(replay_arg(), "0");
    EXPECT_EQ(transport_.sent.back().substr(9, 4), "pcap");
    EXPECT_EQ(control_.start_blocked(), "Starting");
    EXPECT_TRUE(control_.to_json()["backtest"]);
}

TEST_F(SimControlBacktestTest, GoesOutOnceWhileTheStartIsInFlight) {
    answer(true, feed("cme/310", "READY"));
    ASSERT_EQ(sent(REPLAY), 1);
    status(true, feed("cme/310", "READY 13%"));   // a change that still shows READY
    EXPECT_EQ(sent(REPLAY), 1);
    receive(reply(request_id(*std::ranges::find_if(transport_.sent.rbegin(), transport_.sent.rend(),
        [](const std::string& r) { return static_cast<uint8_t>(r[7]) == REPLAY; })), true, "pcap/cme/310: starting"));
    status(true, feed("cme/310", "REPLAYING"));
    EXPECT_EQ(sent(REPLAY), 1);
    status(true, feed("cme/310", "FINISHED"));
    EXPECT_EQ(sent(REPLAY), 1);
}

TEST_F(SimControlBacktestTest, DoesNotStartWithAFeedInError) {
    answer(true, feed("cme/0", "READY") + "\n" + feed("cme/1", "ERROR", "bad file"));
    EXPECT_EQ(sent(REPLAY), 0);
}

TEST_F(SimControlBacktestTest, AStartThatNeverShowsIsSentAgainAfterItsTimeout) {
    answer(true, feed("cme/310", "READY"));
    ASSERT_EQ(sent(REPLAY), 1);
    receive(reply(request_id(transport_.sent.back()), true, "ok"));
    now_ += SimControl::STARTING_NS;
    control_.on_timer(now_);
    EXPECT_EQ(sent(REPLAY), 1);   // asks the status again first
    ASSERT_EQ(transport_.sent.back()[7], STATUS);
    answer(true, feed("cme/310", "READY"));
    EXPECT_EQ(sent(REPLAY), 2);
}

// Playback is one-shot: another run is a fresh slick-sim, which the link finds by dropping and coming back.
TEST_F(SimControlBacktestTest, AFreshSlickSimSessionIsStartedAgain) {
    answer(true, feed("cme/310", "READY"));
    receive(reply(request_id(transport_.sent.back()), true, "ok"));
    status(true, feed("cme/310", "FINISHED"));
    EXPECT_EQ(sent(REPLAY), 1);
    control_.on_disconnected();
    control_.on_lost();
    control_.on_connected(now_);
    receive(reply(request_id(*(transport_.sent.end() - 2)), true, "0.11.0"));
    answer(true, "pcap cme/310");
    answer(true, feed("cme/310", "READY"));
    EXPECT_EQ(sent(REPLAY), 2);
}

// The refresh asked after a refusal may itself be refused: only a status with feeds counts.
TEST_F(SimControlBacktestTest, ABusyStatusRefreshIsAskedAgain) {
    answer(true, feed("cme/310", "READY"));
    receive(reply(request_id(transport_.sent.back()), false, "busy"));
    now_ += SECOND;
    control_.on_timer(now_);
    ASSERT_EQ(transport_.sent.back()[7], STATUS);
    answer(false, "'pcap' is busy");
    EXPECT_EQ(sent(REPLAY), 1);
    now_ += SECOND;
    control_.on_timer(now_);
    ASSERT_EQ(transport_.sent.back()[7], STATUS);   // asked again
    answer(true, feed("cme/310", "READY"));
    EXPECT_EQ(sent(REPLAY), 2);
}

// A failed status reply, even one naming a feed (one that didn't answer in time), is not a current
// status. With a watch nothing else asks, so the retry has to keep asking until a good one comes.
TEST_F(SimControlWatchBacktestTest, FailedStatusRepliesDoNotEndTheWaitForAFreshOne) {
    push(true, feed("cme/310", "READY"));
    ASSERT_EQ(sent(REPLAY), 1);
    receive(reply(request_id(last(REPLAY)), false, "busy"));
    for (const char* failure : {"'pcap' is busy", "pcap/cme/310: no answer within 2000 ms"}) {
        const int asked = sent(STATUS);
        now_ += SECOND;
        control_.on_timer(now_);
        ASSERT_EQ(sent(STATUS), asked + 1) << failure;
        answer(false, failure);
        EXPECT_EQ(sent(REPLAY), 1) << failure;
    }
    now_ += SECOND;
    control_.on_timer(now_);
    answer(true, feed("cme/310", "READY"));
    EXPECT_EQ(sent(REPLAY), 2);
}

// The note turns on the version reply, so one that reads the same as the held version still publishes.
TEST_F(SimControlWatchBacktestTest, EveryVersionReplyMarksTheLinkChanged) {
    push(true, feed("cme/310", "LOADING"));   // watched: settled, so the drop is held
    control_.on_disconnected();
    ASSERT_TRUE(control_.held());
    control_.on_connected(now_);
    ASSERT_EQ(control_.version(), "0.11.0");   // kept
    (void)control_.take_changed();
    receive(reply(request_id(*(transport_.sent.end() - 2)), true, "0.11.0"));   // the same again
    EXPECT_TRUE(control_.take_changed());
    EXPECT_EQ(control_.version(), "0.11.0");
}

// Before any start, a failed status is no reason to start either, even if its body reads all READY. A watch
// that stays quiet after it never replaces it, so a status is asked.
TEST_F(SimControlWatchBacktestTest, AFailedStatusIsNotStartedOnAndIsReplacedByAskingForOne) {
    push(true, feed("cme/310", "LOADING"));   // the watch is taken
    // A body that reads all READY, and one that names no feed.
    for (const std::string& failure : {feed("cme/310", "READY"), std::string("'pcap' is busy")}) {
        push(false, failure);
        EXPECT_EQ(sent(REPLAY), 0) << failure;
        const int asked = sent(STATUS);
        now_ += SECOND;
        control_.on_timer(now_);
        ASSERT_EQ(sent(STATUS), asked + 1) << failure;
        answer(false, failure);   // failing still: nothing starts, and it is asked again
        EXPECT_EQ(sent(REPLAY), 0) << failure;
        now_ += SECOND;
        control_.on_timer(now_);
        ASSERT_EQ(sent(STATUS), asked + 2) << failure;
        answer(true, "");   // not a status either
        EXPECT_EQ(sent(REPLAY), 0) << failure;
        now_ += SECOND;
        control_.on_timer(now_);
        ASSERT_EQ(sent(STATUS), asked + 3) << failure;
        answer(true, feed("cme/310", "LOADING"));
        EXPECT_EQ(sent(REPLAY), 0) << failure;
        push(true, feed("cme/310", "IDLE"));
    }
    push(true, feed("cme/310", "READY"));
    EXPECT_EQ(sent(REPLAY), 1);
}

// A failed status names a feed that didn't answer in time. It shows nothing of what the feeds did with the
// start, so it neither ends "starting" nor lets a second start go while the first one's answer is out.
TEST_F(SimControlWatchBacktestTest, AFailedStatusDoesNotLetASecondStartGoOut) {
    push(true, feed("cme/310", "READY"));
    ASSERT_EQ(sent(REPLAY), 1);
    push(false, "pcap/cme/310: no answer within 2000 ms");
    EXPECT_EQ(control_.start_blocked(), "Starting");
    push(true, feed("cme/310", "READY"));   // the status behind it may not show the start yet
    EXPECT_EQ(sent(REPLAY), 1);
    receive(reply(request_id(last(REPLAY)), true, "pcap/cme/310: starting"));
    EXPECT_EQ(sent(REPLAY), 1);
}

TEST_F(SimControlWatchBacktestTest, AFailedStatusThatLandsBeforeTheStartsAnswerKeepsItStarting) {
    push(true, feed("cme/310", "READY"));
    ASSERT_EQ(sent(REPLAY), 1);
    push(false, "pcap/cme/310: no answer within 2000 ms");
    receive(reply(request_id(last(REPLAY)), true, "pcap/cme/310: starting"));
    EXPECT_EQ(control_.start_blocked(), "Starting");
    push(true, feed("cme/310", "READY"));
    EXPECT_EQ(sent(REPLAY), 1);
}

TEST_F(SimControlBacktestTest, ALateVersionStillConfirmsItAfterTheTimeout) {
    control_.on_disconnected();
    control_.on_lost();
    control_.on_connected(now_);
    const uint32_t version_id = request_id(*(transport_.sent.end() - 2));
    answer(true, "pcap cme/310");
    answer(true, feed("cme/310", "READY"));
    now_ += SimControl::REPLY_TIMEOUT_NS;
    control_.on_timer(now_);
    EXPECT_NE(control_.backtest_note(), "");
    (void)control_.take_changed();
    now_ += 10 * SECOND;
    control_.on_timer(now_);
    EXPECT_FALSE(control_.take_changed());   // the timeout goes once
    EXPECT_EQ(transport_.closes, 0);
    receive(reply(version_id, true, "0.11.0"));
    EXPECT_EQ(control_.backtest_note(), "");
    EXPECT_EQ(sent(REPLAY), 1);
}

// Nothing starts on a status the retry doesn't trust, whatever else lands meanwhile.
TEST_F(SimControlWatchBacktestTest, NothingStartsOnAStatusBeforeTheFreshOne) {
    push(true, feed("cme/310", "READY"));
    receive(reply(request_id(last(REPLAY)), false, "busy"));
    ASSERT_EQ(sent(REPLAY), 1);
    push(false, feed("cme/310", "READY"));   // failed, though its body reads all READY
    EXPECT_EQ(sent(REPLAY), 1);
    now_ += SECOND;
    control_.on_timer(now_);
    answer(true, feed("cme/310", "READY"));
    EXPECT_EQ(sent(REPLAY), 2);
}

// A held link keeps the version of the slick-sim before it. That is not this connection's.
TEST_F(SimControlBacktestTest, AHeldVersionDoesNotAuthorizeAStartOnANewConnection) {
    control_.on_disconnected();
    control_.on_lost();
    control_.on_connected(now_);
    receive(reply(request_id(*(transport_.sent.end() - 2)), true, "0.11.0"));
    answer(true, "pcap cme/310");
    ASSERT_EQ(transport_.sent.back()[7], WATCH);
    answer(true, feed("cme/310", "LOADING"));   // watched: the link can be held
    control_.on_disconnected();
    ASSERT_TRUE(control_.held());
    control_.on_connected(now_);
    EXPECT_EQ(control_.version(), "0.11.0");   // kept, though it is not this connection's
    answer(true, "pcap cme/310");
    ASSERT_EQ(transport_.sent.back()[7], WATCH);
    answer(true, feed("cme/310", "READY"));
    now_ += SimControl::REPLY_TIMEOUT_NS;
    control_.on_timer(now_);   // the version never comes
    EXPECT_EQ(sent(REPLAY), 0);
    EXPECT_NE(control_.backtest_note().find("did not answer its version"), std::string::npos);
}

TEST_F(SimControlBacktestTest, ALiveSimIsNotBacktested) {
    control_.on_disconnected();
    control_.on_lost();
    control_.on_connected(now_);
    answer(true, "live coinbase\npcap cme/310");
    ASSERT_EQ(transport_.sent.back()[7], WATCH);
    answer(true, feed("cme/310", "READY"));
    EXPECT_EQ(control_.environment(), "Live Sim");
    EXPECT_EQ(sent(REPLAY), 0);
}

TEST_F(SimControlBacktestTest, AnOldSlickSimIsNotStartedAndSaysWhy) {
    for (const char* old : {"", "0.10.2", "0.9.9", "garbage", "0.10", "0.10.3-rc1", "0.10.3-beta.2", "0.10.3x"}) {
        control_.on_disconnected();
        control_.on_lost();
        control_.on_connected(now_);
        receive(reply(request_id(*(transport_.sent.end() - 2)), true, old));
        answer(true, "pcap cme/310");
        answer(true, feed("cme/310", "READY"));
        EXPECT_EQ(sent(REPLAY), 0) << old;
        EXPECT_NE(control_.backtest_note().find("0.10.3"), std::string::npos) << old;
        EXPECT_EQ(control_.start_blocked(), "") << old;   // the manual start is still there
        EXPECT_TRUE(control_.to_json()["backtest"]);
    }
    for (const char* good : {"0.10.3", "0.11.0", "1.0.0", "0.10.3+build5", "0.11.0-rc1"}) {
        control_.on_disconnected();
        control_.on_lost();
        control_.on_connected(now_);
        receive(reply(request_id(*(transport_.sent.end() - 2)), true, good));
        answer(true, "pcap cme/310");
        const int before = sent(REPLAY);
        answer(true, feed("cme/310", "READY"));
        EXPECT_EQ(sent(REPLAY), before + 1) << good;
        EXPECT_EQ(control_.backtest_note(), "") << good;
    }
}

TEST_F(SimControlBacktestTest, AVersionThatComesAfterTheFeedsStillStartsIt) {
    control_.on_disconnected();
    control_.on_lost();
    control_.on_connected(now_);
    const uint32_t version_id = request_id(*(transport_.sent.end() - 2));
    answer(true, "pcap cme/310");
    answer(true, feed("cme/310", "READY"));
    EXPECT_EQ(sent(REPLAY), 0);   // its version is not known yet
    receive(reply(version_id, true, "0.11.0"));
    EXPECT_EQ(sent(REPLAY), 1);
}

TEST_F(SimControlBacktestTest, DoesNotStartWhileAnotherFeedIsAlreadyReplaying) {
    answer(true, feed("cme/0", "READY") + "\n" + feed("cme/1", "REPLAYING"));
    EXPECT_EQ(sent(REPLAY), 0);
    EXPECT_EQ(control_.start_blocked(), "");   // a manual start of the rest is still allowed
    status(true, feed("cme/0", "READY") + "\n" + feed("cme/1", "FINISHED"));
    EXPECT_EQ(sent(REPLAY), 0);
}

// slick-sim's watch sends nothing while the feeds stay READY, so a refusal must not wait for a change.
// It isn't retried on the status that triggered it either, which may be out of date: a new one is asked.
TEST_F(SimControlBacktestTest, ARefusedStartIsRetriedOnAFreshStatus) {
    answer(true, feed("cme/310", "READY"));
    receive(reply(request_id(transport_.sent.back()), false, "busy"));
    ASSERT_EQ(sent(REPLAY), 1);
    EXPECT_FALSE(control_.take_replay_answer()->ok);
    for (int i = 0; i < 100; ++i) {   // ticks inside one second ask nothing
        now_ += SECOND / 100;
        control_.on_timer(now_);
    }
    EXPECT_EQ(sent(REPLAY), 1);   // not on the status it already had
    ASSERT_EQ(transport_.sent.back()[7], STATUS);
    answer(true, feed("cme/310", "READY"));   // the same, and now known to be current
    EXPECT_EQ(sent(REPLAY), 2);
}

TEST_F(SimControlBacktestTest, AStartIsNotRetriedOnceTheFreshStatusShowsTheFeedsLeftReady) {
    answer(true, feed("cme/310", "READY"));
    receive(reply(request_id(transport_.sent.back()), false, "busy"));
    now_ += SECOND;
    control_.on_timer(now_);
    ASSERT_EQ(transport_.sent.back()[7], STATUS);
    answer(true, feed("cme/310", "REPLAYING"));
    EXPECT_EQ(sent(REPLAY), 1);
}

TEST_F(SimControlBacktestTest, AnUnansweredVersionIsGivenUpOnAndSaidSo) {
    control_.on_disconnected();
    control_.on_lost();
    control_.on_connected(now_);
    answer(true, "pcap cme/310");
    answer(true, feed("cme/310", "READY"));
    EXPECT_EQ(control_.backtest_note(), "");   // still waiting for it
    now_ += SimControl::REPLY_TIMEOUT_NS;
    control_.on_timer(now_);
    EXPECT_NE(control_.backtest_note().find("did not answer its version"), std::string::npos);
    EXPECT_EQ(sent(REPLAY), 0);
    EXPECT_EQ(control_.start_blocked(), "");   // the manual start is still there
}

TEST_F(SimControlBacktestTest, TheBadgeShowsOnlyWhereItActs) {
    EXPECT_TRUE(control_.to_json()["backtest"]);
    control_.on_disconnected();
    control_.on_lost();
    control_.on_connected(now_);
    answer(true, "live coinbase\npcap cme/310");
    EXPECT_EQ(control_.environment(), "Live Sim");
    EXPECT_FALSE(control_.to_json()["backtest"]);
}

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

// Connected, and slick-sim not yet asked what feeds it has.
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

// It has a pcap feed, whose first status is asked for and not yet answered.
class SimControlTest : public SimControlListTest {
protected:
    void SetUp() override {
        SimControlListTest::SetUp();
        answer(true, "pcap cme/310");
        ASSERT_EQ(transport_.sent.back()[7], STATUS);
        transport_.sent.erase(transport_.sent.begin());
        (void)control_.take_changed();
    }
};

} // namespace

TEST_F(SimControlListTest, AsksWhichFeedsItHasAsSoonAsItConnectsThenForThePcapOnesStatus) {
    ASSERT_EQ(transport_.sent.size(), 1u);
    answer(true, "pcap cme/310");
    ASSERT_EQ(transport_.sent.size(), 2u);
    for (const std::string& request : transport_.sent) {
        ASSERT_EQ(request.size(), 105u);
        EXPECT_EQ(static_cast<uint8_t>(request[0]), 105);   // length, little-endian
        EXPECT_EQ(request[1], 0);
        EXPECT_EQ(request[2], 3);   // CLI_REQUEST
        EXPECT_NE(request_id(request), 0u);
        EXPECT_EQ(request[8], 0);   // flag
        EXPECT_EQ(request.substr(41), std::string(64, '\0'));
    }
    EXPECT_EQ(transport_.sent[0][7], FEEDS);
    EXPECT_EQ(transport_.sent[0].substr(9, 32), std::string(32, '\0'));
    EXPECT_EQ(transport_.sent[1][7], STATUS);
    EXPECT_EQ(transport_.sent[1].substr(9, 32), std::string("pcap") + std::string(28, '\0'));
    EXPECT_NE(request_id(transport_.sent[0]), request_id(transport_.sent[1]));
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
    EXPECT_EQ(control_.environment(), "Live Sim");
    EXPECT_FALSE(control_.connected());
    EXPECT_TRUE(control_.feeds().empty());
    EXPECT_EQ(control_.start_blocked(), "Not connected to slick-sim");
    control_.on_connected(now_);
    answer(true, "");
    EXPECT_EQ(control_.environment(), "");
}

// With no pcap feed, the list keeps the link checked, and what it says isn't new.
TEST_F(SimControlListTest, WithNoPcapFeedTheListIsAskedForAgain) {
    answer(true, "live coinbase");
    EXPECT_TRUE(control_.take_changed());
    for (int i = 0; i < 3; ++i) {
        now_ += SECOND;
        control_.on_timer(now_);
        ASSERT_EQ(transport_.sent.back()[7], FEEDS);
        answer(true, "live coinbase");
        EXPECT_FALSE(control_.take_changed());
    }
    EXPECT_EQ(sent(STATUS), 0);
    EXPECT_EQ(sent(FEEDS), 4);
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
    now_ += SECOND;
    control_.on_timer(now_);
    ASSERT_EQ(transport_.sent.back()[7], FEEDS);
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

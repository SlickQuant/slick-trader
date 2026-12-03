#pragma once

// slick-sim's CLI port, for tests of the engine's link to it: answers what the test set, on a thread
// of its own.

#include "raw_client.hpp"

#include <atomic>
#include <cstring>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

namespace slick::trader::test {

class FakeSim {
public:
    /// Listens on `port` of the loopback, and takes one connection at a time.
    explicit FakeSim(uint16_t port) {
        start_sockets();
        listener_ = ::socket(AF_INET, SOCK_STREAM, 0);
        const int on = 1;
        ::setsockopt(listener_, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&on), sizeof(on));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(port);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (::bind(listener_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0 && ::listen(listener_, 4) == 0) {
            thread_ = std::thread([this] { run(); });
        } else {
            ADD_FAILURE() << "FakeSim can't listen on port " << port;
        }
    }
    ~FakeSim() {
        stop_ = true;
        if (thread_.joinable()) {
            thread_.join();
        }
        close_socket(listener_);
    }
    FakeSim(const FakeSim&) = delete;
    FakeSim& operator=(const FakeSim&) = delete;

    /// What every status is answered with from now on, and sent to a watch. One that names a pcap feed
    /// puts one in the list of feeds for good.
    void set_status(bool ok, std::string text) {
        const std::lock_guard lock(mutex_);
        ok_ = ok;
        text_ = std::move(text);
        if (text_.find("pcap/") != std::string::npos) {
            set_listed(pcap_, true);
        }
    }
    /// The live feeds' lines in the list of feeds.
    void set_live(std::string lines) {
        const std::lock_guard lock(mutex_);
        set_listed(live_, std::move(lines));
    }
    /// Refuses the list of feeds, as a slick-sim without the command does.
    void set_too_old() {
        const std::lock_guard lock(mutex_);
        set_listed(too_old_, true);
    }
    /// Its version. Empty makes it refuse to say, as a slick-sim without the command does.
    void set_version(std::string version) {
        const std::lock_guard lock(mutex_);
        version_ = std::move(version);
    }
    /// Refuses to watch the status, as a slick-sim without the command does.
    void set_no_watch() {
        const std::lock_guard lock(mutex_);
        no_watch_ = true;
    }
    /// How many starts came. One makes every READY in the status REPLAYING.
    [[nodiscard]] int starts() const { return starts_; }
    [[nodiscard]] int statuses() const { return statuses_; }
    [[nodiscard]] int watches() const { return watches_; }
    /// How often it was asked what feeds it has, and how many connections came.
    [[nodiscard]] int lists() const { return lists_; }
    [[nodiscard]] int connections() const { return connections_; }
    /// Closes the connection there is, as slick-sim does with a silent one.
    void drop_client() { drop_ = true; }

private:
    static constexpr size_t REQUEST_SIZE = 105;

    // Sets one of the values the list of feeds is made of. A change closes the connection there is,
    // which was told the old one: another slick-sim has taken its place.
    template <typename T>
    void set_listed(T& value, T to) {
        if (value != to) {
            value = std::move(to);
            drop_ = listed_;
        }
    }

    static bool readable(socket_t fd) {
        pollfd p{};
        p.fd = fd;
        p.events = POLLIN;
        return poll_socket(p, 20) > 0;
    }

    void run() {
        while (!stop_) {
            if (!readable(listener_)) {
                continue;
            }
            const socket_t client = ::accept(listener_, nullptr, nullptr);
            if (client == NO_SOCKET) {
                continue;
            }
            suppress_sigpipe(client);   // the engine may close between a request and its reply
            ++connections_;
            {
                const std::lock_guard lock(mutex_);
                listed_ = false;
                watch_id_.clear();
                drop_ = false;   // meant for the one before
            }
            serve(client);
            close_socket(client);
        }
    }

    void serve(socket_t client) {
        std::string buffer;
        while (!stop_ && !drop_.exchange(false)) {
            if (const std::string change = watched(); !change.empty()) {
                ::send(client, change.data(), static_cast<int>(change.size()), SEND_FLAGS);
            }
            if (!readable(client)) {
                continue;
            }
            char chunk[1024];
            const auto n = ::recv(client, chunk, sizeof(chunk), 0);
            if (n <= 0) {
                return;
            }
            buffer.append(chunk, static_cast<size_t>(n));
            for (; buffer.size() >= REQUEST_SIZE; buffer.erase(0, REQUEST_SIZE)) {
                const std::string reply = answer(buffer);
                ::send(client, reply.data(), static_cast<int>(reply.size()), SEND_FLAGS);
            }
        }
    }

    std::string answer(const std::string& request) {
        const std::lock_guard lock(mutex_);
        std::string text = text_;
        bool ok = ok_;
        if (request[7] == 7) {   // replay
            ++starts_;
            ok = true;
            for (size_t at = 0; (at = text_.find("READY", at)) != std::string::npos;) {
                text_.replace(at, 5, "REPLAYING");
            }
        } else if (request[7] == 9) {   // feeds
            ++lists_;
            listed_ = true;
            ok = !too_old_;
            text = too_old_ ? "unknown command 9" : live_;
            if (ok && pcap_) {
                text += std::string(text.empty() ? "" : "\n") + "pcap cme/310";
            }
        } else if (request[7] == 10) {   // version
            ok = !version_.empty();
            text = ok ? version_ : "unknown command 10";
        } else if (request[7] == 11) {   // watch, kept when OK
            ++watches_;
            if (no_watch_) {
                ok = false;
                text = "unknown command 11";
            } else if (ok) {
                watch_id_ = request.substr(3, 4);
                watched_ok_ = ok;
                watched_text_ = text;
            }
        } else {
            ++statuses_;
        }
        return frame(request.substr(3, 4), ok, text);
    }

    // A watched status that changed, framed under the watch's id, or empty when it hasn't.
    std::string watched() {
        const std::lock_guard lock(mutex_);
        if (watch_id_.empty() || (ok_ == watched_ok_ && text_ == watched_text_)) {
            return {};
        }
        watched_ok_ = ok_;
        watched_text_ = text_;
        return frame(watch_id_, ok_, text_);
    }

    static std::string frame(const std::string& id, bool ok, const std::string& text) {
        const size_t length = 8 + text.size();
        std::string out{static_cast<char>(length & 0xFF), static_cast<char>(length >> 8), '\x04'};
        out += id;
        out += static_cast<char>(ok ? 0 : 1);
        return out + text;
    }

    socket_t listener_ = NO_SOCKET;
    std::thread thread_;
    std::atomic<bool> stop_{false};
    std::atomic<int> starts_{0};
    std::atomic<int> statuses_{0};
    std::atomic<int> watches_{0};
    std::atomic<int> lists_{0};
    std::atomic<int> connections_{0};
    std::atomic<bool> drop_{false};
    std::mutex mutex_;
    bool ok_ = false;
    std::string text_ = "unknown target 'pcap'; ask for the targets";
    std::string live_;
    bool pcap_ = false;
    bool too_old_ = false;
    bool listed_ = false;   // to the connection there is
    std::string version_;
    bool no_watch_ = false;
    std::string watch_id_;       // the connection's watch, empty for none
    bool watched_ok_ = false;
    std::string watched_text_;   // what it was last sent
};

} // namespace slick::trader::test

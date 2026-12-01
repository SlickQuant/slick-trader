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

    /// What every status is answered with from now on. One that names a pcap feed puts one in the
    /// list of feeds too.
    void set_status(bool ok, std::string text) {
        const std::lock_guard lock(mutex_);
        ok_ = ok;
        text_ = std::move(text);
    }
    /// The live feeds' lines in the list of feeds.
    void set_live(std::string lines) {
        const std::lock_guard lock(mutex_);
        live_ = std::move(lines);
    }
    /// Refuses the list of feeds, as a slick-sim without the command does.
    void set_too_old() {
        const std::lock_guard lock(mutex_);
        too_old_ = true;
    }
    /// How many starts came. One makes every READY in the status REPLAYING.
    [[nodiscard]] int starts() const { return starts_; }
    [[nodiscard]] int statuses() const { return statuses_; }

private:
    static constexpr size_t REQUEST_SIZE = 105;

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
            serve(client);
            close_socket(client);
        }
    }

    void serve(socket_t client) {
        std::string buffer;
        while (!stop_) {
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
            ok = !too_old_;
            text = too_old_ ? "unknown command 9" : live_;
            if (ok && text_.find("pcap/") != std::string::npos) {
                text += std::string(text.empty() ? "" : "\n") + "pcap cme/310";
            }
        } else {
            ++statuses_;
        }
        const size_t length = 8 + text.size();
        std::string out{static_cast<char>(length & 0xFF), static_cast<char>(length >> 8), '\x04'};
        out.append(request, 3, 4);   // the request id
        out += static_cast<char>(ok ? 0 : 1);
        return out + text;
    }

    socket_t listener_ = NO_SOCKET;
    std::thread thread_;
    std::atomic<bool> stop_{false};
    std::atomic<int> starts_{0};
    std::atomic<int> statuses_{0};
    std::mutex mutex_;
    bool ok_ = false;
    std::string text_ = "unknown target 'pcap'; ask for the targets";
    std::string live_;
    bool too_old_ = false;
};

} // namespace slick::trader::test

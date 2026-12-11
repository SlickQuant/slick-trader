#pragma once

#include <atomic>
#include <cstdint>

namespace slick::trader {

// Hands the newest T from one thread to another, wait-free on both sides. A reader that
// falls behind skips the values it missed. One writer and one reader.
//
// Three slots: the writer owns one, the reader owns one, and the third sits between them.
// Each side swaps its slot with the middle one by a single exchange.
template <typename T>
class TripleBuffer {
public:
    // Writer: the slot to fill, then publish().
    T& write_slot() noexcept { return slots_[back_]; }

    void publish() noexcept {
        const uint32_t previous = middle_.exchange(back_ | FRESH, std::memory_order_acq_rel);
        back_ = previous & INDEX;
    }

    // Reader: takes the newest published value, if there is one since the last call.
    bool update() noexcept {
        if (!(middle_.load(std::memory_order_relaxed) & FRESH)) {
            return false;
        }
        const uint32_t previous = middle_.exchange(front_, std::memory_order_acq_rel);
        front_ = previous & INDEX;
        return true;
    }

    const T& read_slot() const noexcept { return slots_[front_]; }

private:
    static constexpr uint32_t INDEX = 3;
    static constexpr uint32_t FRESH = 4;

    T slots_[3]{};
    alignas(64) std::atomic<uint32_t> middle_{1};
    alignas(64) uint32_t back_{0};     // writer's
    alignas(64) uint32_t front_{2};    // reader's
};

} // namespace slick::trader

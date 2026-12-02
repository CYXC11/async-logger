#include "tinylog/spsc_ring_buffer.h"

#include <atomic>
#include <cstddef>
#include <iostream>
#include <thread>
#include <utility>
#include <vector>

namespace {

struct MoveConstructOnly {
    explicit MoveConstructOnly(int value) noexcept : value(value) {}
    MoveConstructOnly(MoveConstructOnly&& other) noexcept
        : value(std::exchange(other.value, -1)) {}

    MoveConstructOnly(const MoveConstructOnly&) = delete;
    MoveConstructOnly& operator=(const MoveConstructOnly&) = delete;
    MoveConstructOnly& operator=(MoveConstructOnly&&) = delete;

    int value;
};

bool test_single_threaded() {
    constexpr int capacity = 4;
    constexpr int total = capacity * 5;
    tinylog::SpscRingBuffer<MoveConstructOnly, capacity> buffer;

    if (buffer.try_pop()) {
        std::cerr << "try_pop returned a value on a new queue\n";
        return false;
    }

    for (int i = 0; i < capacity; ++i) {
        if (!buffer.try_push(MoveConstructOnly{i})) {
            std::cerr << "try_push failed before reaching capacity: " << i << '\n';
            return false;
        }
    }

    MoveConstructOnly rejected{capacity};
    if (buffer.try_push(std::move(rejected))) {
        std::cerr << "try_push succeeded on a full queue\n";
        return false;
    }
    if (rejected.value != capacity) {
        std::cerr << "try_push moved the argument on a full queue\n";
        return false;
    }

    // Refill each freed slot for several wraps, then drain the queue.
    for (int expected = 0; expected < total; ++expected) {
        auto value = buffer.try_pop();
        if (!value) {
            std::cerr << "try_pop returned no value; expected " << expected << '\n';
            return false;
        }
        if (value->value != expected) {
            std::cerr << "FIFO: expected " << expected << ", got " << value->value << '\n';
            return false;
        }

        const int next = expected + capacity;
        if (next < total && !buffer.try_push(MoveConstructOnly{next})) {
            std::cerr << "try_push failed to reuse a freed slot: " << next << '\n';
            return false;
        }
    }

    if (buffer.try_pop()) {
        std::cerr << "try_pop returned a value after draining the queue\n";
        return false;
    }

    return true;
}

template <std::size_t Capacity>
bool test_concurrent() {
    constexpr int total = 100'000;
    tinylog::SpscRingBuffer<int, Capacity> buffer;
    std::atomic<bool> producer_done{false};
    int consumed = 0;
    bool fifo_ok = true;

    std::thread producer([&] {
        for (int value = 0; value < total; ++value) {
            while (!buffer.try_push(int{value})) {
                std::this_thread::yield();
            }
        }
        producer_done.store(true, std::memory_order_release);
    });

    std::thread consumer([&] {
        while (consumed < total) {
            auto value = buffer.try_pop();
            if (!value) {
                if (!producer_done.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                    continue;
                }
                // The final push may have raced with the first empty pop.
                value = buffer.try_pop();
                if (!value) {
                    break;
                }
            }

            if (fifo_ok && *value != consumed) {
                std::cerr << "Concurrent FIFO (capacity " << Capacity << "): expected "
                          << consumed << ", got " << *value << '\n';
                fifo_ok = false;
                // Keep draining so the producer can finish even after a mismatch.
            }
            ++consumed;
        }
    });

    producer.join();
    consumer.join();

    if (consumed != total) {
        std::cerr << "Concurrent drain (capacity " << Capacity << "): consumed "
                  << consumed << " of " << total << '\n';
        return false;
    }
    if (buffer.try_pop()) {
        std::cerr << "Queue not empty after concurrent drain (capacity " << Capacity << ")\n";
        return false;
    }
    return fifo_ok;
}

struct LifetimeTracked {
    explicit LifetimeTracked(int& alive) noexcept : alive(alive) { ++alive; }
    LifetimeTracked(LifetimeTracked&& other) noexcept : LifetimeTracked(other.alive) {}
    ~LifetimeTracked() { --alive; }

    // A moved-from instance remains live until its destructor runs.
    int& alive;
};

bool test_lifetime() {
    constexpr int capacity = 2;
    int alive = 0;
    {
        tinylog::SpscRingBuffer<LifetimeTracked, capacity> buffer;
        for (int i = 0; i < capacity * 4; ++i) {
            // Let the input temporary die before checking the live count.
            const bool pushed = buffer.try_push(LifetimeTracked{alive});
            if (!pushed || alive != 1) {
                std::cerr << "Expected one live object after push at iteration " << i
                          << ", got " << alive << '\n';
                return false;
            }
            {
                auto value = buffer.try_pop();
                // Only the returned object should be live, not its former slot.
                if (!value || alive != 1) {
                    std::cerr << "Expected only the popped object to be live at iteration "
                              << i << ", got " << alive << " live objects\n";
                    return false;
                }
            }
            if (alive != 0) {
                std::cerr << "Expected no live objects after releasing the popped value at iteration "
                          << i << ", got " << alive << '\n';
                return false;
            }
        }

        // Leave both slots occupied to exercise destruction of unread elements.
        for (int i = 1; i <= capacity; ++i) {
            const bool pushed = buffer.try_push(LifetimeTracked{alive});
            if (!pushed || alive != i) {
                std::cerr << "Expected " << i << " live objects before queue destruction, got "
                          << alive << '\n';
                return false;
            }
        }
    }
    if (alive != 0) {
        std::cerr << "Expected no live objects after queue destruction, got " << alive << '\n';
        return false;
    }
    return true;
}

bool test_pop_batch_single_threaded() {
    constexpr std::size_t capacity = 8;
    tinylog::SpscRingBuffer<MoveConstructOnly, capacity> buffer;
    std::vector<MoveConstructOnly> out;

    if (buffer.try_pop_batch(out, 4) != 0 || !out.empty()) {
        std::cerr << "try_pop_batch should return 0 on an empty queue\n";
        return false;
    }

    // Advance indices past a wrap boundary, then batch-pop across the wrap.
    int next_push = 0;
    int next_expected = 0;
    for (int i = 0; i < 6; ++i) {
        if (!buffer.try_push(MoveConstructOnly{next_push++})) {
            return false;
        }
    }

    if (buffer.try_pop_batch(out, 0) != 0 || !out.empty()) {
        std::cerr << "try_pop_batch(out, 0) should return 0\n";
        return false;
    }

    if (buffer.try_pop_batch(out, 4) != 4 || out.size() != 4) {
        std::cerr << "try_pop_batch should respect max_count=4\n";
        return false;
    }
    for (const auto& item : out) {
        if (item.value != next_expected++) {
            std::cerr << "Batch FIFO mismatch before wrap\n";
            return false;
        }
    }
    out.clear();

    // Fill 6 more so entries span across index 8 -> 0..3.
    for (int i = 0; i < 6; ++i) {
        if (!buffer.try_push(MoveConstructOnly{next_push++})) {
            return false;
        }
    }

    if (buffer.try_pop_batch(out, capacity) != capacity || out.size() != capacity) {
        std::cerr << "try_pop_batch across wrap should drain full capacity\n";
        return false;
    }
    for (const auto& item : out) {
        if (item.value != next_expected++) {
            std::cerr << "Batch FIFO mismatch across wrap\n";
            return false;
        }
    }

    if (buffer.try_pop()) {
        std::cerr << "Queue should be empty after draining full batch\n";
        return false;
    }
    return true;
}

template <std::size_t Capacity>
bool test_concurrent_batch() {
    constexpr int total = 100'000;
    tinylog::SpscRingBuffer<int, Capacity> buffer;
    std::atomic<bool> producer_done{false};
    int consumed = 0;
    bool fifo_ok = true;

    std::thread producer([&] {
        for (int value = 0; value < total; ++value) {
            while (!buffer.try_push(int{value})) {
                std::this_thread::yield();
            }
        }
        producer_done.store(true, std::memory_order_release);
    });

    std::thread consumer([&] {
        std::vector<int> batch;
        batch.reserve(Capacity);
        while (consumed < total) {
            std::size_t popped = buffer.try_pop_batch(batch, Capacity);
            if (popped == 0) {
                if (!producer_done.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                    continue;
                }
                popped = buffer.try_pop_batch(batch, Capacity);
                if (popped == 0) {
                    break;
                }
            }

            for (int value : batch) {
                if (fifo_ok && value != consumed) {
                    std::cerr << "Concurrent batch FIFO (capacity " << Capacity << "): expected "
                              << consumed << ", got " << value << '\n';
                    fifo_ok = false;
                }
                ++consumed;
            }
            batch.clear();
        }
    });

    producer.join();
    consumer.join();

    if (consumed != total || buffer.try_pop()) {
        std::cerr << "Concurrent batch drain mismatch (capacity " << Capacity << "): consumed "
                  << consumed << " of " << total << '\n';
        return false;
    }
    return fifo_ok;
}

} // namespace

int main() {
    if (!test_single_threaded()) {
        std::cerr << "Single-threaded test failed\n";
        return 1;
    }
    if (!test_concurrent<2>() || !test_concurrent<8>() || !test_lifetime()) {
        return 1;
    }
    if (!test_pop_batch_single_threaded() || !test_concurrent_batch<4>() ||
        !test_concurrent_batch<64>()) {
        return 1;
    }

    return 0;
}

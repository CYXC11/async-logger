#pragma once

#include <array>
#include <atomic>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

namespace tinylog {

/**
 * @brief Bounded single-producer, single-consumer ring buffer.
 *
 * Thread-safety contract:
 * - try_push() must be called by only one producer at a time.
 * - try_pop() must be called by only one consumer at a time.
 * - Producer and consumer may operate concurrently.
 * - Concurrent calls from the same side are not supported.
 *
 * Lifetime contract:
 * - All concurrent operations must finish before destruction.
 * - Callers must synchronize thread termination (e.g. join()).
 * - The queue need not be empty before destruction.
 *
 * Type requirements:
 * - T must be nothrow move constructible.
 * - T must be nothrow destructible.
 */
template <typename T, std::size_t Capacity>
class SpscRingBuffer {
public:
    // 编译期约束：容量必须 >= 2 且为 2 的幂
    // T 必须支持 noexcept 移动构造
    static_assert(Capacity >= 2 && (Capacity & (Capacity - 1)) == 0, "Capacity must be a power of 2 and >= 2");
    static_assert(std::is_nothrow_move_constructible_v<T>, "T must be nothrow move constructible");

    bool try_push(T&& value);
    std::optional<T> try_pop();
    std::size_t try_pop_batch(std::vector<T>& out, std::size_t max_count);

private:
    // 为了避免伪共享，使用 alignas(64) 对齐缓存行
    struct alignas(64) ConsumerState {
        std::atomic<std::uint64_t> read_index{0};
        std::uint64_t cached_write_index{0}; // 仅消费者读写，普通变量即可
    };

    struct alignas(64) ProducerState {
        std::atomic<std::uint64_t> write_index{0};
        std::uint64_t cached_read_index{0};  // 仅生产者读写，普通变量即可
    };

    ConsumerState consumer_;
    ProducerState producer_;

    // 预分配槽位
    std::array<std::optional<T>, Capacity> slots_;
};


template <typename T, std::size_t Capacity>
bool SpscRingBuffer<T, Capacity>::try_push(T&& value) {
    auto write_index = producer_.write_index.load(std::memory_order_relaxed);

    // 检查是否有空间,仅看似满时才跨核刷一次 read_index
    if (write_index - producer_.cached_read_index >= Capacity) {
        producer_.cached_read_index = consumer_.read_index.load(std::memory_order_acquire);
        if (write_index - producer_.cached_read_index >= Capacity) {
            return false;
        }
    }

    slots_[write_index & (Capacity - 1)].emplace(std::move(value));
    producer_.write_index.store(write_index + 1, std::memory_order_release);
    return true;
}

template <typename T, std::size_t Capacity>
std::optional<T> SpscRingBuffer<T, Capacity>::try_pop() {
    auto read_index = consumer_.read_index.load(std::memory_order_relaxed);

    // 检查是否有数据,仅看似空时才跨核刷一次 write_index
    if (read_index == consumer_.cached_write_index) {
        consumer_.cached_write_index = producer_.write_index.load(std::memory_order_acquire);
        if (read_index == consumer_.cached_write_index) {
            return std::nullopt;
        }
    }


    auto& slot = slots_[read_index & (Capacity - 1)];
    std::optional<T> result = std::move(slot);
    slot.reset();

    consumer_.read_index.store(read_index + 1, std::memory_order_release);
    return result;
}

template <typename T, std::size_t Capacity>
std::size_t SpscRingBuffer<T, Capacity>::try_pop_batch(std::vector<T>& out, std::size_t max_count) {
    if (max_count == 0) {
        return 0;
    }

    auto read_index = consumer_.read_index.load(std::memory_order_relaxed);
    auto available = consumer_.cached_write_index - read_index;

    if (available < max_count) {
        consumer_.cached_write_index = producer_.write_index.load(std::memory_order_acquire);
        available = consumer_.cached_write_index - read_index;
        if (available == 0) {
            return 0;
        }
    }

    std::size_t count = std::min<std::uint64_t>(available, max_count);
    out.reserve(out.size() + count); // 预留空间，避免多次分配
    for (std::size_t i = 0; i < count; ++i) {
        auto& slot = slots_[(read_index + i) & (Capacity - 1)];
        out.emplace_back(std::move(*slot));
        slot.reset();
    }

    // 整批只做 1 次 release 归还全部槽位！
    consumer_.read_index.store(read_index + count, std::memory_order_release);
    return count;
}

} // namespace tinylog
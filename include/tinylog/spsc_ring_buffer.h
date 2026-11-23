#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <type_traits>
#include <utility>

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

private:
    // 为了避免伪共享，使用 alignas(64) 对齐缓存行
    struct alignas(64) PaddedIndex {
        std::atomic<std::uint64_t> value{0};
    };

    // 预分配槽位
    std::array<std::optional<T>, Capacity> slots_;

    // 生产者、消费者各自维护一个原子索引
    // 两个索引分离缓存行
    PaddedIndex read_index_;
    PaddedIndex write_index_;
};


template <typename T, std::size_t Capacity>
bool SpscRingBuffer<T, Capacity>::try_push(T&& value) {
    auto write_index = write_index_.value.load(std::memory_order_relaxed);
    auto read_index = read_index_.value.load(std::memory_order_acquire);

    // 检查是否有空间
    if (write_index - read_index >= Capacity) {
        return false;
    }

    slots_[write_index & (Capacity - 1)].emplace(std::move(value));
    write_index_.value.store(write_index + 1, std::memory_order_release);
    return true;
}

template <typename T, std::size_t Capacity>
std::optional<T> SpscRingBuffer<T, Capacity>::try_pop() {
    auto read_index = read_index_.value.load(std::memory_order_relaxed);
    auto write_index = write_index_.value.load(std::memory_order_acquire);

    if (read_index == write_index) {
        return std::nullopt;
    }

    auto& slot = slots_[read_index & (Capacity - 1)];
    std::optional<T> result = std::move(slot);
    slot.reset();

    read_index_.value.store(read_index + 1, std::memory_order_release);
    return result;
}

} // namespace tinylog
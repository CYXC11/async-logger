#pragma once

#include "tinylog/logger.h"
#include "tinylog/spsc_ring_buffer.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <variant>

namespace tinylog {

/**
 * @brief Single-producer, single-consumer asynchronous logger.
 *
 * Thread-safety contract (V2.0-03):
 * - log() and flush() must be called by only one producer thread at a time.
 * - shutdown() must not be called concurrently with log(), flush(), or another shutdown().
 * - Callers must stop and synchronize producer activity before calling shutdown().
 */
class SpscAsyncLogger {
public:
    explicit SpscAsyncLogger(const std::filesystem::path& path);
    ~SpscAsyncLogger();

    SpscAsyncLogger(const SpscAsyncLogger&) = delete;
    SpscAsyncLogger& operator=(const SpscAsyncLogger&) = delete;

    void log(Level level, std::string_view message);
    void flush();
    void shutdown();

private:
    struct LogEntry {
        Level level;
        std::string message;
    };

    struct FlushState {
        std::promise<void> completion;
        bool completed = false;
    };

    struct FlushRequest {
        std::shared_ptr<FlushState> state;
    };

    using Task = std::variant<LogEntry, FlushRequest>;

    struct alignas(64) WakeChannel {
        std::atomic<std::uint32_t> epoch{0};
        std::atomic<bool> sleeping{false};
    };

    struct alignas(64) SpaceChannel {
        std::atomic<std::uint32_t> epoch{0};
        std::atomic<bool> waiting{false};
    };

    static constexpr std::size_t kCapacity = 1024;

    void notify_worker_if_sleeping();
    void notify_producer_if_waiting();
    void process_task(Task& task);
    void worker_loop();

    SpscRingBuffer<Task, kCapacity> queue_;
    Logger sink_;

    WakeChannel wake_;
    SpaceChannel space_;

    alignas(64) std::atomic<bool> stopping_{false};
    std::atomic<bool> worker_failed_{false};

    std::mutex flush_mutex_;
    bool flush_worker_failed_ = false;
    std::shared_ptr<FlushState> pending_flush_;

    // Keep worker_ last so all shared state is initialized before the thread starts.
    std::thread worker_;
};

} // namespace tinylog

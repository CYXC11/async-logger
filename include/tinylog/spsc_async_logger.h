#pragma once

#include "tinylog/logger.h"
#include "tinylog/spsc_ring_buffer.h"

#include <atomic>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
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
 * Thread-safety contract (V2.0-04):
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
        static constexpr std::size_t kInlineCapacity = 128;

        Level level;
        std::size_t inline_size{0};
        std::array<char, kInlineCapacity> inline_buf;
        std::string overflow;

        LogEntry(Level lvl, std::string_view msg) : level(lvl) {
            if (msg.size() <= kInlineCapacity) {
                inline_size = msg.size();
                if (inline_size > 0) {
                    std::memcpy(inline_buf.data(), msg.data(), inline_size);
                }
            } else {
                overflow.assign(msg.data(), msg.size());
            }
        }


        LogEntry(LogEntry&& other) noexcept : level(other.level),
                                              inline_size(other.inline_size),
                                              overflow(std::move(other.overflow)) {
            if (inline_size > 0) {
                std::memcpy(inline_buf.data(), other.inline_buf.data(), inline_size);
                other.inline_size = 0;
            }
        }
        LogEntry(const LogEntry&) = delete;
        LogEntry& operator=(const LogEntry&) = delete;
        LogEntry& operator=(LogEntry&&) = delete;

        std::string_view view() const noexcept {
            return overflow.empty()
                       ? std::string_view(inline_buf.data(), inline_size)
                       : std::string_view(overflow);
        }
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
    std::ofstream file_;
    std::string write_buffer_;

    static constexpr std::size_t kWriteBufferThreshold = 64 * 1024; // 64 KB

    void append_log(Level level, std::string_view message);
    void flush_write_buffer();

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
#include "tinylog/spsc_async_logger.h"

#ifdef TINYLOG_SPSC_TEST_HOOKS
#include "spsc_test_hooks.h"
#endif

#include <stdexcept>
#include <utility>
#include <vector>

namespace tinylog {

namespace {
std::string_view level_prefix(Level level) noexcept {
    switch (level) {
    case Level::Debug:
        return "[DEBUG] ";
    case Level::Info:
        return "[INFO] ";
    case Level::Warn:
        return "[WARN] ";
    case Level::Error:
        return "[ERROR] ";
    }
    return "[UNKNOWN] ";
}
}

SpscAsyncLogger::SpscAsyncLogger(const std::filesystem::path& path)
    : file_(path, std::ios::app | std::ios::binary) {
    // 启动后台 worker 线程
    if (!file_) {
        throw std::runtime_error("Failed to open log file: " + path.string());
    }
    write_buffer_.reserve(kWriteBufferThreshold + 4096); // 预留额外空间，避免频繁分配

    worker_ = std::thread(&SpscAsyncLogger::worker_loop, this);
}

SpscAsyncLogger::~SpscAsyncLogger() {
    // 排空并安全收尾（注意析构不能向外抛异常）
    try {
        shutdown();
    } catch (...) {
        // 忽略异常，确保析构函数不抛出异常
    }
}

void SpscAsyncLogger::log(Level level, std::string_view message) {
    Task task(std::in_place_type<LogEntry>, level, message);

    if (worker_failed_.load(std::memory_order::acquire)) {
        throw std::runtime_error("SpscAsyncLogger worker failed");
    }
    if (stopping_.load(std::memory_order::acquire)) {
        throw std::runtime_error("SpscAsyncLogger is stopping, cannot log new messages.");
    }

    if (queue_.try_push(std::move(task))) {
        // 成功入队，唤醒后台线程
        notify_worker_if_sleeping();
        return;
    }

    while (true) {
        // 存快照值，用于等待队列有空间或 worker 线程唤醒
        auto old = space_.epoch.load(std::memory_order_acquire);
        space_.waiting.store(true, std::memory_order_release);
        std::atomic_thread_fence(std::memory_order_seq_cst);

        if (worker_failed_.load(std::memory_order::acquire)) {
            space_.waiting.store(false, std::memory_order_release);
            throw std::runtime_error("SpscAsyncLogger worker failed");
        }
        if (stopping_.load(std::memory_order::acquire)) {
            space_.waiting.store(false, std::memory_order_release);
            throw std::runtime_error("SpscAsyncLogger is stopping, cannot log new messages.");
        }

        if (queue_.try_push(std::move(task))) {
            // 成功入队，唤醒后台线程
            space_.waiting.store(false, std::memory_order_release);
            notify_worker_if_sleeping();
            return;
        }

        // 如果队列满了，等待空位或故障唤醒后再重试
#ifdef TINYLOG_SPSC_TEST_HOOKS
        spsc_test::before_log_space_wait();
#endif
        space_.epoch.wait(old, std::memory_order_acquire);
        space_.waiting.store(false, std::memory_order_release);
    }
}

void SpscAsyncLogger::flush() {
    if (worker_failed_.load(std::memory_order::acquire)) {
        throw std::runtime_error("SpscAsyncLogger worker failed");
    }
    if (stopping_.load(std::memory_order_acquire)) {
        throw std::runtime_error("cannot flush while stopping.");
    }

    auto state = std::make_shared<FlushState>();
    auto future = state->completion.get_future();

    {
        std::lock_guard<std::mutex> lock(flush_mutex_);
        if (flush_worker_failed_) {
            throw std::runtime_error("SpscAsyncLogger flush worker failed");
        }
        pending_flush_ = state;
    }

    Task task = FlushRequest{.state = state};

    while (true) {
        // 存快照值，用于等待队列有空间或 worker 线程唤醒
        auto old = space_.epoch.load(std::memory_order_acquire);
        space_.waiting.store(true, std::memory_order_release);
        std::atomic_thread_fence(std::memory_order_seq_cst);

        if (worker_failed_.load(std::memory_order::acquire)) {
            {
                std::lock_guard<std::mutex> lock(flush_mutex_);
                if (pending_flush_ == state) {
                    pending_flush_.reset();
                }
            }
            space_.waiting.store(false, std::memory_order_release);

            throw std::runtime_error("SpscAsyncLogger worker failed");
        }
        if (stopping_.load(std::memory_order_acquire)) {
            {
                std::lock_guard<std::mutex> lock(flush_mutex_);
                if (pending_flush_ == state) {
                    pending_flush_.reset();
                }
            }
            space_.waiting.store(false, std::memory_order_release);
            throw std::runtime_error("cannot flush while stopping.");
        }

#ifdef TINYLOG_SPSC_TEST_HOOKS
        spsc_test::before_flush_try_push();
#endif
        if (queue_.try_push(std::move(task))) {
            // 成功入队，唤醒后台线程
            space_.waiting.store(false, std::memory_order_release);
            notify_worker_if_sleeping();
            break;
        }

        space_.epoch.wait(old, std::memory_order_acquire);
    }

    // 等待刷新完成
    future.get();
}

void SpscAsyncLogger::shutdown() {
    stopping_.store(true, std::memory_order_release);
    wake_.epoch.fetch_add(1, std::memory_order_release);
    wake_.epoch.notify_one();
#ifdef TINYLOG_SPSC_TEST_HOOKS
    spsc_test::after_shutdown_stopping_set();
#endif
    if (worker_.joinable()) {
        worker_.join();
    }

    if (worker_failed_.load(std::memory_order::acquire)) {
        throw std::runtime_error("SpscAsyncLogger worker failed during shutdown");
    }
}

void SpscAsyncLogger::notify_worker_if_sleeping() {
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (wake_.sleeping.load(std::memory_order_relaxed)) {
        wake_.epoch.fetch_add(1, std::memory_order_release);
        wake_.epoch.notify_one();
    }
}

void SpscAsyncLogger::notify_producer_if_waiting() {
    std::atomic_thread_fence(std::memory_order_seq_cst);
    if (space_.waiting.load(std::memory_order_relaxed)) {
        space_.epoch.fetch_add(1, std::memory_order_release);
        space_.epoch.notify_one();
    }
}


void SpscAsyncLogger::process_task(Task& task) {
    if (auto* entry = std::get_if<LogEntry>(&task)) {
#ifdef TINYLOG_SPSC_TEST_HOOKS
        spsc_test::before_sink_log();
#endif
        append_log(entry->level, entry->view());
    } else if (auto* request = std::get_if<FlushRequest>(&task)) {
        flush_write_buffer();
        file_.flush();
        if (!file_) {
            throw std::runtime_error("Failed to flush log file");
        }

        {
            std::lock_guard<std::mutex> lock(flush_mutex_);
            if (!request->state->completed) {
                request->state->completion.set_value();
                request->state->completed = true;
            }
            if (pending_flush_ == request->state) {
                pending_flush_.reset();
            }
        }
    }
}

void SpscAsyncLogger::worker_loop() {
    try {
        std::vector<Task> batch;
        batch.reserve(kCapacity);
        while (true) {
            // 2. 处理队列中的日志条目
            while (queue_.try_pop_batch(batch, kCapacity) > 0) {
                // 槽位已在 try_pop_batch 里一次性归还，先按需唤醒生产者，再做 I/O
                notify_producer_if_waiting();
                for (auto& task : batch) {
                    process_task(task);
                }
                batch.clear(); // 清元素但保留 capacity，不重新分配内存
            }

            // 4. 检查是否需要停止
#ifdef TINYLOG_SPSC_TEST_HOOKS
            spsc_test::after_empty_pop_before_stopping();
#endif
            if (stopping_.load(std::memory_order_acquire)) {
                // 5. 排空队列
                while (auto task_opt = queue_.try_pop()) {
                    process_task(*task_opt);
                }
                break;
            }

            flush_write_buffer();

            // 6. 阻塞等待新任务或停止信号
            auto old = wake_.epoch.load(std::memory_order_acquire);
            wake_.sleeping.store(true, std::memory_order_release);
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (auto task_opt = queue_.try_pop()) {
                wake_.sleeping.store(false, std::memory_order_release);
                notify_producer_if_waiting();
                process_task(*task_opt);
                continue;
            }

            if (stopping_.load(std::memory_order_acquire)) {
                wake_.sleeping.store(false, std::memory_order_release);
                continue;
            }

            wake_.epoch.wait(old, std::memory_order_acquire);
            wake_.sleeping.store(false, std::memory_order_release);
        }

        flush_write_buffer();
        file_.flush();
        if (!file_) {
            throw std::runtime_error("Failed to flush log file during shutdown");
        }
    } catch (...) {
        worker_failed_.store(true, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(flush_mutex_);
            flush_worker_failed_ = true;
            if (pending_flush_ && !pending_flush_->completed) {
                pending_flush_->completion.set_exception(std::current_exception());
                pending_flush_->completed = true;
                pending_flush_.reset();
            }
        }
#ifdef TINYLOG_SPSC_TEST_HOOKS
        spsc_test::after_flush_exception_delivered();
#endif

        space_.epoch.fetch_add(1, std::memory_order_release);
        space_.epoch.notify_all();
    }
}

void SpscAsyncLogger::append_log(Level level, std::string_view message) {
    write_buffer_.append(level_prefix(level));
    write_buffer_.append(message);
    write_buffer_.push_back('\n');

    if (write_buffer_.size() >= kWriteBufferThreshold) {
        flush_write_buffer();
    }
}

void SpscAsyncLogger::flush_write_buffer() {
    if (!write_buffer_.empty()) {
        file_.write(write_buffer_.data(), static_cast<std::streamsize>(write_buffer_.size()));
        write_buffer_.clear();
        if (!file_) {
            throw std::runtime_error("Cannot write log message");
        }
    }
}

} // namespace tinylog
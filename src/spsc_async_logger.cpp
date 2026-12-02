#include "tinylog/spsc_async_logger.h"

#ifdef TINYLOG_SPSC_TEST_HOOKS
#include "spsc_test_hooks.h"
#endif

#include <stdexcept>
#include <utility>

namespace tinylog {

SpscAsyncLogger::SpscAsyncLogger(const std::filesystem::path& path)
    : sink_(path) {
    // 启动后台 worker 线程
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
    Task task = LogEntry{.level = level, .message = std::string(message)};

    while (true) {
        // 存快照值，用于等待队列有空间或 worker 线程唤醒
        auto old = space_epoch_.load(std::memory_order_acquire);
        if (worker_failed_.load(std::memory_order::acquire)) {
            throw std::runtime_error("SpscAsyncLogger worker failed");
        }
        if (stopping_.load(std::memory_order::acquire)) {
            throw std::runtime_error("SpscAsyncLogger is stopping, cannot log new messages.");
        }

        if (queue_.try_push(std::move(task))) {
            // 成功入队，唤醒后台线程
            wake_epoch_.fetch_add(1, std::memory_order_release);
            wake_epoch_.notify_one();
            return;
        }

        // 如果队列满了，等待空位或故障唤醒后再重试
#ifdef TINYLOG_SPSC_TEST_HOOKS
        spsc_test::before_log_space_wait();
#endif
        space_epoch_.wait(old, std::memory_order_acquire);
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
        auto old = space_epoch_.load(std::memory_order_acquire);
        if (worker_failed_.load(std::memory_order::acquire)) {
            {
                std::lock_guard<std::mutex> lock(flush_mutex_);
                if (pending_flush_ == state) {
                    pending_flush_.reset();
                }
            }

            throw std::runtime_error("SpscAsyncLogger worker failed");
        }
        if (stopping_.load(std::memory_order_acquire)) {
            {
                std::lock_guard<std::mutex> lock(flush_mutex_);
                if (pending_flush_ == state) {
                    pending_flush_.reset();
                }
            }

            throw std::runtime_error("cannot flush while stopping.");
        }

#ifdef TINYLOG_SPSC_TEST_HOOKS
        spsc_test::before_flush_try_push();
#endif
        if (queue_.try_push(std::move(task))) {
            // 成功入队，唤醒后台线程
            wake_epoch_.fetch_add(1, std::memory_order_release);
            wake_epoch_.notify_one();
            break;
        }

        // 如果队列满了，等待空位或故障唤醒后再重试
        space_epoch_.wait(old, std::memory_order_acquire);
    }

    // 等待刷新完成
    future.get();
}

void SpscAsyncLogger::shutdown() {
    stopping_.store(true, std::memory_order_release);
    wake_epoch_.fetch_add(1, std::memory_order_release);
    wake_epoch_.notify_one();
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

void SpscAsyncLogger::worker_loop() {
    try {
        while (true) {
            // 1. 等待唤醒信号
            auto old = wake_epoch_.load(std::memory_order_acquire);

            // 2. 处理队列中的日志条目
            while (auto task_opt = queue_.try_pop()) {
                // 3. 通知生产者有空间
                space_epoch_.fetch_add(1, std::memory_order_release);
                space_epoch_.notify_one();
                process_task(*task_opt);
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
            wake_epoch_.wait(old, std::memory_order_acquire);
        }

        sink_.flush();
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

        space_epoch_.fetch_add(1, std::memory_order_release);
        space_epoch_.notify_all();
    }
}

void SpscAsyncLogger::process_task(Task& task) {
    if (auto* entry = std::get_if<LogEntry>(&task)) {
#ifdef TINYLOG_SPSC_TEST_HOOKS
        spsc_test::before_sink_log();
#endif
        sink_.log(entry->level, entry->message);
    } else if (auto* request = std::get_if<FlushRequest>(&task)) {
        sink_.flush();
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
} // namespace tinylog
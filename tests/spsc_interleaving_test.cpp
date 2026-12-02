#include "spsc_test_hooks.h"
#include "tinylog/spsc_async_logger.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <latch>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>

namespace {

std::function<void()> g_before_flush_try_push;
std::function<void()> g_before_log_space_wait;
std::function<void()> g_before_sink_log;
std::function<void()> g_after_empty_pop_before_stopping;
std::function<void()> g_after_shutdown_stopping_set;
std::function<void()> g_after_flush_exception_delivered;

struct ScopedHooksReset {
    ~ScopedHooksReset() {
        g_before_flush_try_push = {};
        g_before_log_space_wait = {};
        g_before_sink_log = {};
        g_after_empty_pop_before_stopping = {};
        g_after_shutdown_stopping_set = {};
        g_after_flush_exception_delivered = {};
    }
};

// 1. After flush() receives a worker exception, an immediate log() MUST observe
//    worker_failed_ == true even while the worker is still paused inside catch(...).
bool test_rejects_log_after_flush_failure() {
    ScopedHooksReset reset;
    std::latch allow_worker_exit{1};
    bool released = false;
    auto release_worker = [&] {
        if (!released) {
            released = true;
            allow_worker_exit.count_down();
        }
    };

    g_after_flush_exception_delivered = [&] {
        allow_worker_exit.wait();
    };

    tinylog::SpscAsyncLogger logger("/dev/full");
    logger.log(tinylog::Level::Info, "Buffered before flush");

    bool flush_failed = false;
    try {
        logger.flush();
    } catch (const std::runtime_error&) {
        flush_failed = true;
    }

    bool log_rejected = false;
    try {
        logger.log(tinylog::Level::Info, "Immediate log after failed flush");
    } catch (const std::runtime_error& error) {
        log_rejected = (std::string_view(error.what()) == "SpscAsyncLogger worker failed");
    }

    // Worker has NOT finished catch(...) until this line!
    release_worker();

    if (!flush_failed || !log_rejected) {
        std::cerr << "rejects_log_after_flush_failure: flush_failed=" << flush_failed
                  << " log_rejected=" << log_rejected << '\n';
        return false;
    }
    return true;
}

// 2. flush() registers pending_flush_, passes worker_failed_==false, and pauses right
//    before try_push(). Worker then fails on a preceding write, delivers the exception
//    to pending_flush_, and exits. flush() resumes, pushes into the dead queue, and
//    calls future.get() -> MUST throw immediately and never hang.
bool test_flush_push_after_worker_failed() {
    ScopedHooksReset reset;
    std::latch worker_at_sink_log{1};
    std::latch allow_sink_log{1};
    std::latch worker_failure_delivered{1};
    std::atomic<bool> hooked_sink_log{false};
    std::atomic<bool> hooked_flush_push{false};

    g_before_sink_log = [&] {
        if (!hooked_sink_log.exchange(true)) {
            worker_at_sink_log.count_down();
            allow_sink_log.wait();
        }
    };

    g_after_flush_exception_delivered = [&] {
        worker_failure_delivered.count_down();
    };

    g_before_flush_try_push = [&] {
        if (!hooked_flush_push.exchange(true)) {
            allow_sink_log.count_down();
            worker_failure_delivered.wait();
        }
    };

    tinylog::SpscAsyncLogger logger("/dev/full");
    // 256 KB overflows std::ofstream buffer so sink_.log() itself throws on /dev/full.
    logger.log(tinylog::Level::Error, std::string(256 * 1024, 'x'));
    worker_at_sink_log.wait();

    bool caught = false;
    try {
        logger.flush();
    } catch (const std::runtime_error& error) {
        caught = (std::string_view(error.what()) == "Cannot write log message");
    }

    if (!caught) {
        std::cerr << "flush_push_after_worker_failed: expected Cannot write log message\n";
        return false;
    }
    return true;
}

// 3. Worker observes an empty queue on its first try_pop() and pauses right before
//    checking stopping_. Producer then pushes a final log and calls shutdown().
//    Worker MUST re-drain the queue after seeing stopping_==true so the log is not lost.
bool test_shutdown_drains_after_empty_pop() {
    ScopedHooksReset reset;
    const std::filesystem::path path = "spsc_interleaving_shutdown_drain.log";
    std::filesystem::remove(path);

    std::latch worker_after_empty_pop{1};
    std::latch allow_check_stopping{1};
    std::atomic<bool> paused_once{false};
    std::atomic<bool> released_once{false};

    g_after_empty_pop_before_stopping = [&] {
        if (!paused_once.exchange(true)) {
            worker_after_empty_pop.count_down();
            allow_check_stopping.wait();
        }
    };

    g_after_shutdown_stopping_set = [&] {
        if (!released_once.exchange(true)) {
            allow_check_stopping.count_down();
        }
    };

    {
        tinylog::SpscAsyncLogger logger(path);
        worker_after_empty_pop.wait();

        logger.log(tinylog::Level::Info, "Final message after empty pop");
        logger.shutdown();
    }

    std::ifstream in(path);
    std::string line;
    std::string extra;
    const bool ok = static_cast<bool>(std::getline(in, line)) &&
                    line == "[INFO] Final message after empty pop" &&
                    !std::getline(in, extra);
    std::filesystem::remove(path);

    if (!ok) {
        std::cerr << "shutdown_drains_after_empty_pop: got line=\"" << line << "\"\n";
    }
    return ok;
}

// 4. Pin worker before a failing /dev/full write, fill all 1,024 ring slots, let the
//    1,025th log() park in space_epoch_.wait(), then release worker to fail. Producer
//    MUST wake up and throw instead of hanging forever.
bool test_backpressure_unblocked_by_worker_failure() {
    ScopedHooksReset reset;
    std::latch worker_at_sink_log{1};
    std::latch allow_sink_log{1};
    std::latch producer_entering_wait{1};
    std::atomic<bool> hooked_sink_log{false};
    std::atomic<bool> hooked_wait{false};

    g_before_sink_log = [&] {
        if (!hooked_sink_log.exchange(true)) {
            worker_at_sink_log.count_down();
            allow_sink_log.wait();
        }
    };

    g_before_log_space_wait = [&] {
        if (!hooked_wait.exchange(true)) {
            producer_entering_wait.count_down();
        }
    };

    std::thread releaser([&] {
        producer_entering_wait.wait();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        allow_sink_log.count_down();
    });

    bool caught = false;
    {
        tinylog::SpscAsyncLogger logger("/dev/full");
        logger.log(tinylog::Level::Error, std::string(256 * 1024, 'z'));
        worker_at_sink_log.wait();

        // Fill all 1,024 slots while worker is pinned before sink_.log().
        for (int i = 0; i < 1024; ++i) {
            logger.log(tinylog::Level::Info, "fill");
        }

        // 1,025th submission hits a full queue and waits on space_epoch_.
        try {
            logger.log(tinylog::Level::Info, "blocked_on_full_queue");
        } catch (const std::runtime_error& error) {
            caught = (std::string_view(error.what()) == "SpscAsyncLogger worker failed");
        }
    }

    releaser.join();

    if (!caught || !hooked_wait.load()) {
        std::cerr << "backpressure_unblocked_by_worker_failure: caught=" << caught
                  << " hooked_wait=" << hooked_wait.load() << '\n';
        return false;
    }
    return true;
}

} // namespace

namespace tinylog::spsc_test {

void before_flush_try_push() {
    if (g_before_flush_try_push) {
        g_before_flush_try_push();
    }
}

void before_log_space_wait() {
    if (g_before_log_space_wait) {
        g_before_log_space_wait();
    }
}

void before_sink_log() {
    if (g_before_sink_log) {
        g_before_sink_log();
    }
}

void after_empty_pop_before_stopping() {
    if (g_after_empty_pop_before_stopping) {
        g_after_empty_pop_before_stopping();
    }
}

void after_shutdown_stopping_set() {
    if (g_after_shutdown_stopping_set) {
        g_after_shutdown_stopping_set();
    }
}

void after_flush_exception_delivered() {
    if (g_after_flush_exception_delivered) {
        g_after_flush_exception_delivered();
    }
}

} // namespace tinylog::spsc_test

int main(int argc, char* argv[]) {
    if (argc == 2) {
        const std::string_view test_case = argv[1];
        if (test_case == "rejects_log_after_flush_failure") {
            return test_rejects_log_after_flush_failure() ? 0 : 1;
        }
        if (test_case == "flush_push_after_worker_failed") {
            return test_flush_push_after_worker_failed() ? 0 : 1;
        }
        if (test_case == "shutdown_drains_after_empty_pop") {
            return test_shutdown_drains_after_empty_pop() ? 0 : 1;
        }
        if (test_case == "backpressure_unblocked_by_worker_failure") {
            return test_backpressure_unblocked_by_worker_failure() ? 0 : 1;
        }
    }

    std::cerr << "Usage: spsc_interleaving_test "
                 "{rejects_log_after_flush_failure|flush_push_after_worker_failed|"
                 "shutdown_drains_after_empty_pop|backpressure_unblocked_by_worker_failure}\n";
    return 1;
}

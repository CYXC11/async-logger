#include "tinylog/spsc_async_logger.h"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>

namespace {

bool verify_lines(const std::filesystem::path& path,
                  const std::string& prefix,
                  int count) {
    std::ifstream in(path);
    if (!in) {
        std::cerr << "Failed to open log file: " << path << '\n';
        return false;
    }

    for (int i = 0; i < count; ++i) {
        std::string line;
        const std::string expected = prefix + std::to_string(i);
        if (!std::getline(in, line) || line != expected) {
            std::cerr << "Mismatch at line " << i << ": expected \"" << expected
                      << "\", got \"" << line << "\"\n";
            return false;
        }
    }

    std::string extra;
    if (std::getline(in, extra)) {
        std::cerr << "Unexpected extra line: \"" << extra << "\"\n";
        return false;
    }

    return true;
}

bool test_basic_and_destructor_drain() {
    const std::filesystem::path path = "spsc_async_basic_test.log";
    std::filesystem::remove(path);

    constexpr int count = 1000;
    {
        tinylog::SpscAsyncLogger logger(path);
        for (int i = 0; i < count; ++i) {
            logger.log(tinylog::Level::Info, "Message " + std::to_string(i));
        }
    }

    const bool ok = verify_lines(path, "[INFO] Message ", count);
    std::filesystem::remove(path);
    return ok;
}

bool test_backpressure_over_capacity() {
    const std::filesystem::path path = "spsc_async_backpressure_test.log";
    std::filesystem::remove(path);

    constexpr int count = 20'000;
    bool ok = false;
    {
        tinylog::SpscAsyncLogger logger(path);
        for (int i = 0; i < count; ++i) {
            logger.log(tinylog::Level::Warn, "Burst " + std::to_string(i));
        }
        logger.shutdown();

        // Check while logger is still alive to verify shutdown() flushed sink_.
        ok = verify_lines(path, "[WARN] Burst ", count);
    }

    std::filesystem::remove(path);
    return ok;
}

bool test_shutdown_semantics() {
    const std::filesystem::path path = "spsc_async_shutdown_test.log";
    std::filesystem::remove(path);

    // Immediate shutdown on empty logger must not hang.
    {
        tinylog::SpscAsyncLogger empty_logger(path);
        empty_logger.shutdown();
    }
    std::filesystem::remove(path);

    bool ok = true;
    {
        tinylog::SpscAsyncLogger logger(path);
        for (int i = 0; i < 16; ++i) {
            logger.log(tinylog::Level::Debug, "Entry " + std::to_string(i));
        }

        logger.shutdown();

        if (!verify_lines(path, "[DEBUG] Entry ", 16)) {
            ok = false;
        }

        // Repeated shutdown must be a safe no-op when worker succeeded.
        try {
            logger.shutdown();
        } catch (...) {
            std::cerr << "Repeated shutdown threw unexpectedly\n";
            ok = false;
        }

        // Logging after shutdown must be rejected.
        bool log_rejected = false;
        try {
            logger.log(tinylog::Level::Error, "After shutdown");
        } catch (const std::runtime_error&) {
            log_rejected = true;
        } catch (...) {
            std::cerr << "Unexpected exception type from log() after shutdown\n";
            ok = false;
        }
        if (!log_rejected) {
            std::cerr << "Expected log() after shutdown to throw\n";
            ok = false;
        }

        // Flushing after shutdown must be rejected.
        bool flush_rejected = false;
        try {
            logger.flush();
        } catch (const std::runtime_error&) {
            flush_rejected = true;
        } catch (...) {
            std::cerr << "Unexpected exception type from flush() after shutdown\n";
            ok = false;
        }
        if (!flush_rejected) {
            std::cerr << "Expected flush() after shutdown to throw\n";
            ok = false;
        }
    }

    std::filesystem::remove(path);
    return ok;
}

bool test_flush_basic_and_repeated() {
    const std::filesystem::path path = "spsc_async_flush_basic_test.log";
    std::filesystem::remove(path);

    bool ok = true;
    {
        tinylog::SpscAsyncLogger logger(path);

        // Flush on an empty queue must not hang.
        logger.flush();

        logger.log(tinylog::Level::Info, "Line 0");
        logger.flush();
        if (!verify_lines(path, "[INFO] Line ", 1)) {
            ok = false;
        }

        // Consecutive empty flush after a completed flush must also succeed.
        logger.flush();
        if (!verify_lines(path, "[INFO] Line ", 1)) {
            ok = false;
        }

        for (int i = 1; i < 100; ++i) {
            logger.log(tinylog::Level::Info, "Line " + std::to_string(i));
        }
        logger.flush();
        if (!verify_lines(path, "[INFO] Line ", 100)) {
            ok = false;
        }
    }

    std::filesystem::remove(path);
    return ok;
}

bool test_flush_under_backpressure() {
    const std::filesystem::path path = "spsc_async_flush_backpressure_test.log";
    std::filesystem::remove(path);

    bool ok = true;
    {
        tinylog::SpscAsyncLogger logger(path);
        int written = 0;

        for (int round = 0; round < 4; ++round) {
            for (int i = 0; i < 1500; ++i) {
                logger.log(tinylog::Level::Info, "Item " + std::to_string(written));
                ++written;
            }
            logger.flush();

            if (!verify_lines(path, "[INFO] Item ", written)) {
                ok = false;
                break;
            }
        }
    }

    std::filesystem::remove(path);
    return ok;
}

bool test_worker_failure() {
    // 1. Flush failure on shutdown against /dev/full.
    {
        tinylog::SpscAsyncLogger logger("/dev/full");
        logger.log(tinylog::Level::Info, "This write should fail on flush");

        bool caught_first = false;
        bool caught_second = false;
        bool log_rejected = false;
        bool flush_rejected = false;

        try {
            logger.shutdown();
        } catch (const std::runtime_error&) {
            caught_first = true;
        }

        try {
            logger.shutdown();
        } catch (const std::runtime_error&) {
            caught_second = true;
        }

        try {
            logger.log(tinylog::Level::Info, "After failure");
        } catch (const std::runtime_error&) {
            log_rejected = true;
        }

        try {
            logger.flush();
        } catch (const std::runtime_error&) {
            flush_rejected = true;
        }

        if (!caught_first || !caught_second || !log_rejected || !flush_rejected) {
            std::cerr << "Failure propagation check failed: first=" << caught_first
                      << " second=" << caught_second << " log_rejected=" << log_rejected
                      << " flush_rejected=" << flush_rejected << '\n';
            return false;
        }
    }

    // 2. Write failure under backpressure against /dev/full must unblock producer.
    {
        tinylog::SpscAsyncLogger logger("/dev/full");
        const std::string payload(1024, 'x');
        bool caught_during_log = false;

        try {
            for (int i = 0; i < 5000; ++i) {
                logger.log(tinylog::Level::Error, payload);
            }
        } catch (const std::runtime_error&) {
            caught_during_log = true;
        }

        if (!caught_during_log) {
            std::cerr << "Expected backpressure writes to /dev/full to throw in log()\n";
            return false;
        }
    }

    return true;
}

bool test_flush_failure_and_race() {
    // 1. Direct flush failure against /dev/full must propagate and reject subsequent calls.
    {
        tinylog::SpscAsyncLogger logger("/dev/full");
        logger.log(tinylog::Level::Info, "Small message failing on flush");

        bool flush_failed = false;
        bool second_flush_failed = false;
        bool log_failed = false;
        bool shutdown_failed = false;

        try {
            logger.flush();
        } catch (const std::runtime_error&) {
            flush_failed = true;
        }

        try {
            logger.flush();
        } catch (const std::runtime_error&) {
            second_flush_failed = true;
        }

        try {
            logger.log(tinylog::Level::Info, "After flush failure");
        } catch (const std::runtime_error&) {
            log_failed = true;
        }

        try {
            logger.shutdown();
        } catch (const std::runtime_error&) {
            shutdown_failed = true;
        }

        if (!flush_failed || !second_flush_failed || !log_failed || !shutdown_failed) {
            std::cerr << "Direct flush failure check failed: flush=" << flush_failed
                      << " second_flush=" << second_flush_failed
                      << " log=" << log_failed << " shutdown=" << shutdown_failed << '\n';
            return false;
        }
    }

    // 2. Exercise interleavings between mid-stream write failures and flush() registration/push.
    const std::string payload(1024, 'y');
    const int burst_sizes[] = {4, 8, 12, 16, 24, 32, 64, 128, 256, 1200};
    for (int iter = 0; iter < 30; ++iter) {
        tinylog::SpscAsyncLogger logger("/dev/full");
        const int burst = burst_sizes[iter % 10];
        bool caught = false;

        try {
            for (int i = 0; i < burst; ++i) {
                logger.log(tinylog::Level::Warn, payload);
            }
            logger.flush();
        } catch (const std::runtime_error&) {
            caught = true;
        }

        if (!caught) {
            std::cerr << "Expected failure during flush race test iteration " << iter
                      << " (burst=" << burst << ")\n";
            return false;
        }
    }

    return true;
}

} // namespace

int main() {
    if (!test_basic_and_destructor_drain()) {
        std::cerr << "test_basic_and_destructor_drain failed\n";
        return 1;
    }
    if (!test_backpressure_over_capacity()) {
        std::cerr << "test_backpressure_over_capacity failed\n";
        return 1;
    }
    if (!test_shutdown_semantics()) {
        std::cerr << "test_shutdown_semantics failed\n";
        return 1;
    }
    if (!test_flush_basic_and_repeated()) {
        std::cerr << "test_flush_basic_and_repeated failed\n";
        return 1;
    }
    if (!test_flush_under_backpressure()) {
        std::cerr << "test_flush_under_backpressure failed\n";
        return 1;
    }
    if (!test_worker_failure()) {
        std::cerr << "test_worker_failure failed\n";
        return 1;
    }
    if (!test_flush_failure_and_race()) {
        std::cerr << "test_flush_failure_and_race failed\n";
        return 1;
    }

    std::cout << "All SpscAsyncLogger tests passed\n";
    return 0;
}

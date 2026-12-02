#include "benchmark_common.h"
#include "tinylog/async_logger.h"
#include "tinylog/logger.h"
#include "tinylog/spsc_async_logger.h"

#include <array>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <string>
#include <string_view>

namespace {

namespace bench = tinylog::bench;

struct Timing {
    bench::Clock::duration submit{};
    bench::Clock::duration total{};
};

constexpr std::array<std::size_t, 5> log_counts{512, 1024, 2048, 8192, bench::log_count};
constexpr std::size_t trials = 9;
using Samples = std::array<Timing, trials>;

template <typename Logger, void (Logger::*Complete)()>
Timing run_single_producer_trial(const std::filesystem::path& path,
                                 std::string_view payload,
                                 std::size_t count,
                                 bool verify) {
    using bench::Clock;

    std::filesystem::remove(path);

    Clock::time_point start;
    Clock::time_point submitted;
    Clock::time_point completed;
    {
        Logger logger(path);
        start = Clock::now();
        for (std::size_t i = 0; i < count; ++i) {
            logger.log(tinylog::Level::Info, payload);
        }
        submitted = Clock::now();
        (logger.*Complete)();
        completed = Clock::now();
    }

    if (verify) {
        bench::verify_line_count(path, count);
    }
    std::filesystem::remove(path);

    return Timing{submitted - start, completed - start};
}

struct Mode {
    std::string_view label;
    std::string_view file_key;
    Timing (*run)(const std::filesystem::path&, std::string_view, std::size_t, bool);
};

constexpr std::array modes{
    Mode{"Sync (flush)", "sync_flush",
         run_single_producer_trial<tinylog::Logger, &tinylog::Logger::flush>},
    Mode{"Mutex Async V1.8 (shutdown)", "v18_shutdown",
         run_single_producer_trial<tinylog::AsyncLogger, &tinylog::AsyncLogger::shutdown>},
    Mode{"Mutex Async V1.8 (flush)", "v18_flush",
         run_single_producer_trial<tinylog::AsyncLogger, &tinylog::AsyncLogger::flush>},
    Mode{"SPSC Async V2.0 (shutdown)", "spsc_shutdown",
         run_single_producer_trial<tinylog::SpscAsyncLogger, &tinylog::SpscAsyncLogger::shutdown>},
    Mode{"SPSC Async V2.0 (flush)", "spsc_flush",
         run_single_producer_trial<tinylog::SpscAsyncLogger, &tinylog::SpscAsyncLogger::flush>},
};

void print_header() {
    std::cout << std::right << std::setw(8) << "Logs" << "  "
              << std::left << std::setw(30) << "Logger" << std::right
              << std::setw(14) << "T_submit (ms)" << std::setw(14) << "T_total (ms)"
              << std::setw(14) << "T_tail (ms)" << std::setw(12) << "Submit ns"
              << std::setw(11) << "Submit %" << std::setw(13) << "Logs/sec" << '\n';
}

void print_medians(std::size_t count, std::string_view label, const Samples& samples) {
    const auto submit = bench::median(samples, &Timing::submit);
    const auto total = bench::median(samples, &Timing::total);
    const auto tail = bench::median(samples, [](const Timing& timing) {
        return timing.total - timing.submit;
    });
    const auto share = bench::median(samples, [](const Timing& timing) {
        return 100.0 * bench::Milliseconds(timing.submit).count() /
               bench::Milliseconds(timing.total).count();
    });
    const double submit_ns =
        std::chrono::duration<double, std::nano>(submit).count() / static_cast<double>(count);

    std::cout << std::right << std::setw(8) << count << "  "
              << std::left << std::setw(30) << label << std::right
              << std::fixed << std::setprecision(3)
              << std::setw(14) << bench::Milliseconds(submit).count()
              << std::setw(14) << bench::Milliseconds(total).count()
              << std::setw(14) << bench::Milliseconds(tail).count()
              << std::setprecision(1) << std::setw(12) << submit_ns
              << std::setprecision(2) << std::setw(11) << share
              << std::setprecision(0) << std::setw(13) << bench::completed_throughput(count, total)
              << '\n';
}

void run_workload(std::size_t count, std::string_view payload) {
    const auto suffix = "_n" + std::to_string(count) + ".log";
    std::array<std::filesystem::path, modes.size()> paths;
    std::array<Samples, modes.size()> samples;

    for (std::size_t mode = 0; mode < modes.size(); ++mode) {
        paths[mode] = "tinylog_bench_spsc_" + std::string(modes[mode].file_key) + suffix;
        modes[mode].run(paths[mode], payload, count, false);
    }

    for (std::size_t trial = 0; trial < trials; ++trial) {
        for (std::size_t offset = 0; offset < modes.size(); ++offset) {
            const auto mode = (trial + offset) % modes.size();
            samples[mode][trial] = modes[mode].run(paths[mode], payload, count, true);
        }
    }

    for (std::size_t mode = 0; mode < modes.size(); ++mode) {
        print_medians(count, modes[mode].label, samples[mode]);
    }
    std::cout << '\n';
}

} // namespace

int main(int argc, char* argv[]) {
    try {
        const std::string payload(bench::payload_size, 'x');
        if (argc == 3 && std::string_view(argv[1]) == "--single") {
            const std::string_view key = argv[2];
            for (const auto& mode : modes) {
                if (mode.file_key == key) {
                    const std::filesystem::path path =
                        "tinylog_bench_spsc_single_" + std::string(mode.file_key) + ".log";
                    const auto timing = mode.run(path, payload, bench::log_count, true);
                    std::cout << mode.label << ": T_submit="
                              << std::fixed << std::setprecision(3)
                              << bench::Milliseconds(timing.submit).count()
                              << " ms, T_total=" << bench::Milliseconds(timing.total).count()
                              << " ms, throughput=" << std::setprecision(0)
                              << bench::completed_throughput(bench::log_count, timing.total)
                              << " logs/sec\n";
                    return 0;
                }
            }
            std::cerr << "Unknown mode: " << key << '\n';
            return 1;
        }

        std::cout << "Single-producer comparison: Sync vs Mutex Async V1.8 vs SPSC Async V2.0\n"
                  << "1 untimed warmup + " << trials << " rotating measured trials per size. "
                  << payload.size() << "-byte payload. Every measured trial verifies line count.\n\n";

        print_header();
        for (const auto count : log_counts) {
            run_workload(count, payload);
        }
    } catch (const std::exception& error) {
        std::cerr << "Benchmark failed: " << error.what() << '\n';
        return 1;
    }
}

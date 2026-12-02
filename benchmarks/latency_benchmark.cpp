#include "benchmark_common.h"
#include "concurrent_benchmark.h"
#include "tinylog/async_logger.h"
#include "tinylog/logger.h"
#include "tinylog/spsc_async_logger.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <latch>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

namespace {

namespace bench = tinylog::bench;
using Clock = bench::Clock;

struct Percentiles {
    std::int64_t p50{};
    std::int64_t p90{};
    std::int64_t p99{};
    std::int64_t p999{};
    std::int64_t max{};
    double mean{};
};

struct PacedStats {
    Percentiles service;
    Percentiles open_loop;
};

constexpr std::size_t trials = 5;
constexpr std::size_t burst_count = bench::log_count;      // 100,000
constexpr std::size_t paced_count = 50'000;                // 50,000
constexpr std::int64_t paced_interval_500k_ns = 2'000;     // 500K logs/sec
constexpr std::int64_t paced_interval_2m_ns = 500;         // 2M logs/sec

std::int64_t percentile_sorted(const std::vector<std::int64_t>& sorted, double p) {
    const std::size_t n = sorted.size();
    const std::size_t rank = static_cast<std::size_t>(std::ceil((p / 100.0) * static_cast<double>(n)));
    const std::size_t index = (rank == 0) ? 0 : std::min(n - 1, rank - 1);
    return sorted[index];
}

Percentiles compute_percentiles(std::vector<std::int64_t>& samples) {
    if (samples.empty()) {
        return {};
    }
    double sum = 0.0;
    for (const auto v : samples) {
        sum += static_cast<double>(v);
    }
    std::sort(samples.begin(), samples.end());
    return Percentiles{
        .p50 = percentile_sorted(samples, 50.0),
        .p90 = percentile_sorted(samples, 90.0),
        .p99 = percentile_sorted(samples, 99.0),
        .p999 = percentile_sorted(samples, 99.9),
        .max = samples.back(),
        .mean = sum / static_cast<double>(samples.size()),
    };
}

Percentiles median_percentiles(const std::array<Percentiles, trials>& arr) {
    return Percentiles{
        .p50 = bench::median(arr, &Percentiles::p50),
        .p90 = bench::median(arr, &Percentiles::p90),
        .p99 = bench::median(arr, &Percentiles::p99),
        .p999 = bench::median(arr, &Percentiles::p999),
        .max = bench::median(arr, &Percentiles::max),
        .mean = bench::median(arr, &Percentiles::mean),
    };
}

Percentiles measure_clock_overhead(std::size_t count) {
    std::vector<std::int64_t> samples(count, 0);
    for (std::size_t i = 0; i < count; ++i) {
        const auto t0 = Clock::now();
        const auto t1 = Clock::now();
        samples[i] = std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count();
    }
    return compute_percentiles(samples);
}

template <typename Logger, void (Logger::*Complete)()>
Percentiles run_sp_burst_trial(const std::filesystem::path& path,
                               std::string_view payload,
                               std::size_t count,
                               bool verify) {
    std::filesystem::remove(path);
    std::vector<std::int64_t> latencies(count, 0);

    {
        Logger logger(path);
        for (std::size_t i = 0; i < count; ++i) {
            const auto t0 = Clock::now();
            logger.log(tinylog::Level::Info, payload);
            const auto t1 = Clock::now();
            latencies[i] = std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count();
        }
        (logger.*Complete)();
    }

    if (verify) {
        bench::verify_line_count(path, count);
    }
    std::filesystem::remove(path);
    return compute_percentiles(latencies);
}

template <typename Logger, void (Logger::*Complete)()>
PacedStats run_sp_paced_trial(const std::filesystem::path& path,
                              std::string_view payload,
                              std::size_t count,
                              std::int64_t interval_ns,
                              bool verify) {
    std::filesystem::remove(path);
    std::vector<std::int64_t> service_latencies(count, 0);
    std::vector<std::int64_t> open_loop_latencies(count, 0);
    const auto interval = std::chrono::nanoseconds(interval_ns);

    {
        Logger logger(path);
        // Prime the pipeline with one warm-up batch outside pacing? No: keep line count exact.
        const auto base = Clock::now() + std::chrono::microseconds(50);
        for (std::size_t i = 0; i < count; ++i) {
            const auto scheduled = base + interval * static_cast<std::int64_t>(i);
            auto t0 = Clock::now();
            while (t0 < scheduled) {
                t0 = Clock::now();
            }
            logger.log(tinylog::Level::Info, payload);
            const auto t1 = Clock::now();
            service_latencies[i] =
                std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count();
            open_loop_latencies[i] =
                std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - scheduled).count();
        }
        (logger.*Complete)();
    }

    if (verify) {
        bench::verify_line_count(path, count);
    }
    std::filesystem::remove(path);
    return PacedStats{
        .service = compute_percentiles(service_latencies),
        .open_loop = compute_percentiles(open_loop_latencies),
    };
}

template <typename Logger, void (Logger::*Complete)()>
Percentiles run_mp_burst_trial(const std::filesystem::path& path,
                               std::string_view payload,
                               std::size_t producers,
                               std::size_t total_count,
                               bool verify) {
    std::filesystem::remove(path);

    const std::size_t base_count = total_count / producers;
    const std::size_t remainder = total_count % producers;

    std::vector<std::vector<std::int64_t>> thread_latencies(producers);
    for (std::size_t p = 0; p < producers; ++p) {
        const std::size_t n = base_count + (p < remainder ? 1 : 0);
        thread_latencies[p].assign(n, 0);
    }

    {
        Logger logger(path);
        std::latch ready(static_cast<std::ptrdiff_t>(producers));
        std::latch start(1);
        std::vector<std::thread> threads;
        threads.reserve(producers);

        for (std::size_t p = 0; p < producers; ++p) {
            threads.emplace_back([&, p] {
                auto& local = thread_latencies[p];
                const std::size_t n = local.size();
                ready.count_down();
                start.wait();
                for (std::size_t i = 0; i < n; ++i) {
                    const auto t0 = Clock::now();
                    logger.log(tinylog::Level::Info, payload);
                    const auto t1 = Clock::now();
                    local[i] =
                        std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count();
                }
            });
        }

        ready.wait();
        start.count_down();
        for (auto& t : threads) {
            t.join();
        }
        (logger.*Complete)();
    }

    if (verify) {
        bench::verify_line_count(path, total_count);
    }
    std::filesystem::remove(path);

    std::vector<std::int64_t> merged;
    merged.reserve(total_count);
    for (const auto& local : thread_latencies) {
        merged.insert(merged.end(), local.begin(), local.end());
    }
    return compute_percentiles(merged);
}

void print_table_header() {
    std::cout << std::left << std::setw(28) << "Logger" << std::right
              << std::setw(10) << "Mean(ns)"
              << std::setw(10) << "P50(ns)"
              << std::setw(10) << "P90(ns)"
              << std::setw(10) << "P99(ns)"
              << std::setw(11) << "P99.9(ns)"
              << std::setw(12) << "Max(ns)" << '\n';
}

void print_row(std::string_view label, const Percentiles& p) {
    std::cout << std::left << std::setw(28) << label << std::right
              << std::fixed << std::setprecision(1) << std::setw(10) << p.mean
              << std::setw(10) << p.p50
              << std::setw(10) << p.p90
              << std::setw(10) << p.p99
              << std::setw(11) << p.p999
              << std::setw(12) << p.max << '\n';
}

struct SpBurstMode {
    std::string_view label;
    std::string_view key;
    Percentiles (*run)(const std::filesystem::path&, std::string_view, std::size_t, bool);
};

struct SpPacedMode {
    std::string_view label;
    std::string_view key;
    PacedStats (*run)(const std::filesystem::path&, std::string_view, std::size_t, std::int64_t, bool);
};

struct MpBurstMode {
    std::string_view label;
    std::string_view key;
    Percentiles (*run)(const std::filesystem::path&, std::string_view, std::size_t, std::size_t, bool);
};

constexpr std::array sp_burst_modes{
    SpBurstMode{"Sync (flush)", "sync",
                run_sp_burst_trial<tinylog::Logger, &tinylog::Logger::flush>},
    SpBurstMode{"Mutex Async V1.8 (flush)", "v18",
                run_sp_burst_trial<tinylog::AsyncLogger, &tinylog::AsyncLogger::flush>},
    SpBurstMode{"SPSC Async V2.0 (flush)", "spsc",
                run_sp_burst_trial<tinylog::SpscAsyncLogger, &tinylog::SpscAsyncLogger::flush>},
};

constexpr std::array sp_paced_modes{
    SpPacedMode{"Sync (flush)", "sync",
                run_sp_paced_trial<tinylog::Logger, &tinylog::Logger::flush>},
    SpPacedMode{"Mutex Async V1.8 (flush)", "v18",
                run_sp_paced_trial<tinylog::AsyncLogger, &tinylog::AsyncLogger::flush>},
    SpPacedMode{"SPSC Async V2.0 (flush)", "spsc",
                run_sp_paced_trial<tinylog::SpscAsyncLogger, &tinylog::SpscAsyncLogger::flush>},
};

constexpr std::array mp_burst_modes{
    MpBurstMode{"Sync (external mutex)", "sync",
                run_mp_burst_trial<bench::LockedLogger, &bench::LockedLogger::flush>},
    MpBurstMode{"Mutex Async V1.8 (flush)", "v18",
                run_mp_burst_trial<tinylog::AsyncLogger, &tinylog::AsyncLogger::flush>},
};

void run_sp_burst_section(std::string_view payload) {
    std::cout << "\n=== 1. Single-Producer Full-Speed Burst (" << burst_count
              << " logs, 64B payload, backpressure active) ===\n";
    std::array<std::filesystem::path, sp_burst_modes.size()> paths;
    std::array<std::array<Percentiles, trials>, sp_burst_modes.size()> samples;

    for (std::size_t m = 0; m < sp_burst_modes.size(); ++m) {
        paths[m] = "tinylog_lat_sp_burst_" + std::string(sp_burst_modes[m].key) + ".log";
        sp_burst_modes[m].run(paths[m], payload, burst_count, false);
    }
    for (std::size_t t = 0; t < trials; ++t) {
        for (std::size_t o = 0; o < sp_burst_modes.size(); ++o) {
            const auto m = (t + o) % sp_burst_modes.size();
            samples[m][t] = sp_burst_modes[m].run(paths[m], payload, burst_count, true);
        }
    }

    print_table_header();
    for (std::size_t m = 0; m < sp_burst_modes.size(); ++m) {
        print_row(sp_burst_modes[m].label, median_percentiles(samples[m]));
    }
}

void run_sp_paced_section(std::string_view title,
                          std::string_view tag,
                          std::string_view payload,
                          std::size_t count,
                          std::int64_t interval_ns) {
    std::cout << "\n=== " << title << " (" << count << " logs, interval=" << interval_ns
              << " ns, 64B payload) ===\n";
    std::array<std::filesystem::path, sp_paced_modes.size()> paths;
    std::array<std::array<Percentiles, trials>, sp_paced_modes.size()> service_samples;
    std::array<std::array<Percentiles, trials>, sp_paced_modes.size()> open_loop_samples;

    for (std::size_t m = 0; m < sp_paced_modes.size(); ++m) {
        paths[m] = "tinylog_lat_sp_paced_" + std::string(tag) + "_" +
                   std::string(sp_paced_modes[m].key) + ".log";
        sp_paced_modes[m].run(paths[m], payload, count, interval_ns, false);
    }
    for (std::size_t t = 0; t < trials; ++t) {
        for (std::size_t o = 0; o < sp_paced_modes.size(); ++o) {
            const auto m = (t + o) % sp_paced_modes.size();
            const auto stats =
                sp_paced_modes[m].run(paths[m], payload, count, interval_ns, true);
            service_samples[m][t] = stats.service;
            open_loop_samples[m][t] = stats.open_loop;
        }
    }

    std::cout << "[Service time: end - actual_start]\n";
    print_table_header();
    for (std::size_t m = 0; m < sp_paced_modes.size(); ++m) {
        print_row(sp_paced_modes[m].label, median_percentiles(service_samples[m]));
    }
    std::cout << "[Open-loop response time: end - scheduled_time (coordinated-omission corrected)]\n";
    print_table_header();
    for (std::size_t m = 0; m < sp_paced_modes.size(); ++m) {
        print_row(sp_paced_modes[m].label, median_percentiles(open_loop_samples[m]));
    }
}

void run_mp_burst_section(std::string_view payload, std::size_t producers) {
    std::cout << "\n=== Multi-Producer Full-Speed Burst (P=" << producers << ", "
              << burst_count << " total logs, 64B payload) ===\n";
    std::array<std::filesystem::path, mp_burst_modes.size()> paths;
    std::array<std::array<Percentiles, trials>, mp_burst_modes.size()> samples;

    for (std::size_t m = 0; m < mp_burst_modes.size(); ++m) {
        paths[m] = "tinylog_lat_mp_p" + std::to_string(producers) + "_" +
                   std::string(mp_burst_modes[m].key) + ".log";
        mp_burst_modes[m].run(paths[m], payload, producers, burst_count, false);
    }
    for (std::size_t t = 0; t < trials; ++t) {
        for (std::size_t o = 0; o < mp_burst_modes.size(); ++o) {
            const auto m = (t + o) % mp_burst_modes.size();
            samples[m][t] =
                mp_burst_modes[m].run(paths[m], payload, producers, burst_count, true);
        }
    }

    print_table_header();
    for (std::size_t m = 0; m < mp_burst_modes.size(); ++m) {
        print_row(mp_burst_modes[m].label, median_percentiles(samples[m]));
    }
}

} // namespace

int main() {
    try {
        const std::string payload(bench::payload_size, 'x');
        std::cout << "Per-call log() submission latency benchmark (steady_clock, raw ns)\n"
                  << "1 untimed warmup + " << trials
                  << " rotating measured trials per scenario (per-column medians). "
                  << "Line count verified on every measured trial.\n";

        const auto clock_baseline = measure_clock_overhead(100'000);
        std::cout << "\n=== 0. steady_clock::now() Measurement Overhead Baseline (100,000 samples) ===\n";
        print_table_header();
        print_row("steady_clock pair", clock_baseline);

        run_sp_burst_section(payload);
        run_sp_paced_section("2. Single-Producer Paced Open-Loop @ 500K logs/sec",
                             "500k", payload, paced_count, paced_interval_500k_ns);
        run_sp_paced_section("3. Single-Producer Paced Open-Loop @ 2M logs/sec",
                             "2m", payload, paced_count, paced_interval_2m_ns);
        run_mp_burst_section(payload, 4);
        run_mp_burst_section(payload, 8);
    } catch (const std::exception& error) {
        std::cerr << "Benchmark failed: " << error.what() << '\n';
        return 1;
    }
}

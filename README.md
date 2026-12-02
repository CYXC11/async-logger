# TinyLog — C++20 High-Performance Asynchronous Logger

![C++20](https://img.shields.io/badge/C%2B%2B-20-blue.svg)
![CMake](https://img.shields.io/badge/CMake-3.20%2B-064F8C.svg)
![Platform](https://img.shields.io/badge/Platform-Linux-lightgrey.svg)
![ThreadSanitizer](https://img.shields.io/badge/TSan-13%2F13%20%2B%20150x%20Stress%20Pass-brightgreen.svg)
![License](https://img.shields.io/badge/License-MIT-yellow.svg)

`TinyLog` 是一个基于 **C++20** 从零实现的轻量级高性能异步日志库，聚焦于**无锁并发数据结构、C++ 内存模型、缓存友好布局、确定性并发测试与系统级性能剖析**。

单生产者无锁版本（`SpscAsyncLogger`）经 5 阶段受控调优后，在 64B 日志压测下达到 **17.67M–20.85M logs/sec**（反超同步 `std::ofstream` **1.35×–1.60×**），自愿上下文切换下降 **98.9%**，满速突发提交 **P99.9 延迟低至 452 ns**，500K QPS Open-Loop **P99 延迟低至 1.04–1.11 µs**。

- [核心特性与组件选型](#核心特性与组件选型)
- [架构概览](#架构概览)
- [快速开始](#快速开始)
- [构建、测试与基准复现](#构建测试与基准复现)
- [性能基准](#性能基准)
- [并发正确性与故障安全](#并发正确性与故障安全)
- [接口语义、约束与已知边界](#接口语义约束与已知边界)
- [项目结构与文档索引](#项目结构与文档索引)
- [后续演进路线](#后续演进路线)

---

## 核心特性与组件选型

仓库同时维护三套同接口风格的实现，便于在统一测量口径下做公平基线对照：

| 组件 | 并发模型 | 队列与缓冲机制 | 适用场景 |
| --- | --- | --- | --- |
| `tinylog::Logger` | 同步单线程 | 直接写入 `std::ofstream` | 同步基线对照、极简工具 |
| `tinylog::AsyncLogger` (V1.8) | **MPSC**（多生产者单消费者） | `std::mutex` + 锁外构造 + 1024 槽预分配 `std::vector` 批量 `swap` + 按需条件变量通知 | 多线程并发写日志 |
| `tinylog::SpscAsyncLogger` (V2.0) | **SPSC**（单生产者单消费者） | 无锁 2 次幂环形队列 `SpscRingBuffer` + `alignas(64)` 缓存行隔离 + 双侧缓存索引 + `try_pop_batch()` + 128B 内联零堆分配 + 后台 64KB 整块 `write()` | 极致吞吐与低尾延迟单生产者热路径 |

核心工程亮点：
- **零堆分配热路径**：`SpscAsyncLogger` 对 $\le 128\text{ B}$ 消息直接 `memcpy` 至内联槽位，超长消息自动落入 `std::string overflow` 兜底（不截断任意长度）。
- **无锁队列深度优化**：`acquire`/`release` 内存序、读写控制块 `alignas(64)` 独立缓存行、读写双侧缓存对侧索引、批量出队单次 `release` 提交、32 位原生 futex 按需唤醒（配合 Dekker `seq_cst` 栅栏防止丢唤醒）。
- **同步 `flush()` 屏障与故障传播**：基于 `std::promise`/`std::future` 交付后台刷新结果；写入或刷新失败后可靠传播异常并唤醒所有背压等待与待刷新调用者，杜绝永久阻塞。
- **可重复并发验证**：13 项 CTest（含 Linux `/dev/full` 真实故障注入、4 项零开销编译期 hook 确定性线程交错测试）+ ThreadSanitizer 150 次连续压测零竞争通过。

---

## 架构概览

`SpscAsyncLogger`（V2.0）数据流与同步通道如下：

```text
Producer Thread                                        Background Worker Thread
───────────────                                        ────────────────────────
log(level, sv)                                         worker_loop()
  │                                                      │
  ├─ <= 128B: memcpy into inline_buf (zero alloc)        ├─ try_pop_batch(batch, 1024)
  ├─ >  128B: assign to std::string overflow             │    (cached write_idx, single release)
  │                                                      ├─ append_log() -> 64KB write_buffer_
  ▼                                                      ├─ >= 64KB / Flush / Idle / Shutdown:
┌────────────────────────────────────────────────┐       │    bulk file_.write()
│  SpscRingBuffer<Task, 1024>  (acquire/release) │──────▶│
│  [alignas(64) Producer: write_idx, cached_rd]  │       └─ on empty: wake_.sleeping = true
│  [alignas(64) Consumer: read_idx,  cached_wr]  │            + seq_cst fence -> futex wait
└────────────────────────────────────────────────┘
       ▲                                  │
       │ SpaceChannel (alignas(64) u32)   │ WakeChannel (alignas(64) u32)
       │ backpressure wait / on-demand    │ on-demand futex wake (Dekker fence)
       └──────────────────────────────────┘
```

---

## 快速开始

### 1. 单生产者无锁日志（`SpscAsyncLogger`）

```cpp
#include "tinylog/spsc_async_logger.h"

int main() {
    tinylog::SpscAsyncLogger logger("app.log");

    logger.log(tinylog::Level::Info, "order engine started");
    logger.log(tinylog::Level::Warn, "queue utilization above 80%");

    // 同步屏障：等待此前全部日志写入文件并刷新至 OS page cache
    logger.flush();

    // 显式有序关闭并暴露退出阶段可能发生的 I/O 异常（析构函数也会自动安全排空）
    logger.shutdown();
    return 0;
}
```

### 2. 多生产者异步日志（`AsyncLogger`）

```cpp
#include "tinylog/async_logger.h"

#include <thread>
#include <vector>

int main() {
    tinylog::AsyncLogger logger("multi_producer.log");

    std::vector<std::thread> workers;
    for (int id = 0; id < 4; ++id) {
        workers.emplace_back([&logger] {
            for (int i = 0; i < 1000; ++i) {
                logger.log(tinylog::Level::Info, "worker message");
            }
        });
    }
    for (auto& t : workers) {
        t.join();
    }

    logger.shutdown();
    return 0;
}
```

### 3. 通过 CMake 集成

将本仓库作为子目录引入，链接静态库 `async_logger` 即可：

```cmake
add_subdirectory(cpp-async-logger)
target_link_libraries(your_target PRIVATE async_logger)
```

---

## 构建、测试与基准复现

### 环境要求

- **编译器**：支持 C++20 的编译器与标准库（已在 GCC 15.2.0 / libstdc++ 验证）
- **构建工具**：CMake 3.20+
- **操作系统**：Linux（故障回归测试依赖 `/dev/full` 模拟真实磁盘满写入/刷新错误）

### Release 构建与全量测试（13 项 CTest）

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

### ThreadSanitizer 并发检测与重复压测

```sh
cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DCMAKE_CXX_FLAGS='-fsanitize=thread -fno-omit-frame-pointer'
cmake --build build-tsan --parallel
ctest --test-dir build-tsan --output-on-failure
ctest --test-dir build-tsan -R '^spsc_' --repeat until-fail:25 --output-on-failure
```

### 运行性能基准

```sh
# 单生产者 Sync vs Mutex V1.8 vs SPSC V2.0 吞吐与背压梯度对照
./build/tinylog_spsc_bench

# 逐条提交延迟分布（P50 / P90 / P99 / P99.9 / Max，含 Open-Loop 修正）
./build/tinylog_latency_bench

# 多生产者 MPSC 吞吐与背压基准
./build/tinylog_multi_producer_bench
./build/tinylog_backpressure_bench
```

---

## 性能基准

### 测量环境与口径

- **平台**：Intel Core i7-14650HX（16C/24T），Ubuntu Linux，NVMe ext4，GCC 15.2.0，Release `-O3 -DNDEBUG -std=c++20`。
- **统一口径**：64 字节 payload，写入并刷新至 **OS page cache**（不含 `fsync()`）；每组 1 轮不计时预热 + 多轮轮换顺位正式测量（逐列中位数），**每轮均校验输出行数完全一致**。
- **延迟采样口径**：`tinylog_latency_bench` 使用 `std::chrono::steady_clock::now()` 逐条打点并写入预触页数组，报告原始纳秒值（同时实测并披露 `steady_clock::now()` 调用对自身基线 P50 ≈ **28–36 ns**）；限速场景采用 Open-Loop 固定节拍计算 `end - scheduled_time`，修正 Coordinated Omission。

### 1. SPSC 单生产者 5 阶段演进（100,000 条，9 轮轮换中位数）

| 阶段 | 核心优化 | T_total (ms) | Submit (ns/log) | 吞吐量 (logs/sec) | 相对初版 | 自愿上下文切换（单次） |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| V2.0-02 | 初版无锁 SPSC + 逐条 `notify_one` | 62.270 | 620.9 | 1,605,910 | 1.00× | 6,830 |
| V2.0-03A | 32 位 futex + `alignas(64)` + 按需/批通知 | 32.090 | 319.8 | 3,116,263 | 1.94× | 1,192 |
| V2.0-03B | 双侧缓存对侧索引 + `try_pop_batch` | 11.368 | 112.1 | 8,796,490 | 5.48× | 99 |
| V2.0-04A | 128B 内联零堆分配（后台仍 `ofstream <<`） | 12.481 | 41.7（无背压） | 8,011,963 | 4.99× | 99 |
| **V2.0-04B (`shutdown`)** | **+ 后台 64KB 批量格式化与整块 `write()`** | **5.660** | **56.0** | **17,667,804** | **11.00×** | **76 (-98.9%)** |
| **V2.0-04B (`flush`)** | **+ 后台 64KB 批量格式化与整块 `write()`** | **4.796** | **47.6** | **20,851,557** | **12.98×** | — |
| 同轮对照：Sync (`flush`) | 单线程 `std::ofstream <<` | 7.669 | 76.7 | 13,038,704 | — | 1 |
| 同轮对照：Mutex V1.8 (`shutdown`) | 批量 `swap` + `std::string` + `ofstream <<` | 17.532 | 173.9 | 5,703,707 | — | 103 |

### 2. 提交延迟分布（P50 / P99 / P99.9，两次独立运行稳定区间）

| 场景 | Logger | P50 (ns) | **P99 (ns)** | **P99.9 (ns)** | 说明 |
| --- | --- | ---: | ---: | ---: | --- |
| 单生产者满速突发（100,000 条） | Sync (`flush`) | 54–55 | 94–102 | 5,873–5,969 | 每 ~8KB 触发 `write()` 系统调用 |
| 单生产者满速突发（100,000 条） | **SPSC V2.0 (`flush`)** | 74–78 | 367–399 | **452–458** | **P99.9 较 Sync 降低 ~13×** |
| 单生产者 500K QPS Open-Loop（50,000 条） | Sync (`flush`) | 79–80 | 4,675–4,739 | 9,187–9,767 | 8KB I/O 停顿引发排队级联 |
| 单生产者 500K QPS Open-Loop（50,000 条） | **SPSC V2.0 (`flush`)** | 421–425 | **1,043–1,107** | 8,881–9,653 | **Open-Loop P99 降低 ~4.3×** |
| 多生产者 P=4 满速突发（100,000 条） | Sync (external mutex) | 140–146 | 17,643–18,073 | 28,337–32,369 | 持锁执行格式化与 I/O |
| 多生产者 P=4 满速突发（100,000 条） | **Mutex V1.8 (`flush`)** | 522–680 | **7,086–8,704** | **17,676–25,318** | **P99 降低 51%–61%** |
| 多生产者 P=8 满速突发（100,000 条） | Sync (external mutex) | 1,072–1,355 | 30,726–47,034 | 49,116–76,043 | 高并发锁护航效应明显 |
| 多生产者 P=8 满速突发（100,000 条） | **Mutex V1.8 (`flush`)** | 1,638–2,172 | **13,168–16,079** | **22,401–27,286** | **P99 降 57%–66%，P99.9 降 54%–64%** |

### 3. MPSC 多生产者吞吐优化（V1.8 vs V1.7，100,000 条）

| 基准场景 | V1.7 Async（逐条加锁） | V1.8 Async（批量 `swap`） | V1.8 / V1.7 | V1.8 相对 Sync 对照组 |
| --- | ---: | ---: | ---: | ---: |
| 多生产者 P=2 | 1,855,653 logs/sec | 5,820,812 logs/sec | **3.14×** | **1.13×** |
| 多生产者 P=4 | 1,039,200 logs/sec | 4,692,503 logs/sec | **4.52×** | **1.01×** |
| 多生产者 P=8 | 951,090 logs/sec | 3,714,603 logs/sec | **3.91×** | **1.15×** |
| 背压 P=8 / 100,000 条（`shutdown`） | 932,592 logs/sec | 3,857,903 logs/sec | **4.14×** | **1.24×**（512–100k 全档反超） |

---

## 并发正确性与故障安全

项目共注册 **13 项 CTest 用例**，在 Release 与 ThreadSanitizer 构建下均全部通过：

- **基础与边界测试**：`logger_basic`、`async_logger_basic`、`spsc_ring_buffer`、`spsc_async_logger`——覆盖多生产者并发、满队列背压（20,000 条压测）、幂等 `shutdown()`、重复 `flush()`，以及消息长度边界（空 `string_view{}` / `""` / 1B / 127B / 128B 内联上限 / 129B 最小溢出 / 4KB / 70KB 超写缓冲阈值 / 背压交替重试）。
- **故障注入测试**：基于 Linux `/dev/full` 验证写入或刷新失败时异常向 `flush()`/`shutdown()` 与后续 `log()` 的可靠传播，并确保同批等待与背压等待线程全部释放（`async_flush_failure_*`、`releases_same_batch_*`、`async_logger_backpressure`）。
- **确定性线程交错测试**：通过零开销编译期 hook（`TINYLOG_SPSC_TEST_HOOKS`，默认构建完全编译消除）与 `std::latch` 精确复现 4 类竞态窗口：
  1. `spsc_rejects_log_after_flush_failure`：验证 `worker_failed_` 先于 `flush()` 异常交付可见，紧随失败 `flush()` 的 `log()` 必然被拒绝；
  2. `spsc_flush_push_after_worker_failed`：验证 `flush()` 注册与后台异常并发交错时不永久挂起；
  3. `spsc_shutdown_drains_after_empty_pop`：验证 worker 空出队后并发入队 + `shutdown()` 时的二次排空不丢日志；
  4. `spsc_backpressure_unblocked_by_worker_failure`：验证队列满载阻塞的生产者在后台故障时必然被唤醒并收到异常。

---

## 接口语义、约束与已知边界

### 接口语义

| 接口 | 行为说明 |
| --- | --- |
| 构造函数 `(path)` | 以追加模式打开日志文件并启动后台写线程；打开失败抛出 `std::runtime_error`。 |
| `log(level, message)` | 复制 `std::string_view` 内容入队，调用返回后无需继续保持原字符串生命周期；队列满时背压阻塞。 |
| `flush()` | 同步刷新屏障：等待此前入队的全部日志写入并刷新至文件流缓冲区；若发生 I/O 异常则向调用方抛出。 |
| `shutdown()` | 停止接收新任务，唤醒背压等待者，排空已入队任务并完成最终刷新后退出后台线程；支持顺序重复调用。 |
| 析构函数 | RAII 自动调用 `shutdown()` 并吞掉异常；若需感知退出阶段的 I/O 错误，请显式调用 `shutdown()`。 |

### 并发契约

- **`AsyncLogger`（MPSC）**：允许多个线程并发调用 `log()` / `flush()`；`shutdown()` 须串行调用，且对象析构前须确保所有生产者调用已结束。
- **`SpscAsyncLogger`（SPSC）**：要求严格单生产者线程串行调用 `log()` / `flush()` / `shutdown()`；多线程并发调用同一 `SpscAsyncLogger` 实例属于未定义行为。
- 后台 I/O 失败后，实例立即进入不可恢复故障态，丢弃未消费日志，所有等待中及后续的 `flush()` / `log()` 均抛出 `std::runtime_error`。

### 当前设计边界（明确非目标）

- **刷盘语义**：`flush()` 与 `shutdown()` 仅刷新至 OS page cache，不调用 `fsync()`，不提供机器断电持久化保证。
- **消息格式化**：当前接口直接接收 `Level` 与预格式化 `std::string_view`，暂不含时间戳采集与后台延迟格式化（Deferred Formatting）。
- **多生产者架构**：当前多生产者 `AsyncLogger` 为批量 `swap` 互斥锁实现，尚未升级为 Per-Thread SPSC 无锁聚合架构。

---

## 项目结构与文档索引

```text
.
├── include/tinylog/
│   ├── logger.h                 # 同步基线 Logger
│   ├── async_logger.h           # V1.8 MPSC 批量 swap 异步日志器
│   ├── spsc_ring_buffer.h       # V2.0 无锁 SPSC 环形队列（含批量出队与缓存索引）
│   └── spsc_async_logger.h      # V2.0 无锁 SPSC 异步日志器（128B 零堆分配 + 64KB 写缓冲）
├── src/                         # 核心实现
├── tests/                       # 单元、故障注入与确定性交错测试（13 项 CTest）
├── benchmarks/                  # 吞吐、背压与 P50/P99/P99.9 延迟基准
├── examples/                    # 同步/异步最小使用示例
└── docs/                        # 各版本设计与性能演进归档
```

### 设计与性能归档文档

- [V1.6 异步 `flush()` 故障复盘](docs/v1.6-flush-failure.md)
- [V1.7 Logger 性能基线](docs/benchmarks_v1.7.md)
- [V1.8 Logger 性能与验证归档](docs/benchmarks_v1.8.md)
- [V2.0-01 SPSC 无锁环形队列设计归档](docs/v2.0-spsc-ring-buffer.md)
- [V2.0-02 SpscAsyncLogger 架构与基线归档](docs/v2.0-spsc-async-logger.md)
- [V2.0-03 按需唤醒、缓存索引与批量出队优化归档](docs/v2.0-spsc-optimization.md)
- [V2.0-04 零堆分配内联槽位与 64KB 批量写入归档](docs/v2.0-zero-alloc-and-batch-write.md)
- [V2.0 提交延迟分布基准归档（P50 / P99 / P99.9）](docs/v2.0-latency-benchmark.md)

---

## 后续演进路线

- [ ] **V2.1 Per-Thread SPSC 架构 + 后台轮询/混合自旋**：消除生产者热路径 `futex_wake` 与多生产者全局锁，将稳态 500K QPS 与 8 生产者 P99 延迟进一步压低至百纳秒级。
- [ ] **V2.2 变长无锁字节环形缓冲 + 延迟格式化**：结合 `rdtsc` 时间戳与后台参数解码，消除热路径格式化开销与定长槽位空间浪费。
- [ ] **V2.3 生产级背压与系统调优**：支持可配置背压策略（`Block` / `DropOldest` / `DropNewest` + 丢弃统计）、POSIX `write()` 直写与后台线程 CPU 亲和性绑定。

---

## License

本项目采用 [MIT License](LICENSE) 开源许可。

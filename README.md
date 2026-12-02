# C++ Async Logger (TinyLog) V2.0

基于 C++20 实现的高性能异步日志库，提供三种实现以便在统一口径下进行对照测试与演进验证：

- **`Logger`**（同步基线）：在调用线程直接写入 `std::ofstream`，用于对照基准。
- **`AsyncLogger`**（V1.8 多生产者 MPSC）：基于 `std::mutex` + `std::condition_variable` 与预分配 `std::vector<Task>` 批量 `swap` 模型，支持多生产者并发写入、锁外构造与按需唤醒。
- **`SpscAsyncLogger`**（V2.0 单生产者无锁 SPSC）：基于自研 2 的幂次无锁环形缓冲区 `SpscRingBuffer`（acquire/release 内存序 + 缓存行隔离 + 双侧缓存索引 + 批量出队），配合 32 位 futex 按需唤醒、128B 内联零堆分配槽位（超长消息自动 `overflow` 兜底）以及后台 64KB 批量格式化与整块 `write()`。

三者均以追加模式打开文件，统一输出 `[INFO] message`（随 `Level` 变化）格式，并支持同步 `flush()` 屏障、安全 `shutdown()` 排空以及写入/刷新异常向调用方可靠传播。

## 构建、测试与基准运行

需要 CMake 3.20 或更新版本，以及支持 C++20 的编译器和标准库。故障回归测试使用 Linux 的 `/dev/full` 模拟文件写入和刷新失败。

### Release 构建与全量测试（13 项 CTest）

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

### ThreadSanitizer 并发检测

```sh
cmake -S . -B build-tsan -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DCMAKE_CXX_FLAGS='-fsanitize=thread -fno-omit-frame-pointer'
cmake --build build-tsan --parallel
ctest --test-dir build-tsan --output-on-failure
ctest --test-dir build-tsan -R '^spsc_' --repeat until-fail:25 --output-on-failure
```

### 可执行目标一览

- **静态库与示例**：`async_logger` 提供 `Logger`、`AsyncLogger`、`SpscAsyncLogger`；`logger_demo` 与 `async_logger_demo` 演示基本用法。
- **测试（13 项 CTest）**：
  - `logger_test`、`async_logger_test`、`async_flush_failure_test`（7 项）：同步基线、MPSC 多生产者并发、背压、故障传播与同批等待唤醒。
  - `spsc_ring_buffer_test`、`spsc_async_logger_test`（2 项）：无锁环形队列单/多线程及批量出队、SPSC 背压、`flush()`/`shutdown()`、消息长度边界（空视图/128B 内联/129B 溢出/70KB 超写缓冲）与 `/dev/full` 故障。
  - `spsc_interleaving_test`（4 项）：基于零开销编译期 hook 的确定性线程交错测试，覆盖 `flush()` 失败后的可见性顺序、并发故障竞态、`shutdown()` 二次排空与背压失败唤醒。
- **性能基准（Release `-O3 -DNDEBUG`）**：
  - `tinylog_spsc_bench`：Sync vs Mutex V1.8 vs SPSC V2.0 单生产者多梯度吞吐对比。
  - `tinylog_latency_bench`：单/多生产者逐条提交延迟分布（P50 / P90 / P99 / P99.9 / Max，含 Open-Loop Coordinated Omission 修正）。
  - `tinylog_single_producer_bench`、`tinylog_multi_producer_bench`、`tinylog_backpressure_bench`：V1.7/V1.8 单/多生产者及背压对照基准。

## 性能演进与实测结果

以下数据均基于 Release `-O3 -DNDEBUG -std=c++20`、64 字节 payload、写入 OS page cache（不含 `fsync()`）并在每轮正式测量校验行数的条件下采集。

### 1. V2.0 SPSC 单生产者全链路优化（100,000 条，9 轮轮换中位数）

| 阶段 | 核心改动 | T_total (ms) | Submit (ns/log) | 吞吐量 (logs/sec) | 相对初版 | 自愿上下文切换（单次） |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| V2.0-02 | 初版无锁 SPSC + 逐条 `notify_one` | 62.270 | 620.9 | 1,605,910 | 1.00× | 6,830 |
| V2.0-03A | 32 位 futex + `alignas(64)` + 按需/批通知 | 32.090 | 319.8 | 3,116,263 | 1.94× | 1,192 |
| V2.0-03B | 双侧缓存对侧索引 + `try_pop_batch` | 11.368 | 112.1 | 8,796,490 | 5.48× | 99 |
| V2.0-04A | 128B 内联零堆分配（后台仍 `ofstream <<`） | 12.481 | 41.7（无背压） | 8,011,963 | 4.99× | 99 |
| **V2.0-04B (`shutdown`)** | **+ 后台 64KB 批量格式化与整块 `write()`** | **5.660** | **56.0** | **17,667,804** | **11.00×** | **76（-98.9%）** |
| **V2.0-04B (`flush`)** | **+ 后台 64KB 批量格式化与整块 `write()`** | **4.796** | **47.6** | **20,851,557** | **12.98×** | — |
| 同轮对照：Sync (`flush`) | 单线程 `std::ofstream <<` | 7.669 | 76.7 | 13,038,704 | — | 1 |
| 同轮对照：Mutex V1.8 (`shutdown`) | 批量 `swap` + `std::string` + `ofstream <<` | 17.532 | 173.9 | 5,703,707 | — | 103 |

### 2. 提交延迟分布（P50 / P99 / P99.9，两次独立运行区间）

| 场景 | Logger | P50 (ns) | **P99 (ns)** | **P99.9 (ns)** |
| --- | --- | ---: | ---: | ---: |
| 单生产者满速突发（100,000 条） | Sync (`flush`) | 54–55 | 94–102 | 5,873–5,969 (~5.9 µs) |
| 单生产者满速突发（100,000 条） | **SPSC V2.0 (`flush`)** | 74–78 | 367–399 | **452–458 (~0.45 µs, -13×)** |
| 单生产者 500K QPS Open-Loop（50,000 条） | Sync (`flush`) | 79–80 | 4,675–4,739 (~4.7 µs) | 9,187–9,767 |
| 单生产者 500K QPS Open-Loop（50,000 条） | **SPSC V2.0 (`flush`)** | 421–425 | **1,043–1,107 (~1.1 µs, -4.3×)** | 8,881–9,653 |
| 多生产者 P=4 满速突发（100,000 条） | Sync (external mutex) | 140–146 | 17,643–18,073 (~18 µs) | 28,337–32,369 |
| 多生产者 P=4 满速突发（100,000 条） | **Mutex V1.8 (`flush`)** | 522–680 | **7,086–8,704 (-51%–61%)** | **17,676–25,318** |
| 多生产者 P=8 满速突发（100,000 条） | Sync (external mutex) | 1,072–1,355 | 30,726–47,034 (~31–47 µs) | 49,116–76,043 |
| 多生产者 P=8 满速突发（100,000 条） | **Mutex V1.8 (`flush`)** | 1,638–2,172 | **13,168–16,079 (-57%–66%)** | **22,401–27,286 (-54%–64%)** |

*(详细分析与 `steady_clock::now()` 基线见 [V2.0 延迟基准归档](docs/v2.0-latency-benchmark.md)。)*

### 3. V1.8 MPSC 多生产者吞吐优化（100,000 条）

| 基准场景 | V1.7 Async | V1.8 Async | V1.8 / V1.7 | V1.8 相对 Sync 对照组 |
| --- | ---: | ---: | ---: | ---: |
| 多生产者 P=2 | 1,855,653 logs/sec | 5,820,812 logs/sec | **3.14×** | **1.13×**（反超外部加锁 Sync） |
| 多生产者 P=4 | 1,039,200 logs/sec | 4,692,503 logs/sec | **4.52×** | **1.01×**（反超外部加锁 Sync） |
| 多生产者 P=8 | 951,090 logs/sec | 3,714,603 logs/sec | **3.91×** | **1.15×**（反超外部加锁 Sync） |
| 背压 P=8 / 100,000 条（`shutdown`） | 932,592 logs/sec | 3,857,903 logs/sec | **4.14×** | **1.24×**（512–100k 全档反超 Sync） |

## 接口语义与并发约束

| 接口 | 调用行为 |
| --- | --- |
| `AsyncLogger(path)` / `SpscAsyncLogger(path)` | 以追加模式打开日志文件并启动单个后台写线程；文件打开失败时抛出 `std::runtime_error`。 |
| `log(level, message)` | 复制消息内容入队（`SpscAsyncLogger` 对 $\le 128$ B 消息零堆分配、超长自动落入 `overflow`），调用方只需在调用期间保持 `std::string_view` 有效。队列满时背压阻塞直至有空位或停止。 |
| `flush()` | 同步刷新屏障：入队刷新请求并等待后台写完先前所有日志且刷新文件流缓冲区；若写入或刷新失败则向调用方传播异常。 |
| `shutdown()` | 停止接收新任务，唤醒背压等待者，等待后台线程排空已入队任务、执行最终刷新并退出。可顺序重复调用，已发生的后台故障仍会抛出。 |
| `~AsyncLogger()` / `~SpscAsyncLogger()` | RAII 自动执行 `shutdown()` 并吞掉异常；需观测退出阶段 I/O 错误时应显式调用 `shutdown()`。 |

**并发契约**：
- **`AsyncLogger`（MPSC）**：支持多线程并发调用 `log()` 与 `flush()`；`shutdown()` 须串行调用，且需在所有成员调用结束后销毁对象。
- **`SpscAsyncLogger`（SPSC）**：要求严格单生产者线程串行调用 `log()` / `flush()` / `shutdown()`（与后台单消费者构成 SPSC）；内部通过 `std::atomic` 与 `seq_cst` Dekker 栅栏协调唤醒与异常可见性。
- 后台 I/O 失败后实例进入故障状态：已等待或新发起的 `flush()` 及后续 `log()` 均抛出 `std::runtime_error`，避免永久阻塞。`flush()`/`shutdown()` 刷至 OS page cache，不提供断电持久化保证。

## 文档索引

- [V1.6 异步 `flush()` 故障复盘](docs/v1.6-flush-failure.md)
- [V1.7 Logger 性能基线](docs/benchmarks_v1.7.md)
- [V1.8 Logger 性能与验证归档](docs/benchmarks_v1.8.md)
- [V2.0-01 SPSC 无锁环形队列设计归档](docs/v2.0-spsc-ring-buffer.md)
- [V2.0-02 SpscAsyncLogger 架构与基线归档](docs/v2.0-spsc-async-logger.md)
- [V2.0-03 按需唤醒、缓存索引与批量出队优化归档](docs/v2.0-spsc-optimization.md)
- [V2.0-04 零堆分配内联槽位与 64KB 批量写入归档](docs/v2.0-zero-alloc-and-batch-write.md)
- [V2.0 提交延迟分布基准归档（P50 / P99 / P99.9）](docs/v2.0-latency-benchmark.md)

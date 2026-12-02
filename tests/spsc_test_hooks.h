#pragma once

namespace tinylog::spsc_test {

void before_flush_try_push();
void before_log_space_wait();
void before_sink_log();
void after_empty_pop_before_stopping();
void after_shutdown_stopping_set();
void after_flush_exception_delivered();

} // namespace tinylog::spsc_test

#pragma once

#include "duckdb/common/exception.hpp"
#include "duckdb/main/client_context.hpp"
#include "odbc_types.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace duckdb {

using ODBCCancelHandleFn = SQLRETURN (*)(SQLSMALLINT, SQLHANDLE);

struct ODBCCancelPolicy {
	int64_t poll_interval_ms = 25;
	int64_t retry_delay_1_ms = 1000;
	int64_t retry_delay_2_ms = 2000;
	int64_t retry_delay_steady_ms = 5000;
	int max_cancel_attempts = 8;
	int64_t stall_warn_ms = 5000;
	int64_t slow_complete_ms = 2000;

	int64_t RetryDelayMs(int attempts_done) const noexcept {
		if (attempts_done <= 1) {
			return retry_delay_1_ms;
		}
		if (attempts_done == 2) {
			return retry_delay_2_ms;
		}
		return retry_delay_steady_ms;
	}
};

struct ActiveODBCStatementEntry {
	static constexpr int CANCEL_RC_UNSET = -999;

	std::mutex cancel_mu;
	ClientContext *ctx = nullptr;
	SQLHSTMT stmt = SQL_NULL_HSTMT;
	bool has_deadline = false;
	std::chrono::steady_clock::time_point deadline {};
	std::atomic<bool> cancel_dispatched {false};
	std::atomic<bool> interrupted {false};
	std::atomic<bool> timed_out {false};
	std::atomic<bool> active {true};

	std::atomic<const char *> stage {"unknown"};
	std::atomic<bool> cancel_inflight {false};
	std::atomic<int> cancel_attempts {0};
	std::atomic<int> cancel_last_rc {CANCEL_RC_UNSET};
	std::atomic<int64_t> cancel_last_call_ms {-1};
	std::atomic<int64_t> cancel_first_at_ns {0};
	std::atomic<int64_t> last_dispatch_at_ns {0};
	std::atomic<bool> slow_cancel_logged {false};
};

inline int64_t ODBCSteadyNowNs() noexcept {
	return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
	    .count();
}

inline const char *ODBCSafeStage(const char *stage) noexcept {
	return (stage && stage[0] != '\0') ? stage : "unknown";
}

inline const char *ODBCCancelReason(const ActiveODBCStatementEntry &entry) noexcept {
	if (entry.interrupted.load(std::memory_order_acquire)) {
		return "interrupt";
	}
	if (entry.timed_out.load(std::memory_order_acquire)) {
		return "timeout";
	}
	return "unknown";
}

// Single background dispatcher watching active ODBC statements across all
// connections and dispatching SQLCancelHandle within 25ms when DuckDB cancels or
// a per-statement deadline expires. Sleeps with zero CPU overhead when idle,
// never blocks its polling thread on driver cancellation calls, retries
// boundedly if a statement stays active, and emits low-noise structured slow
// cancel diagnostics to stderr without SQL text or credentials.
class ODBCInterruptDispatcher {
public:
	static ODBCInterruptDispatcher &Instance() {
		static ODBCInterruptDispatcher instance;
		return instance;
	}

	void SetPolicyForTesting(const ODBCCancelPolicy &p) {
		{
			std::lock_guard<std::mutex> lock(policy_mu);
			policy = p;
		}
		cv.notify_all();
	}

	void ResetPolicyForTesting() {
		{
			std::lock_guard<std::mutex> lock(policy_mu);
			policy = ODBCCancelPolicy {};
		}
		cv.notify_all();
	}

	ODBCCancelPolicy GetPolicy() const {
		std::lock_guard<std::mutex> lock(policy_mu);
		return policy;
	}

	void SetCancelHandleForTesting(ODBCCancelHandleFn fn) {
		std::lock_guard<std::mutex> lock(policy_mu);
		cancel_handle_fn = fn ? fn : &SQLCancelHandle;
	}

	ODBCCancelHandleFn GetCancelHandle() const {
		std::lock_guard<std::mutex> lock(policy_mu);
		return cancel_handle_fn;
	}

	void Register(const std::shared_ptr<ActiveODBCStatementEntry> &entry) {
		if (!entry) {
			return;
		}
		{
			std::lock_guard<std::mutex> lock(registry_mu);
			if (!thread_started && !stopping) {
				thread_started = true;
				worker = std::thread([this] { Run(); });
			}
			entries.push_back(entry);
		}
		cv.notify_one();
	}

	void Unregister(const std::shared_ptr<ActiveODBCStatementEntry> &entry) {
		if (!entry) {
			return;
		}
		bool now_empty = false;
		{
			std::lock_guard<std::mutex> lock(registry_mu);
			entries.erase(std::remove(entries.begin(), entries.end(), entry), entries.end());
			now_empty = entries.empty();
		}
		if (now_empty) {
			cv.notify_one();
		}
	}

	~ODBCInterruptDispatcher() {
		{
			std::lock_guard<std::mutex> lock(registry_mu);
			stopping = true;
		}
		cv.notify_all();
		if (worker.joinable()) {
			worker.join();
		}
	}

private:
	static constexpr int MAX_INFLIGHT_CANCELS = 64;

	ODBCInterruptDispatcher() = default;
	ODBCInterruptDispatcher(const ODBCInterruptDispatcher &) = delete;
	ODBCInterruptDispatcher &operator=(const ODBCInterruptDispatcher &) = delete;

	void Run() {
		while (true) {
			std::vector<std::shared_ptr<ActiveODBCStatementEntry>> snapshot;
			{
				std::unique_lock<std::mutex> lock(registry_mu);
				cv.wait(lock, [this] { return stopping || !entries.empty(); });
				if (stopping) {
					return;
				}
				snapshot = entries;
			}
			const auto current_policy = GetPolicy();
			const auto cancel_fn = GetCancelHandle();
			std::vector<std::shared_ptr<ActiveODBCStatementEntry>> to_cancel;
			auto now = std::chrono::steady_clock::now();
			const int64_t now_ns =
			    std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
			for (auto &entry : snapshot) {
				if (!entry->active.load(std::memory_order_acquire)) {
					continue;
				}
				if (!entry->cancel_dispatched.load(std::memory_order_acquire)) {
					// Hold cancel_mu briefly to inspect ctx/deadline and mark dispatch.
					// Detached cancel workers reacquire cancel_mu around SQLCancelHandle
					// so ~ODBCStatementCancelGuard guarantees neither ctx nor stmt can
					// be torn down concurrently.
					std::lock_guard<std::mutex> cancel_lock(entry->cancel_mu);
					if (!entry->active.load(std::memory_order_acquire) ||
					    entry->cancel_dispatched.load(std::memory_order_acquire)) {
						continue;
					}
					bool expired = entry->has_deadline && now >= entry->deadline;
					bool is_interrupted = entry->ctx && entry->ctx->IsInterrupted();
					if (expired || is_interrupted) {
						if (is_interrupted) {
							entry->interrupted.store(true, std::memory_order_release);
						}
						if (expired) {
							entry->timed_out.store(true, std::memory_order_release);
						}
						int64_t expected_zero = 0;
						entry->cancel_first_at_ns.compare_exchange_strong(expected_zero, now_ns,
						                                                  std::memory_order_acq_rel);
						entry->cancel_dispatched.store(true, std::memory_order_release);
						to_cancel.push_back(entry);
					}
					continue;
				}

				const int64_t first_ns = entry->cancel_first_at_ns.load(std::memory_order_acquire);
				if (first_ns > 0) {
					const int64_t wait_ms = (now_ns - first_ns) / 1000000LL;
					if (wait_ms >= current_policy.stall_warn_ms &&
					    !entry->slow_cancel_logged.load(std::memory_order_acquire) &&
					    !entry->slow_cancel_logged.exchange(true, std::memory_order_acq_rel)) {
						std::fprintf(
						    stderr,
						    "odbc cancel slow stage=%s reason=%s cancel_wait_ms=%lld attempts=%d cancel_inflight=%s "
						    "last_rc=%d last_call_ms=%lld\n",
						    ODBCSafeStage(entry->stage.load(std::memory_order_acquire)), ODBCCancelReason(*entry),
						    static_cast<long long>(wait_ms < 0 ? 0 : wait_ms),
						    entry->cancel_attempts.load(std::memory_order_acquire),
						    entry->cancel_inflight.load(std::memory_order_acquire) ? "true" : "false",
						    entry->cancel_last_rc.load(std::memory_order_acquire),
						    static_cast<long long>(entry->cancel_last_call_ms.load(std::memory_order_acquire)));
						std::fflush(stderr);
					}
				}

				const int attempts_done = entry->cancel_attempts.load(std::memory_order_acquire);
				if (!entry->cancel_inflight.load(std::memory_order_acquire) &&
				    attempts_done < current_policy.max_cancel_attempts) {
					const int64_t last_ns = entry->last_dispatch_at_ns.load(std::memory_order_acquire);
					const int64_t required_delay_ns = current_policy.RetryDelayMs(attempts_done) * 1000000LL;
					if (last_ns == 0 || (now_ns - last_ns) >= required_delay_ns) {
						to_cancel.push_back(entry);
					}
				}
			}
			snapshot.clear();
			for (auto &entry : to_cancel) {
				bool expected_inflight = false;
				if (!entry->cancel_inflight.compare_exchange_strong(expected_inflight, true,
				                                                    std::memory_order_acq_rel)) {
					continue;
				}
				if (inflight_cancels->fetch_add(1, std::memory_order_acq_rel) < MAX_INFLIGHT_CANCELS) {
					entry->last_dispatch_at_ns.store(ODBCSteadyNowNs(), std::memory_order_release);
					try {
						auto counter = inflight_cancels;
						std::thread([counter, entry, cancel_fn] {
							struct WorkerGuard {
								std::shared_ptr<std::atomic<int>> count;
								std::shared_ptr<ActiveODBCStatementEntry> entry_ref;
								~WorkerGuard() {
									// Refresh cooldown on exit so a slow SQLCancelHandle cannot trigger an
									// immediate back-to-back retry on the very next poll tick.
									entry_ref->last_dispatch_at_ns.store(ODBCSteadyNowNs(), std::memory_order_release);
									entry_ref->cancel_inflight.store(false, std::memory_order_release);
									count->fetch_sub(1, std::memory_order_acq_rel);
								}
							} worker_guard {counter, entry};
							std::lock_guard<std::mutex> lock(entry->cancel_mu);
							if (!entry->active.load(std::memory_order_acquire)) {
								return;
							}
							entry->cancel_attempts.fetch_add(1, std::memory_order_acq_rel);
							const auto call_started = std::chrono::steady_clock::now();
							SQLRETURN rc = cancel_fn(SQL_HANDLE_STMT, entry->stmt);
							const int64_t call_ms =
							    std::chrono::duration_cast<std::chrono::milliseconds>(
							        std::chrono::steady_clock::now() - call_started)
							        .count();
							entry->cancel_last_rc.store(static_cast<int>(rc), std::memory_order_release);
							entry->cancel_last_call_ms.store(call_ms < 0 ? 0 : call_ms, std::memory_order_release);
						}).detach();
					} catch (...) {
						entry->cancel_inflight.store(false, std::memory_order_release);
						inflight_cancels->fetch_sub(1, std::memory_order_acq_rel);
						if (entry->cancel_attempts.load(std::memory_order_acquire) == 0) {
							entry->cancel_dispatched.store(false, std::memory_order_release);
						}
					}
				} else {
					entry->cancel_inflight.store(false, std::memory_order_release);
					inflight_cancels->fetch_sub(1, std::memory_order_acq_rel);
					if (entry->cancel_attempts.load(std::memory_order_acquire) == 0) {
						entry->cancel_dispatched.store(false, std::memory_order_release);
					}
				}
			}
			{
				const int64_t poll_ms = current_policy.poll_interval_ms > 0 ? current_policy.poll_interval_ms : 25;
				std::unique_lock<std::mutex> lock(registry_mu);
				if (stopping) {
					return;
				}
				cv.wait_for(lock, std::chrono::milliseconds(poll_ms), [this] { return stopping || entries.empty(); });
			}
		}
	}

	mutable std::mutex policy_mu;
	ODBCCancelPolicy policy {};
	ODBCCancelHandleFn cancel_handle_fn = &SQLCancelHandle;

	std::mutex registry_mu;
	std::condition_variable cv;
	std::vector<std::shared_ptr<ActiveODBCStatementEntry>> entries;
	std::shared_ptr<std::atomic<int>> inflight_cancels = std::make_shared<std::atomic<int>>(0);
	bool thread_started = false;
	bool stopping = false;
	std::thread worker;
};

class ODBCStatementCancelGuard {
public:
	// stage_p must have static storage duration (for example, a string literal).
	ODBCStatementCancelGuard(ClientContext *ctx_p, SQLHSTMT stmt_p, uint32_t timeout_seconds = 0,
	                         const char *stage_p = "unknown")
	    : ODBCStatementCancelGuard(
	          ctx_p, stmt_p, timeout_seconds > 0,
	          timeout_seconds > 0 ? (std::chrono::steady_clock::now() + std::chrono::seconds(timeout_seconds))
	                              : std::chrono::steady_clock::time_point {},
	          stage_p) {
	}

	// stage_p must have static storage duration (for example, a string literal).
	ODBCStatementCancelGuard(ClientContext *ctx_p, SQLHSTMT stmt_p, bool has_deadline_p,
	                         std::chrono::steady_clock::time_point deadline_p, const char *stage_p = "unknown")
	    : ctx(ctx_p), has_deadline(has_deadline_p), deadline(deadline_p) {
		if (ctx && ctx->IsInterrupted()) {
			throw InterruptException();
		}
		if (has_deadline && std::chrono::steady_clock::now() >= deadline) {
			timed_out_at_start = true;
			return;
		}
		if (stmt_p != SQL_NULL_HSTMT && (ctx != nullptr || has_deadline)) {
			entry = std::make_shared<ActiveODBCStatementEntry>();
			entry->ctx = ctx;
			entry->stmt = stmt_p;
			entry->has_deadline = has_deadline;
			entry->deadline = deadline;
			entry->stage.store(ODBCSafeStage(stage_p), std::memory_order_release);
			ODBCInterruptDispatcher::Instance().Register(entry);
		}
	}

	~ODBCStatementCancelGuard() {
		if (!entry) {
			return;
		}
		entry->active.store(false, std::memory_order_release);
		ODBCInterruptDispatcher::Instance().Unregister(entry);
		// Drain any in-flight check or SQLCancelHandle before stmt or ctx can become invalid.
		{
			std::lock_guard<std::mutex> drain(entry->cancel_mu);
		}
		const int64_t first_ns = entry->cancel_first_at_ns.load(std::memory_order_acquire);
		if (first_ns > 0) {
			const auto policy = ODBCInterruptDispatcher::Instance().GetPolicy();
			const int64_t delay_ms = (ODBCSteadyNowNs() - first_ns) / 1000000LL;
			if (delay_ms >= policy.slow_complete_ms) {
				std::fprintf(stderr,
				             "odbc cancel completed stage=%s reason=%s cancel_delay_ms=%lld attempts=%d "
				             "last_rc=%d last_call_ms=%lld\n",
				             ODBCSafeStage(entry->stage.load(std::memory_order_acquire)), ODBCCancelReason(*entry),
				             static_cast<long long>(delay_ms < 0 ? 0 : delay_ms),
				             entry->cancel_attempts.load(std::memory_order_acquire),
				             entry->cancel_last_rc.load(std::memory_order_acquire),
				             static_cast<long long>(entry->cancel_last_call_ms.load(std::memory_order_acquire)));
				std::fflush(stderr);
			}
		}
	}

	ODBCStatementCancelGuard(const ODBCStatementCancelGuard &) = delete;
	ODBCStatementCancelGuard &operator=(const ODBCStatementCancelGuard &) = delete;

	// stage_p must have static storage duration (for example, a string literal).
	void SetStage(const char *stage_p) noexcept {
		if (entry) {
			entry->stage.store(ODBCSafeStage(stage_p), std::memory_order_release);
		}
	}

	bool WasInterrupted() const {
		if (entry && entry->interrupted.load(std::memory_order_acquire)) {
			return true;
		}
		return ctx != nullptr && ctx->IsInterrupted();
	}

	bool WasTimedOut() const {
		if (WasInterrupted()) {
			return false;
		}
		if (timed_out_at_start || (entry && entry->timed_out.load(std::memory_order_acquire))) {
			return true;
		}
		return has_deadline && std::chrono::steady_clock::now() >= deadline;
	}

	void ThrowIfInterrupted() const {
		if (WasInterrupted()) {
			throw InterruptException();
		}
	}

	void ThrowIfInterruptedOrTimedOut(const char *stage) const {
		if (WasInterrupted()) {
			throw InterruptException();
		}
		if (WasTimedOut()) {
			throw Exception(ExceptionType::INTERRUPT,
			                std::string("ODBC query timed out during ") + (stage ? stage : "unknown"));
		}
	}

private:
	ClientContext *ctx = nullptr;
	bool has_deadline = false;
	std::chrono::steady_clock::time_point deadline {};
	bool timed_out_at_start = false;
	std::shared_ptr<ActiveODBCStatementEntry> entry;
};

} // namespace duckdb

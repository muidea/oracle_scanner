#pragma once

#include "duckdb/common/exception.hpp"
#include "duckdb/main/client_context.hpp"
#include "odbc_types.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

namespace duckdb {

struct ActiveODBCStatementEntry {
	std::mutex cancel_mu;
	ClientContext *ctx = nullptr;
	SQLHSTMT stmt = SQL_NULL_HSTMT;
	bool has_deadline = false;
	std::chrono::steady_clock::time_point deadline {};
	std::atomic<bool> cancel_dispatched {false};
	std::atomic<bool> interrupted {false};
	std::atomic<bool> timed_out {false};
	std::atomic<bool> active {true};
};

// Single background dispatcher watching active ODBC statements across all
// connections and dispatching SQLCancelHandle within 25ms when DuckDB cancels or
// a per-statement deadline expires. Sleeps with zero CPU overhead when idle and
// never blocks its polling thread on driver cancellation calls.
class ODBCInterruptDispatcher {
public:
	static ODBCInterruptDispatcher &Instance() {
		static ODBCInterruptDispatcher instance;
		return instance;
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
			std::vector<std::shared_ptr<ActiveODBCStatementEntry>> to_cancel;
			auto now = std::chrono::steady_clock::now();
			for (auto &entry : snapshot) {
				if (!entry->active.load(std::memory_order_acquire) ||
				    entry->cancel_dispatched.load(std::memory_order_acquire)) {
					continue;
				}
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
					entry->cancel_dispatched.store(true, std::memory_order_release);
					to_cancel.push_back(entry);
				}
			}
			snapshot.clear();
			for (auto &entry : to_cancel) {
				if (inflight_cancels->fetch_add(1, std::memory_order_acq_rel) < MAX_INFLIGHT_CANCELS) {
					try {
						auto counter = inflight_cancels;
						std::thread([counter, entry] {
							struct CounterGuard {
								std::shared_ptr<std::atomic<int>> count;
								~CounterGuard() {
									count->fetch_sub(1, std::memory_order_acq_rel);
								}
							} counter_guard {counter};
							std::lock_guard<std::mutex> lock(entry->cancel_mu);
							if (!entry->active.load(std::memory_order_acquire)) {
								return;
							}
							SQLCancelHandle(SQL_HANDLE_STMT, entry->stmt);
						}).detach();
					} catch (...) {
						inflight_cancels->fetch_sub(1, std::memory_order_acq_rel);
						entry->cancel_dispatched.store(false, std::memory_order_release);
					}
				} else {
					inflight_cancels->fetch_sub(1, std::memory_order_acq_rel);
					entry->cancel_dispatched.store(false, std::memory_order_release);
				}
			}
			{
				std::unique_lock<std::mutex> lock(registry_mu);
				if (stopping) {
					return;
				}
				cv.wait_for(lock, std::chrono::milliseconds(25), [this] { return stopping || entries.empty(); });
			}
		}
	}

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
	ODBCStatementCancelGuard(ClientContext *ctx_p, SQLHSTMT stmt_p, uint32_t timeout_seconds = 0)
	    : ODBCStatementCancelGuard(
	          ctx_p, stmt_p, timeout_seconds > 0,
	          timeout_seconds > 0 ? (std::chrono::steady_clock::now() + std::chrono::seconds(timeout_seconds))
	                              : std::chrono::steady_clock::time_point {}) {
	}

	ODBCStatementCancelGuard(ClientContext *ctx_p, SQLHSTMT stmt_p, bool has_deadline_p,
	                         std::chrono::steady_clock::time_point deadline_p)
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
		std::lock_guard<std::mutex> drain(entry->cancel_mu);
	}

	ODBCStatementCancelGuard(const ODBCStatementCancelGuard &) = delete;
	ODBCStatementCancelGuard &operator=(const ODBCStatementCancelGuard &) = delete;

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

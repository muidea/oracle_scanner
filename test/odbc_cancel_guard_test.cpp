#include "odbc_cancel_guard.hpp"

#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <unistd.h>

using namespace duckdb;

namespace {

struct FakeCancelState {
	std::mutex mu;
	std::condition_variable cv;
	std::atomic<int> calls {0};
	std::atomic<int> concurrent_calls {0};
	std::atomic<int> max_concurrent {0};
	std::atomic<bool> block {false};
	std::atomic<bool> entered {false};
	bool release = false;
	SQLRETURN rc = SQL_SUCCESS;

	void Reset() {
		std::lock_guard<std::mutex> lock(mu);
		calls.store(0);
		concurrent_calls.store(0);
		max_concurrent.store(0);
		block.store(false);
		entered.store(false);
		release = false;
		rc = SQL_SUCCESS;
	}

	void Release() {
		{
			std::lock_guard<std::mutex> lock(mu);
			release = true;
		}
		cv.notify_all();
	}
};

FakeCancelState g_cancel_state;

SQLRETURN FakeCancelHandle(SQLSMALLINT handle_type, SQLHANDLE handle) {
	(void)handle_type;
	(void)handle;
	int cur = g_cancel_state.concurrent_calls.fetch_add(1) + 1;
	int prev_max = g_cancel_state.max_concurrent.load();
	while (cur > prev_max && !g_cancel_state.max_concurrent.compare_exchange_weak(prev_max, cur)) {
	}
	g_cancel_state.calls.fetch_add(1);
	g_cancel_state.entered.store(true);
	g_cancel_state.cv.notify_all();
	if (g_cancel_state.block.load()) {
		std::unique_lock<std::mutex> lock(g_cancel_state.mu);
		g_cancel_state.cv.wait(lock, [] { return g_cancel_state.release; });
	}
	g_cancel_state.concurrent_calls.fetch_sub(1);
	return g_cancel_state.rc;
}

class StderrCapture {
public:
	StderrCapture() {
		std::fflush(stderr);
		saved_fd = dup(STDERR_FILENO);
		int ret = pipe(pipe_fds);
		assert(ret == 0);
		(void)ret;
		dup2(pipe_fds[1], STDERR_FILENO);
		close(pipe_fds[1]);
	}

	std::string Finish() {
		if (finished) {
			return captured;
		}
		finished = true;
		std::fflush(stderr);
		dup2(saved_fd, STDERR_FILENO);
		close(saved_fd);
		char buf[1024];
		ssize_t n;
		while ((n = read(pipe_fds[0], buf, sizeof(buf))) > 0) {
			captured.append(buf, static_cast<size_t>(n));
		}
		close(pipe_fds[0]);
		return captured;
	}

	~StderrCapture() {
		if (!finished) {
			Finish();
		}
	}

private:
	int saved_fd = -1;
	int pipe_fds[2] = {-1, -1};
	bool finished = false;
	std::string captured;
};

void Require(bool cond, const std::string &msg) {
	if (!cond) {
		std::cerr << "FAIL: " << msg << std::endl;
		std::exit(1);
	}
}

bool WaitForCalls(int target, int timeout_ms) {
	auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
	while (std::chrono::steady_clock::now() < end) {
		if (g_cancel_state.calls.load() >= target) {
			return true;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	return g_cancel_state.calls.load() >= target;
}

void TestFastCancelNoSlowLog() {
	g_cancel_state.Reset();
	ODBCCancelPolicy policy;
	policy.poll_interval_ms = 5;
	policy.retry_delay_1_ms = 200;
	policy.retry_delay_2_ms = 200;
	policy.retry_delay_steady_ms = 200;
	policy.max_cancel_attempts = 4;
	policy.stall_warn_ms = 120;
	policy.slow_complete_ms = 120;
	auto &dispatcher = ODBCInterruptDispatcher::Instance();
	dispatcher.SetCancelHandleForTesting(&FakeCancelHandle);
	dispatcher.SetPolicyForTesting(policy);

	int dummy_stmt = 1;
	StderrCapture capture;
	{
		auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(15);
		ODBCStatementCancelGuard guard(nullptr, reinterpret_cast<SQLHSTMT>(&dummy_stmt), true, deadline,
		                               "source_execute");
		Require(WaitForCalls(1, 300), "fast cancel should dispatch SQLCancelHandle once");
		Require(guard.WasTimedOut(), "guard should report timed out after deadline");
	}
	auto logs = capture.Finish();
	Require(g_cancel_state.calls.load() == 1, "fast cancel should call cancel handle exactly once");
	Require(logs.find("odbc cancel slow") == std::string::npos, "fast cancel must not emit slow stall log");
	Require(logs.find("odbc cancel completed") == std::string::npos, "fast cancel must not emit slow completed log");
	std::cout << "PASS: TestFastCancelNoSlowLog" << std::endl;
}

void TestBoundedRetryAndSlowLogs() {
	g_cancel_state.Reset();
	ODBCCancelPolicy policy;
	policy.poll_interval_ms = 5;
	policy.retry_delay_1_ms = 20;
	policy.retry_delay_2_ms = 20;
	policy.retry_delay_steady_ms = 20;
	policy.max_cancel_attempts = 3;
	policy.stall_warn_ms = 50;
	policy.slow_complete_ms = 40;
	auto &dispatcher = ODBCInterruptDispatcher::Instance();
	dispatcher.SetCancelHandleForTesting(&FakeCancelHandle);
	dispatcher.SetPolicyForTesting(policy);

	int dummy_stmt = 2;
	StderrCapture capture;
	{
		auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(10);
		ODBCStatementCancelGuard guard(nullptr, reinterpret_cast<SQLHSTMT>(&dummy_stmt), true, deadline,
		                               "source_execute");
		guard.SetStage("source_fetch");
		Require(WaitForCalls(3, 500), "dispatcher should retry cancel up to max_cancel_attempts=3");
		std::this_thread::sleep_for(std::chrono::milliseconds(80));
	}
	auto logs = capture.Finish();
	Require(g_cancel_state.calls.load() == 3,
	        "bounded retry must stop at max_cancel_attempts=3, got " + std::to_string(g_cancel_state.calls.load()));
	Require(logs.find("odbc cancel slow") != std::string::npos, "expected odbc cancel slow log: " + logs);
	Require(logs.find("stage=source_fetch") != std::string::npos, "expected stage=source_fetch in logs: " + logs);
	Require(logs.find("reason=timeout") != std::string::npos, "expected reason=timeout in logs: " + logs);
	Require(logs.find("attempts=") != std::string::npos, "expected attempts= in logs: " + logs);
	Require(logs.find("cancel_inflight=") != std::string::npos, "expected cancel_inflight= in logs: " + logs);
	Require(logs.find("odbc cancel completed") != std::string::npos, "expected odbc cancel completed log: " + logs);
	Require(logs.find("cancel_delay_ms=") != std::string::npos, "expected cancel_delay_ms= in logs: " + logs);
	Require(logs.find("last_rc=0") != std::string::npos, "expected last_rc=0 in logs: " + logs);
	std::cout << "PASS: TestBoundedRetryAndSlowLogs" << std::endl;
}

void TestInflightDeduplicationAndSafeDrain() {
	g_cancel_state.Reset();
	g_cancel_state.block.store(true);
	ODBCCancelPolicy policy;
	policy.poll_interval_ms = 5;
	policy.retry_delay_1_ms = 10;
	policy.retry_delay_2_ms = 10;
	policy.retry_delay_steady_ms = 10;
	policy.max_cancel_attempts = 5;
	policy.stall_warn_ms = 40;
	policy.slow_complete_ms = 40;
	auto &dispatcher = ODBCInterruptDispatcher::Instance();
	dispatcher.SetCancelHandleForTesting(&FakeCancelHandle);
	dispatcher.SetPolicyForTesting(policy);

	int dummy_stmt = 3;
	std::atomic<bool> guard_destroyed {false};
	StderrCapture capture;
	std::thread owner([&] {
		{
			auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(10);
			ODBCStatementCancelGuard guard(nullptr, reinterpret_cast<SQLHSTMT>(&dummy_stmt), true, deadline,
			                               "source_fetch");
			Require(WaitForCalls(1, 300), "expected initial blocking cancel call");
			// Wait past stall_warn_ms and multiple retry intervals while first cancel is blocked.
			std::this_thread::sleep_for(std::chrono::milliseconds(90));
			Require(g_cancel_state.calls.load() == 1, "must not spawn concurrent retry while cancel is in flight");
			Require(g_cancel_state.max_concurrent.load() == 1, "max concurrent cancel calls must be 1");
		}
		guard_destroyed.store(true);
	});

	// Wait until cancel entered and guard has had time to attempt destruction while blocked.
	auto wait_end = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
	while (!g_cancel_state.entered.load() && std::chrono::steady_clock::now() < wait_end) {
		std::this_thread::sleep_for(std::chrono::milliseconds(5));
	}
	std::this_thread::sleep_for(std::chrono::milliseconds(140));
	Require(!guard_destroyed.load(), "destructor must wait for in-flight cancel call to drain");

	g_cancel_state.Release();
	owner.join();
	auto logs = capture.Finish();
	Require(guard_destroyed.load(), "destructor must complete once in-flight cancel exits");
	Require(g_cancel_state.calls.load() == 1, "no extra cancel should fire during drain");
	Require(logs.find("cancel_inflight=true") != std::string::npos,
	        "expected cancel_inflight=true in slow log: " + logs);
	Require(logs.find("odbc cancel completed") != std::string::npos, "expected completion log after drain: " + logs);
	std::cout << "PASS: TestInflightDeduplicationAndSafeDrain" << std::endl;
}

} // namespace

int main() {
	TestFastCancelNoSlowLog();
	TestBoundedRetryAndSlowLogs();
	TestInflightDeduplicationAndSafeDrain();
	ODBCInterruptDispatcher::Instance().ResetPolicyForTesting();
	ODBCInterruptDispatcher::Instance().SetCancelHandleForTesting(nullptr);
	std::cout << "ALL odbc_cancel_guard_test PASSED" << std::endl;
	return 0;
}

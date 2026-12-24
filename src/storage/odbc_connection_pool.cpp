#include "storage/odbc_connection_pool.hpp"
#include "storage/odbc_catalog.hpp"

#include <atomic>
#include <deque>
#include <thread>

namespace duckdb {
static std::atomic<bool> odbc_use_connection_cache {true};

// Bounded asynchronous closer so expired/broken Oracle ODBC connections never
// block foreground query/DESCRIBE threads on SQLDisconnect over dead sockets.
// Intentionally leaked singleton so process exit never races with detached workers.
class ODBCAsyncConnectionCloser {
public:
	static ODBCAsyncConnectionCloser &Instance() {
		static auto *instance = new ODBCAsyncConnectionCloser();
		return *instance;
	}

	void Enqueue(shared_ptr<ODBCConnection> conn) {
		if (!conn || !conn->IsOpen()) {
			return;
		}
		bool spawn = false;
		{
			lock_guard<mutex> l(mu);
			queue.push_back(std::move(conn));
			if (active_workers < MAX_WORKERS) {
				active_workers++;
				spawn = true;
			}
		}
		if (spawn) {
			try {
				std::thread([this] { Drain(); }).detach();
			} catch (...) {
				// Fallback only if thread creation fails under extreme OS pressure.
				Drain();
			}
		}
	}

	void EnqueueAll(vector<shared_ptr<ODBCConnection>> &conns) {
		if (conns.empty()) {
			return;
		}
		int to_spawn = 0;
		{
			lock_guard<mutex> l(mu);
			for (auto &conn : conns) {
				if (conn && conn->IsOpen()) {
					queue.push_back(std::move(conn));
				}
			}
			while (active_workers < MAX_WORKERS && static_cast<size_t>(active_workers) < queue.size()) {
				active_workers++;
				to_spawn++;
			}
		}
		conns.clear();
		for (int i = 0; i < to_spawn; i++) {
			try {
				std::thread([this] { Drain(); }).detach();
			} catch (...) {
				int unspawned = to_spawn - 1 - i;
				if (unspawned > 0) {
					lock_guard<mutex> l(mu);
					active_workers -= unspawned;
				}
				Drain();
				break;
			}
		}
	}

private:
	static constexpr int MAX_WORKERS = 8;

	void Drain() {
		while (true) {
			shared_ptr<ODBCConnection> conn;
			{
				lock_guard<mutex> l(mu);
				if (queue.empty()) {
					active_workers--;
					return;
				}
				conn = std::move(queue.front());
				queue.pop_front();
			}
			if (conn) {
				conn->Close();
			}
		}
	}

	mutex mu;
	std::deque<shared_ptr<ODBCConnection>> queue;
	int active_workers = 0;
};

ODBCPoolConnection::ODBCPoolConnection() : pool(nullptr) {
}

ODBCPoolConnection::ODBCPoolConnection(optional_ptr<ODBCConnectionPool> pool, shared_ptr<ODBCConnection> connection_p)
    : pool(pool), connection(std::move(connection_p)) {
}

ODBCPoolConnection::~ODBCPoolConnection() {
	if (pool) {
		pool->ReturnConnection(std::move(connection));
	}
}

ODBCPoolConnection::ODBCPoolConnection(ODBCPoolConnection &&other) noexcept {
	std::swap(pool, other.pool);
	std::swap(connection, other.connection);
}

ODBCPoolConnection &ODBCPoolConnection::operator=(ODBCPoolConnection &&other) noexcept {
	std::swap(pool, other.pool);
	std::swap(connection, other.connection);
	return *this;
}

bool ODBCPoolConnection::HasConnection() {
	return pool;
}

shared_ptr<ODBCConnection> ODBCPoolConnection::GetConnection() {
	if (!HasConnection()) {
		throw InternalException("ODBCPoolConnection::GetConnection called without a connection pool");
	}
	return connection;
}

ODBCConnectionPool::ODBCConnectionPool(ODBCCatalog &odbc_catalog, idx_t maximum_connections_p)
    : odbc_catalog(odbc_catalog), active_connections(0), maximum_connections(maximum_connections_p) {
}

static void CloseConnectionsAsync(vector<shared_ptr<ODBCConnection>> &expired) {
	ODBCAsyncConnectionCloser::Instance().EnqueueAll(expired);
}

static void CloseConnectionAsync(shared_ptr<ODBCConnection> connection) {
	ODBCAsyncConnectionCloser::Instance().Enqueue(std::move(connection));
}

ODBCPoolConnection ODBCConnectionPool::GetConnectionInternal(vector<shared_ptr<ODBCConnection>> &expired) {
	const auto now = std::chrono::steady_clock::now();
	// check if we have any fresh cached connections left
	while (!connection_cache.empty()) {
		auto entry = std::move(connection_cache.back());
		connection_cache.pop_back();
		if (!entry.connection || !entry.connection->IsOpen() || entry.connection->IsBroken() ||
		    now - entry.last_used >= std::chrono::seconds(DEFAULT_IDLE_TIMEOUT_SECONDS)) {
			if (entry.connection) {
				expired.push_back(std::move(entry.connection));
			}
			continue;
		}
		active_connections++;
		return ODBCPoolConnection(this, std::move(entry.connection));
	}

	// no fresh cached connections left - caller must close expired entries
	// outside connection_lock; open a new connection now.
	ODBCTypeConfig type_config;
	auto connection = ODBCConnection::Open(type_config, odbc_catalog.connection_string);
	active_connections++;
	return ODBCPoolConnection(this, std::move(connection));
}

ODBCPoolConnection ODBCConnectionPool::ForceGetConnection() {
	vector<shared_ptr<ODBCConnection>> expired;
	ODBCPoolConnection result;
	{
		lock_guard<mutex> l(connection_lock);
		result = GetConnectionInternal(expired);
	}
	CloseConnectionsAsync(expired);
	return result;
}

bool ODBCConnectionPool::TryGetConnection(ODBCPoolConnection &connection) {
	vector<shared_ptr<ODBCConnection>> expired;
	bool acquired = false;
	{
		lock_guard<mutex> l(connection_lock);
		if (active_connections < maximum_connections) {
			connection = GetConnectionInternal(expired);
			acquired = true;
		}
	}
	CloseConnectionsAsync(expired);
	return acquired;
}

void ODBCConnectionPool::ODBCSetConnectionCache(ClientContext &context, SetScope scope, Value &parameter) {
	if (parameter.IsNull()) {
		throw BinderException("Cannot be set to NULL");
	}
	odbc_use_connection_cache.store(BooleanValue::Get(parameter), std::memory_order_relaxed);
}

ODBCPoolConnection ODBCConnectionPool::GetConnection() {
	ODBCPoolConnection result;
	if (!TryGetConnection(result)) {
		throw IOException(
		    "Failed to get connection from ODBCConnectionPool - maximum connection count exceeded (%llu/%llu max)",
		    active_connections, maximum_connections);
	}
	return result;
}

void ODBCConnectionPool::SeedConnection(shared_ptr<ODBCConnection> connection) {
	if (!connection || !connection->IsOpen() || connection->IsBroken() ||
	    !odbc_use_connection_cache.load(std::memory_order_relaxed)) {
		return;
	}
	lock_guard<mutex> l(connection_lock);
	if (active_connections < maximum_connections &&
	    active_connections + connection_cache.size() < maximum_connections) {
		connection_cache.push_back(CachedODBCConnection {std::move(connection), std::chrono::steady_clock::now()});
	}
}

void ODBCConnectionPool::ReturnConnection(shared_ptr<ODBCConnection> connection) {
	bool should_reset = false;
	{
		lock_guard<mutex> l(connection_lock);
		if (active_connections <= 0) {
			throw InternalException("ODBCConnectionPool::ReturnConnection called but active_connections is 0");
		}
		active_connections--;
		if (active_connections < maximum_connections && connection && connection->IsOpen() &&
		    !connection->IsBroken() && odbc_use_connection_cache.load(std::memory_order_relaxed)) {
			should_reset = true;
		}
	}
	if (!should_reset) {
		if (connection) {
			CloseConnectionAsync(std::move(connection));
		}
		return;
	}
	try {
		connection->ResetSessionTemporalSettings();
	} catch (...) {
		CloseConnectionAsync(std::move(connection));
		return;
	}
	bool cache_full = false;
	{
		lock_guard<mutex> l(connection_lock);
		if (active_connections < maximum_connections && active_connections + connection_cache.size() < maximum_connections &&
		    odbc_use_connection_cache.load(std::memory_order_relaxed) && connection->IsOpen() && !connection->IsBroken()) {
			connection_cache.push_back(CachedODBCConnection {std::move(connection), std::chrono::steady_clock::now()});
		} else {
			cache_full = true;
		}
	}
	if (cache_full) {
		CloseConnectionAsync(std::move(connection));
	}
}

void ODBCConnectionPool::SetMaximumConnections(idx_t new_max) {
	vector<shared_ptr<ODBCConnection>> evicted;
	{
		lock_guard<mutex> l(connection_lock);
		if (new_max < maximum_connections) {
			// potentially close connections
			// note that we can only close connections in the connection cache
			// we will have to wait for connections to be returned
			auto total_open_connections = active_connections + connection_cache.size();
			while (!connection_cache.empty() && total_open_connections > new_max) {
				total_open_connections--;
				if (connection_cache.back().connection) {
					evicted.push_back(std::move(connection_cache.back().connection));
				}
				connection_cache.pop_back();
			}
		}
		maximum_connections = new_max;
	}
	CloseConnectionsAsync(evicted);
}

} // namespace duckdb

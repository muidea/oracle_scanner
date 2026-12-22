#include "storage/odbc_connection_pool.hpp"
#include "storage/odbc_catalog.hpp"

#include <atomic>

namespace duckdb {
static std::atomic<bool> odbc_use_connection_cache {true};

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

static void CloseConnectionsOutsideLock(vector<shared_ptr<ODBCConnection>> &expired) {
	for (auto &conn : expired) {
		if (conn) {
			conn->Close();
		}
	}
	expired.clear();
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
	CloseConnectionsOutsideLock(expired);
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
	CloseConnectionsOutsideLock(expired);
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
			connection->Close();
		}
		return;
	}
	try {
		connection->ResetSessionTemporalSettings();
	} catch (...) {
		connection->Close();
		return;
	}
	lock_guard<mutex> l(connection_lock);
	if (active_connections < maximum_connections && active_connections + connection_cache.size() < maximum_connections &&
	    odbc_use_connection_cache.load(std::memory_order_relaxed) && connection->IsOpen() && !connection->IsBroken()) {
		connection_cache.push_back(CachedODBCConnection {std::move(connection), std::chrono::steady_clock::now()});
	} else {
		connection->Close();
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
	CloseConnectionsOutsideLock(evicted);
}

} // namespace duckdb

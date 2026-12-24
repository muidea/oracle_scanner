#pragma once
#include "guarded_odbc_source_error.hpp"
#include "query_source_error.hpp"
namespace duckdb {
inline string QueryODBCProduct(SQLHDBC connection, const string &fallback_product = "odbc") {
	SQLCHAR name[256] = {};
	SQLSMALLINT length = 0;
	if (!connection || !SQL_SUCCEEDED(SQLGetInfo(connection, SQL_DBMS_NAME, name, sizeof(name), &length)))
		return fallback_product.empty() ? "odbc" : fallback_product;
	auto product = StringUtil::Lower(string(reinterpret_cast<const char *>(name)));
	if (product.find("oracle") != string::npos)
		return "oracle";
	if (product.find("sql server") != string::npos)
		return "sqlserver";
	if (product.find("hana") != string::npos || product == "hdb")
		return "hana";
	if (product.find("db2") != string::npos)
		return "db2";
	if (product.find("dameng") != string::npos || product == "dm" || product.find("dm dbms") != string::npos)
		return "dameng";
	return fallback_product.empty() ? "odbc" : fallback_product;
}
[[noreturn]] inline void ThrowQueryODBCError(SQLSMALLINT kind, SQLHANDLE handle, SQLHDBC connection,
                                             const string &stage, const string &query,
                                             const string &fallback_product = "odbc") {
	// Capture the entire area before SQLGetInfo or cleanup changes diagnostics.
	auto source = ReadGuardedODBCSourceError(kind, handle, fallback_product.empty() ? "odbc" : fallback_product);
	source.product = QueryODBCProduct(connection, fallback_product);
	throw IOException("%s", QuerySourceMessage(source.state.empty() || source.state == "00000" ? "" : source.JSON(),
	                                           source.message, stage, query, "odbc"));
}
} // namespace duckdb

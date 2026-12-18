//===----------------------------------------------------------------------===//
//                         DuckDB
//
// odbc_scanner.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"

#include "odbc_connection.hpp"
#include "odbc_types.hpp"
#include "odbc_utils.hpp"

namespace duckdb {
class ODBCTableEntry;
class ODBCTransaction;
struct OracleRelationalCapabilities;

struct OracleOrderByItem {
	idx_t column_index = 0;
	OrderType direction = OrderType::ASCENDING;
	OrderByNullType null_order = OrderByNullType::NULLS_LAST;
};

struct OracleSelectColumn {
	string remote_name;
	bool is_row_id = false;
	bool is_timestamp_tz = false;
};

struct OracleOrderBySQLItem {
	string remote_name;
	OrderType direction = OrderType::ASCENDING;
	OrderByNullType null_order = OrderByNullType::NULLS_LAST;
};

struct ODBCBindData : public FunctionData {
	explicit ODBCBindData(ODBCTableEntry &table) : table(table) {
	}

	ODBCTableEntry &table;
	vector<ODBCType> odbc_types;
	vector<string> names;
	vector<string> remote_names;
	vector<string> source_types;
	vector<LogicalType> types;
	vector<OracleOrderByItem> order_by;
	bool has_limit = false;
	idx_t limit_count = 0;
	idx_t offset_count = 0;
	ODBCResultStreaming streaming = ODBCResultStreaming::UNINITIALIZED;

public:
	unique_ptr<FunctionData> Copy() const override {
		throw NotImplementedException("ODBCBindData copy not supported");
	}
	bool Equals(const FunctionData &other_p) const override {
		return false;
	}
};

struct ODBCQueryBindData : public FunctionData {
	ODBCQueryBindData(Catalog &catalog, unique_ptr<ODBCResult> result_p, string query_p)
	    : catalog(catalog), result(std::move(result_p)), query(std::move(query_p)) {
	}

	Catalog &catalog;
	unique_ptr<ODBCResult> result;
	string query;
	ODBCResultStreaming streaming = ODBCResultStreaming::UNINITIALIZED;

public:
	unique_ptr<FunctionData> Copy() const override {
		throw NotImplementedException("ODBCBindData copy not supported");
	}
	bool Equals(const FunctionData &other_p) const override {
		return false;
	}
};

class ODBCScanFunction : public TableFunction {
public:
	ODBCScanFunction();
};

class ODBCQueryFunction : public TableFunction {
public:
	ODBCQueryFunction();
};

class ODBCMetadataFunction : public TableFunction {
public:
	ODBCMetadataFunction();
};

class ODBCRelationalMetadataFunction : public TableFunction {
public:
	explicit ODBCRelationalMetadataFunction(bool scoped = false, bool expressions = false);
};

class ODBCClearCacheFunction : public TableFunction {
public:
	ODBCClearCacheFunction();

	static void ClearCacheOnSetting(ClientContext &context, SetScope scope, Value &parameter);
};

class ODBCClearCacheScopedFunction : public TableFunction {
public:
	ODBCClearCacheScopedFunction();
};

string OracleRelationalMetadataSQL(const string &category, const string &owner,
                                   const OracleRelationalCapabilities &capabilities, const vector<string> &tables);

bool IsOracleOrderByColumnPushable(const LogicalType &duckdb_type, const string &oracle_source_type);

string BuildOracleScanSQL(const string &schema_name, const string &table_name,
                          const vector<OracleSelectColumn> &select_columns, const string &where_clause,
                          const vector<OracleOrderBySQLItem> &order_by, bool has_limit, idx_t limit_count,
                          idx_t offset_count, bool allow_limit_pushdown);

} // namespace duckdb

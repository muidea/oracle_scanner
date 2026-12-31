//===----------------------------------------------------------------------===//
//                         DuckDB
//
// odbc_result.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "odbc_types.hpp"
#include "odbc_utils.hpp"
#include <chrono>
#include <memory>

namespace duckdb {
class ClientContext;
class ODBCConnection;
class ODBCStatementCancelGuard;
struct ODBCQueryMetrics;
struct OwnedODBCConnection;

struct ODBCField {
	string name;
	string type_name;
	SQLSMALLINT odbc_type = SQL_UNKNOWN_TYPE;
	SQLSMALLINT c_type = SQL_C_CHAR;
	LogicalType duckdb_type;

	vector<char> bind_buffer;
	// SQLBindCol retains bind_buffer.data() for the cursor lifetime. Truncated
	// variable-width values are completed separately so that address is stable.
	vector<char> value_buffer;
	bool column_bound = true;
	SQLLEN bind_length = 0;
	bool bind_is_null = false;
	bool bind_error = false;

	ODBCField(void *field_info, LogicalType duckdb_type_p, const ODBCTypeConfig &type_config);

	void ResetBind();
	const char *ValueData() const;
	size_t ValueBufferSize() const;
};

struct ODBCBind {

	ODBCBind(const LogicalType &ltype);
};

class ODBCResult {
public:
	ODBCResult(const std::string &query_p, ODBCStatementPtr stmt_p, ODBCTypeConfig type_config_p, idx_t affected_rows_p,
	           SQLSMALLINT num_cols_p, shared_ptr<ODBCConnection> connection_p,
	           ODBCResultStreaming streaming_p = ODBCResultStreaming::FORCE_MATERIALIZATION,
	           ODBCQueryMetrics *metrics_p = nullptr, ClientContext *context_p = nullptr,
	           bool has_deadline_p = false, std::chrono::steady_clock::time_point deadline_p = {});
	~ODBCResult();

	string GetString(idx_t col);
	int32_t GetInt32(idx_t col);
	int64_t GetInt64(idx_t col);
	bool IsNull(idx_t col);

	DataChunk &NextChunk(ClientContext *context = nullptr);
	bool Next(ClientContext *context = nullptr);
	idx_t AffectedRows();
	const vector<ODBCField> &Fields();
	bool HasSparseMetadataText(idx_t column) const;
	void MergeSparseMetadataText(idx_t column, const vector<idx_t> &keys, const ODBCResult *sparse);

private:
	string query;
	ODBCStatementPtr stmt;
	ODBCTypeConfig type_config;
	idx_t affected_rows = static_cast<idx_t>(-1);
	shared_ptr<ODBCConnection> connection;

	vector<ODBCField> fields;
	vector<SQLPOINTER> bind_buffers;
	vector<SQLLEN> bind_lengths;
	vector<SQLSMALLINT> bind_types;

	DataChunk data_chunk;
	DataChunk *current_row_chunk = nullptr;
	idx_t row_idx = static_cast<idx_t>(-1);
	bool connection_released = false;

	// Only borrowed during constructor-owned materialization; never escapes bind.
	ODBCQueryMetrics *metrics = nullptr;
	bool is_streaming = false;
	bool stream_exhausted = false;
	bool has_deadline = false;
	std::chrono::steady_clock::time_point deadline {};

	// Materialized mode: cached chunks for full result set
	vector<unique_ptr<DataChunk>> cached_chunks;
	idx_t current_chunk_idx = 0;

	// Reused scratch buffer across rows in ReadUnboundData; tracks the dirty prefix
	// so each cell only clears bytes written by the previous SQLGetData call.
	vector<char> unbound_read_buffer;
	size_t unbound_read_dirty = 0;

	bool FetchNext(const ODBCStatementCancelGuard *cancel_guard = nullptr);
	void HandleTruncatedData();
	void WriteToChunk(DataChunk &chunk, idx_t row);
	void CheckColumnIdx(idx_t col);
	void CheckNotNull(idx_t col);
	void CheckType(idx_t col, LogicalTypeId type_id);
	DataChunk &CurrentRowChunk();

	// Materialized mode: read all data into cached_chunks
	void ReadAllData(ODBCStatementCancelGuard &cancel_guard);
};

} // namespace duckdb

#include "query_odbc_source_error.hpp"
#include "include/odbc_result.hpp"
#include "odbc_cancel_guard.hpp"
#include "odbc_connection.hpp"
#include "oracle_sparse_metadata.hpp"
#include "storage/odbc_connection_pool.hpp"

#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/hugeint.hpp"
#include "duckdb/common/types/time.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "odbc_types.hpp"
#include "oracle_temporal_utils.hpp"
#include "odbc_exact_numeric.hpp"
#include "duckdb/common/operator/decimal_cast_operators.hpp"
#include "duckdb/function/cast/default_casts.hpp"
#ifdef _WIN32
// MSVC's <sqltypes.h> (reached through <sql.h>) needs Windows types (INT64,
// DWORD, WORD, HWND) before it can declare SQLLEN/SQLULEN/GUID. Same pattern
// odbc_types.hpp already uses; the lean/nominmax guards limit the pollution.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include <sql.h>
#include <sqlext.h>
#include <cctype>
#include <cstdint>
#include <string>
#include <cstring>
#include <climits>
#include <cstdio>
#include <cmath>
#include <thread>
#include <codecvt>
#include <locale>
#include <chrono>

namespace duckdb {

static const size_t DEFAULT_BIND_BUFFER_SIZE = 64;
static const size_t MAX_BIND_BUFFER_SIZE = 65536;

static string UTF16UnitsToUTF8(const SQLWCHAR *data, size_t code_units) {
	if (!data || code_units == 0) {
		return string();
	}
	std::u16string utf16;
	utf16.reserve(code_units);
	for (size_t i = 0; i < code_units; i++) {
		utf16.push_back(static_cast<char16_t>(data[i]));
	}
	std::wstring_convert<std::codecvt_utf8_utf16<char16_t>, char16_t> converter;
	return converter.to_bytes(utf16);
}

static size_t GetBufferSize(SQLSMALLINT c_type, SQLULEN column_size) {
	switch (c_type) {
	case SQL_C_STINYINT:
	case SQL_C_UTINYINT:
	case SQL_C_BIT:
		return sizeof(int8_t);
	case SQL_C_SSHORT:
	case SQL_C_USHORT:
		return sizeof(int16_t);
	case SQL_C_SLONG:
	case SQL_C_ULONG:
		return sizeof(int32_t);
	case SQL_C_FLOAT:
		return sizeof(float);
	case SQL_C_DOUBLE:
		return sizeof(double);
	case SQL_C_SBIGINT:
	case SQL_C_UBIGINT:
		return sizeof(int64_t);
	case SQL_C_TYPE_DATE:
		return sizeof(SQL_DATE_STRUCT);
	case SQL_C_TYPE_TIME:
		return sizeof(SQL_TIME_STRUCT);
	case SQL_C_TYPE_TIMESTAMP:
		return sizeof(SQL_TIMESTAMP_STRUCT);
	case SQL_C_WCHAR:
		if (column_size > 0 && column_size <= MAX_BIND_BUFFER_SIZE / sizeof(SQLWCHAR)) {
			return static_cast<size_t>((column_size + 1) * sizeof(SQLWCHAR));
		}
		return DEFAULT_BIND_BUFFER_SIZE * sizeof(SQLWCHAR);
	case SQL_C_CHAR:
		if (column_size > 0 && column_size <= MAX_BIND_BUFFER_SIZE) {
			return static_cast<size_t>(column_size + 1);
		}
		return DEFAULT_BIND_BUFFER_SIZE;
	default:
		if (column_size > 0 && column_size <= MAX_BIND_BUFFER_SIZE) {
			return static_cast<size_t>(column_size);
		}
		return DEFAULT_BIND_BUFFER_SIZE;
	}
}

static size_t GetBoundPayloadCapacity(const ODBCField &field) {
	auto capacity = field.bind_buffer.size();
	if (field.c_type == SQL_C_CHAR && capacity > 0) {
		return capacity - 1;
	}
	if (field.c_type == SQL_C_WCHAR && capacity >= sizeof(SQLWCHAR)) {
		return capacity - sizeof(SQLWCHAR);
	}
	return capacity;
}

ODBCField::ODBCField(void *field_info, LogicalType duckdb_type_p, const ODBCTypeConfig &type_config)
    : duckdb_type(std::move(duckdb_type_p)) {
	// For ODBC, we need to extract field information differently
	// This will be implemented in the ReadFields function
	bind_buffer.resize(DEFAULT_BIND_BUFFER_SIZE);
}

void ODBCField::ResetBind() {
	this->bind_is_null = false;
	this->bind_length = 0;
	this->bind_error = false;
	this->value_buffer.clear();
}

const char *ODBCField::ValueData() const {
	return value_buffer.empty() ? bind_buffer.data() : value_buffer.data();
}

size_t ODBCField::ValueBufferSize() const {
	return value_buffer.empty() ? bind_buffer.size() : value_buffer.size();
}

static vector<ODBCField> ReadFields(const std::string &query, SQLHSTMT stmt, const ODBCTypeConfig &type_config,
                                    SQLHDBC source_connection,
                                    const ODBCStatementCancelGuard *cancel_guard = nullptr) {
	vector<ODBCField> fields;
	if (cancel_guard) {
		cancel_guard->ThrowIfInterruptedOrTimedOut("source_describe");
	}
	SQLSMALLINT num_cols;
	SQLRETURN retcode = SQLNumResultCols(stmt, &num_cols);

	if (!SQL_SUCCEEDED(retcode)) {
		ThrowQueryODBCError(SQL_HANDLE_STMT, stmt, source_connection, "source_describe", query, "oracle");
	}
	if (num_cols == 0) {
		return fields;
	}

	fields.reserve(num_cols);
	for (SQLSMALLINT i = 0; i < num_cols; i++) {
		if (cancel_guard) {
			cancel_guard->ThrowIfInterruptedOrTimedOut("source_describe");
		}
		vector<SQLWCHAR> col_name(256);
		SQLCHAR type_name_buffer[256] = {};
		SQLSMALLINT name_len = 0, data_type = 0, decimal_digits = 0, nullable = 0;
		SQLSMALLINT type_name_len = 0;
		SQLULEN column_size = 0;
		SQLLEN unused_numeric_attribute = 0;

		retcode = SQLDescribeColW(stmt, i + 1, col_name.data(), static_cast<SQLSMALLINT>(col_name.size()), &name_len,
		                          &data_type, &column_size, &decimal_digits, &nullable);
		if (SQL_SUCCEEDED(retcode) && name_len >= static_cast<SQLSMALLINT>(col_name.size()) && name_len < SHRT_MAX) {
			// SQLDescribeColW reports UTF-16 code units, excluding the terminator.
			// Re-read only the descriptor when its name does not fit the initial buffer.
			col_name.resize(static_cast<size_t>(name_len) + 1);
			retcode = SQLDescribeColW(stmt, i + 1, col_name.data(), static_cast<SQLSMALLINT>(col_name.size()),
			                          &name_len, &data_type, &column_size, &decimal_digits, &nullable);
		}

		if (!SQL_SUCCEEDED(retcode)) {
			ThrowQueryODBCError(SQL_HANDLE_STMT, stmt, source_connection, "source_describe", query, "oracle");
		}
		if (name_len < 0 || static_cast<size_t>(name_len) >= col_name.size()) {
			throw IOException("Invalid Oracle column name length");
		}

		string type_name;
		retcode = SQLColAttribute(stmt, i + 1, SQL_DESC_TYPE_NAME, type_name_buffer, sizeof(type_name_buffer),
		                          &type_name_len, &unused_numeric_attribute);
		if (SQL_SUCCEEDED(retcode) && type_name_len > 0) {
			type_name = string(reinterpret_cast<char *>(type_name_buffer), type_name_len);
		}

		LogicalType ltype =
		    ODBCTypes::ODBCToLogicalType(type_config, data_type, column_size, decimal_digits, type_name);

		// Create field with placeholder information
		ODBCField field(nullptr, ltype, type_config);
		field.name = UTF16UnitsToUTF8(col_name.data(), static_cast<size_t>(name_len));
		field.type_name = type_name;
		field.odbc_type = data_type;
		field.c_type = ODBCTypes::GetCType(data_type);
		auto lower_type_name = StringUtil::Lower(type_name);
		bool is_time_source = (lower_type_name == "time" || data_type == SQL_TIME || data_type == SQL_TYPE_TIME);
		if (field.duckdb_type.id() == LogicalTypeId::TIMESTAMP_TZ) {
			// Preserve full fractional seconds and timezone offset text via SQL_C_CHAR.
			field.c_type = SQL_C_CHAR;
		} else if (field.duckdb_type.id() == LogicalTypeId::DATE) {
			field.c_type = SQL_C_TYPE_DATE;
		} else if (field.duckdb_type.id() == LogicalTypeId::TIME ||
		           (field.duckdb_type.id() == LogicalTypeId::VARCHAR && is_time_source)) {
			field.c_type = SQL_C_CHAR;
		} else if (field.duckdb_type.id() == LogicalTypeId::TIMESTAMP) {
			field.c_type = SQL_C_TYPE_TIMESTAMP;
		} else if (field.duckdb_type.id() == LogicalTypeId::VARCHAR &&
		           StringType::GetCollation(field.duckdb_type) == "oracle_exact_numeric") {
			field.c_type = SQL_C_CHAR;
		} else if (field.duckdb_type.id() == LogicalTypeId::VARCHAR) {
			// SQLGetData(SQL_C_CHAR) uses the Oracle client's ANSI conversion and
			// replaces non-ASCII identifiers with '?'. Read text as UTF-16 and
			// convert it to UTF-8 when writing the DuckDB vector.
			field.c_type = SQL_C_WCHAR;
		} else if (field.duckdb_type.id() == LogicalTypeId::DECIMAL ||
		           (field.duckdb_type.id() == LogicalTypeId::DOUBLE && lower_type_name == "number")) {
			field.c_type = SQL_C_CHAR;
		} else if (field.duckdb_type.id() == LogicalTypeId::FLOAT) {
			field.c_type = SQL_C_FLOAT;
		} else if (field.duckdb_type.id() == LogicalTypeId::DOUBLE) {
			field.c_type = SQL_C_DOUBLE;
		} else if (field.duckdb_type.id() == LogicalTypeId::BLOB) {
			field.c_type = SQL_C_BINARY;
		}

		// Resize buffer based on ODBC type
		size_t buf_size = GetBufferSize(field.c_type, column_size);
		if (field.c_type == SQL_C_CHAR &&
		    (field.duckdb_type.id() == LogicalTypeId::TIMESTAMP_TZ || field.duckdb_type.id() == LogicalTypeId::TIME ||
		     is_time_source)) {
			buf_size = MaxValue<size_t>(buf_size, DEFAULT_BIND_BUFFER_SIZE);
		}
		field.bind_buffer.resize(buf_size);

		fields.emplace_back(std::move(field));
	}
	return fields;
}

static void InitBinds(vector<ODBCField> &fields, SQLHSTMT stmt) {
	(void)stmt;
	for (auto &field : fields) {
		// Oracle's ODBC driver can corrupt adjacent bound character buffers when
		// its internal row prefetch window advances. This is reproducible with
		// large ALL_TAB_COLUMNS results around the 2048-row boundary. Reading all
		// columns with SQLGetData also avoids mixing SQLBindCol and SQLGetData for
		// truncated values, which is not supported consistently by ODBC drivers.
		field.column_bound = false;
	}
}

static size_t TextPayloadLength(const vector<char> &buffer, SQLSMALLINT c_type) {
	if (c_type == SQL_C_CHAR) {
		return strnlen(buffer.data(), buffer.size());
	}
	if (c_type == SQL_C_WCHAR) {
		auto units = buffer.size() / sizeof(SQLWCHAR);
		auto data = reinterpret_cast<const SQLWCHAR *>(buffer.data());
		idx_t offset = 0;
		while (offset < units && data[offset] != 0) {
			offset++;
		}
		return offset * sizeof(SQLWCHAR);
	}
	return 0;
}

static bool IsVariableWidthCType(SQLSMALLINT c_type) {
	return c_type == SQL_C_CHAR || c_type == SQL_C_WCHAR || c_type == SQL_C_BINARY;
}

// Stack-only timers include failed driver calls and never alter query results.
class ODBCPhaseTimer {
public:
	explicit ODBCPhaseTimer(int64_t *elapsed_p) : elapsed(elapsed_p) {
		if (elapsed)
			started = std::chrono::steady_clock::now();
	}
	~ODBCPhaseTimer() {
		if (elapsed)
			*elapsed +=
			    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - started)
			        .count();
	}

private:
	int64_t *elapsed;
	std::chrono::steady_clock::time_point started;
};

static SQLRETURN MeasuredGetData(SQLHSTMT stmt, SQLUSMALLINT column, SQLSMALLINT type, SQLPOINTER data, SQLLEN capacity,
                                 SQLLEN *length, ODBCQueryMetrics *metrics) {
	ODBCPhaseTimer timer(metrics ? &metrics->get_data_us : nullptr);
	if (metrics)
		metrics->get_data_calls++;
	return SQLGetData(stmt, column, type, data, capacity, length);
}

static size_t UnboundLeadingDirtyBytes(const vector<char> &buffer) {
	const size_t probe = MinValue<size_t>(sizeof(SQLWCHAR), buffer.size());
	for (size_t i = 0; i < probe; i++) {
		if (buffer[i] != 0) {
			return buffer.size();
		}
	}
	return 0;
}

static void ReadUnboundData(vector<ODBCField> &fields, SQLHSTMT stmt, const string &query, ODBCQueryMetrics *metrics,
                            SQLHDBC source_connection, vector<char> &buffer, size_t &dirty,
                            const ODBCStatementCancelGuard *cancel_guard = nullptr) {
	static constexpr size_t CHUNK_SIZE = 8192;
	static constexpr size_t MAX_VALUE_SIZE = MAX_BIND_BUFFER_SIZE * 16;
	if (buffer.size() != CHUNK_SIZE) {
		buffer.assign(CHUNK_SIZE, 0);
		dirty = 0;
	}
	for (idx_t i = 0; i < fields.size(); i++) {
		if (cancel_guard) {
			cancel_guard->ThrowIfInterruptedOrTimedOut("source_fetch");
		}
		auto &field = fields[i];
		if (field.column_bound) {
			continue;
		}
		field.value_buffer.clear();
		if (!IsVariableWidthCType(field.c_type)) {
			memset(field.bind_buffer.data(), 0, field.bind_buffer.size());
			SQLLEN indicator = 0;
			auto retcode =
			    MeasuredGetData(stmt, static_cast<SQLUSMALLINT>(i + 1), field.c_type, field.bind_buffer.data(),
			                    static_cast<SQLLEN>(field.bind_buffer.size()), &indicator, metrics);
			if (indicator == SQL_NULL_DATA) {
				field.bind_length = SQL_NULL_DATA;
				continue;
			}
			if (!SQL_SUCCEEDED(retcode) || retcode == SQL_SUCCESS_WITH_INFO) {
				ThrowQueryODBCError(SQL_HANDLE_STMT, stmt, source_connection, "source_fetch", query, "oracle");
			}
			field.bind_length = indicator == SQL_NO_TOTAL ? static_cast<SQLLEN>(field.bind_buffer.size()) : indicator;
			continue;
		}
		while (true) {
			if (cancel_guard) {
				cancel_guard->ThrowIfInterruptedOrTimedOut("source_fetch");
			}
			if (dirty > 0) {
				memset(buffer.data(), 0, MinValue<size_t>(dirty, buffer.size()));
				dirty = 0;
			}
			SQLLEN indicator = 0;
			auto retcode = MeasuredGetData(stmt, static_cast<SQLUSMALLINT>(i + 1), field.c_type, buffer.data(),
			                               static_cast<SQLLEN>(buffer.size()), &indicator, metrics);
			if (indicator == SQL_NULL_DATA) {
				dirty = UnboundLeadingDirtyBytes(buffer);
				field.bind_length = SQL_NULL_DATA;
				field.value_buffer.clear();
				break;
			}
			if (retcode == SQL_NO_DATA) {
				dirty = UnboundLeadingDirtyBytes(buffer);
				break;
			}
			if (!SQL_SUCCEEDED(retcode)) {
				dirty = buffer.size();
				ThrowQueryODBCError(SQL_HANDLE_STMT, stmt, source_connection, "source_fetch", query, "oracle");
			}
			size_t payload = 0;
			if (field.c_type == SQL_C_BINARY) {
				payload = retcode == SQL_SUCCESS_WITH_INFO
				              ? buffer.size()
				              : MinValue<size_t>(indicator < 0 ? 0 : static_cast<size_t>(indicator), buffer.size());
			} else {
				payload = TextPayloadLength(buffer, field.c_type);
			}
			if (retcode == SQL_SUCCESS && indicator >= 0 && static_cast<size_t>(indicator) + sizeof(SQLWCHAR) <= buffer.size() &&
			    payload <= static_cast<size_t>(indicator)) {
				dirty = MinValue<size_t>(MaxValue<size_t>(payload, static_cast<size_t>(indicator)) + sizeof(SQLWCHAR),
				                         buffer.size());
			} else {
				dirty = buffer.size();
			}
			if (field.value_buffer.size() + payload > MAX_VALUE_SIZE) {
				throw IOException("Variable-width column %zu exceeds the %zu byte ODBC safety limit for query \"%s\"",
				                  i + 1, MAX_VALUE_SIZE, query.c_str());
			}
			field.value_buffer.insert(field.value_buffer.end(), buffer.data(), buffer.data() + payload);
			if (retcode == SQL_SUCCESS) {
				break;
			}
			if (payload == 0) {
				throw IOException("ODBC driver made no progress reading variable-width column %zu for query \"%s\"",
				                  i + 1, query.c_str());
			}
		}
		if (field.bind_length != SQL_NULL_DATA) {
			field.bind_length = static_cast<SQLLEN>(field.value_buffer.size());
		}
	}
}

static vector<LogicalType> CreateChunkTypes(vector<ODBCField> &fields, const ODBCTypeConfig &type_config) {
	vector<LogicalType> ltypes;
	for (idx_t c = 0; c < fields.size(); c++) {
		ODBCField &f = fields[c];
		LogicalType &lt = f.duckdb_type;

		// For ODBC, we use the already converted logical types
		// Additional type adjustments can be made here if needed
		ltypes.push_back(lt);
	}
	return ltypes;
}

ODBCResult::ODBCResult(const std::string &query_p, ODBCStatementPtr stmt_p, ODBCTypeConfig type_config_p,
                       idx_t affected_rows_p, SQLSMALLINT num_cols_p, shared_ptr<ODBCConnection> connection_p,
                       ODBCResultStreaming streaming_p, ODBCQueryMetrics *metrics_p, ClientContext *context_p,
                       bool has_deadline_p, std::chrono::steady_clock::time_point deadline_p)
    : query(query_p), stmt(std::move(stmt_p)), type_config(std::move(type_config_p)), affected_rows(affected_rows_p),
      connection(std::move(connection_p)),
      metrics(streaming_p == ODBCResultStreaming::FORCE_MATERIALIZATION ? metrics_p : nullptr),
      is_streaming(streaming_p == ODBCResultStreaming::ALLOW_STREAMING), has_deadline(has_deadline_p),
      deadline(deadline_p) {

	if (!stmt) {
		throw InternalException("ODBCResult: Statement handle is null for query \"%s\"\n", query_p.c_str());
	}

	if (affected_rows != static_cast<idx_t>(-1)) {
		metrics = nullptr;
		stmt.reset();
		if (connection && !connection_released) {
			connection->ReleaseConnection();
			connection_released = true;
		}
		return;
	}

	try {
		{
			if (connection && ((context_p && context_p->IsInterrupted()) ||
			                   (has_deadline_p && std::chrono::steady_clock::now() >= deadline_p))) {
				connection->MarkBroken();
			}
			ODBCStatementCancelGuard cancel_guard(context_p, stmt.get(), has_deadline_p, deadline_p, "source_describe");
			try {
				cancel_guard.ThrowIfInterruptedOrTimedOut("source_describe");
				this->fields = ReadFields(query, stmt.get(), type_config,
				                          connection ? connection->GetConn() : SQL_NULL_HDBC, &cancel_guard);

				if (fields.empty()) {
					SQLSMALLINT num_cols;
					SQLRETURN retcode = SQLNumResultCols(stmt.get(), &num_cols);
					cancel_guard.ThrowIfInterruptedOrTimedOut("source_describe");
					if (SQL_SUCCEEDED(retcode) && num_cols > 0) {
						this->fields = ReadFields(query, stmt.get(), type_config,
						                          connection ? connection->GetConn() : SQL_NULL_HDBC, &cancel_guard);
					}
				}

				if (!fields.empty()) {
					InitBinds(fields, stmt.get());
					if (metrics)
						try {
							metrics->fields = fields.size();
							for (const auto &field : fields) {
								metrics->unbound_fields += !field.column_bound;
								metrics->long_fields += field.odbc_type == SQL_LONGVARCHAR ||
								                        field.odbc_type == SQL_WLONGVARCHAR ||
								                        field.odbc_type == SQL_LONGVARBINARY;
								auto name = StringUtil::Lower(field.type_name);
								metrics->lob_fields +=
								    name == "clob" || name == "nclob" || name == "blob" || name == "bfile";
							}
						} catch (...) { /* Diagnostic allocation failure must not change query results. */
						}
					auto ltypes = CreateChunkTypes(fields, type_config);
					this->data_chunk.Initialize(Allocator::DefaultAllocator(), ltypes);

					if (!is_streaming) {
						cancel_guard.SetStage("source_fetch");
						cancel_guard.ThrowIfInterruptedOrTimedOut("source_fetch");
						ReadAllData(cancel_guard);
					}
				}
			} catch (...) {
				if (connection && (cancel_guard.WasInterrupted() || cancel_guard.WasTimedOut())) {
					connection->MarkBroken();
				}
				cancel_guard.ThrowIfInterrupted();
				throw;
			}
		}

		if (!is_streaming) {
			// Do not make the connection reusable while a completed result still
			// owns a driver statement. The rows are now DuckDB-owned, so release
			// the statement first while QueryInternal still holds query_lock.
			stmt.reset();
			if (connection && !connection_released) {
				connection->ReleaseConnection();
				connection_released = true;
			}
		}
	} catch (const std::exception &) {
		stmt.reset();
		if (connection && !connection_released) {
			connection->ReleaseConnection();
			connection_released = true;
		}
		throw;
	}
	metrics = nullptr;
}

void ODBCResult::ReadAllData(ODBCStatementCancelGuard &cancel_guard) {
	// 清空现有的缓存
	cached_chunks.clear();

	// 如果没有字段，说明是空结果集
	if (fields.empty()) {
		return;
	}

	cancel_guard.SetStage("source_fetch");
	try {
		// 循环读取所有数据，直到没有更多行
		while (true) {
			cancel_guard.ThrowIfInterruptedOrTimedOut("source_fetch");
			// 创建一个新的数据块
			auto chunk = make_uniq<DataChunk>();
			auto ltypes = CreateChunkTypes(fields, type_config);
			chunk->Initialize(Allocator::DefaultAllocator(), ltypes);

			idx_t r = 0;
			for (; r < STANDARD_VECTOR_SIZE; r++) {
				cancel_guard.ThrowIfInterruptedOrTimedOut("source_fetch");
				if (!FetchNext(&cancel_guard)) {
					cancel_guard.ThrowIfInterruptedOrTimedOut("source_fetch");
					break;
				}

				WriteToChunk(*chunk, r);
			}

			if (r == 0) {
				break;
			}

			// 设置数据块大小并添加到缓存
			chunk->SetCardinality(r);
			cached_chunks.push_back(std::move(chunk));

			// 如果读取的行数少于标准向量大小，说明已经读取完所有数据
			if (r < STANDARD_VECTOR_SIZE) {
				break;
			}
		}
		cancel_guard.ThrowIfInterruptedOrTimedOut("source_fetch");
	} catch (...) {
		cancel_guard.ThrowIfInterrupted();
		throw;
	}

	// 重置当前读取位置
	current_chunk_idx = 0;
}

ODBCResult::~ODBCResult() {
	if (stmt) {
		if (is_streaming && !stream_exhausted) {
			SQLCancel(static_cast<SQLHSTMT>(stmt.get()));
		}
		stmt.reset();
	}

	if (connection && !connection_released) {
		connection->ReleaseConnection();
	}
}

void ODBCResult::HandleTruncatedData() {
	for (size_t i = 0; i < fields.size(); i++) {
		ODBCField &f = fields[i];
		if (!f.column_bound) {
			continue;
		}

		if (f.bind_length == SQL_NULL_DATA) {
			continue;
		}

		auto bound_payload_capacity = GetBoundPayloadCapacity(f);
		bool truncated = (f.bind_length == SQL_NO_TOTAL) ||
		                 (f.bind_length > 0 && static_cast<size_t>(f.bind_length) > bound_payload_capacity);
		if (!truncated) {
			continue;
		}

		SQLSMALLINT c_type = f.c_type;
		SQLLEN original_length = f.bind_length;

		// Determine the full data length; double the buffer when length is unknown
		size_t total_len;
		if (f.bind_length != SQL_NO_TOTAL && f.bind_length > 0) {
			total_len = static_cast<size_t>(f.bind_length);
		} else {
			total_len = f.bind_buffer.size() * 2;
		}

		// Cap at a reasonable maximum to prevent OOM
		if (total_len > MAX_BIND_BUFFER_SIZE * 16) {
			total_len = MAX_BIND_BUFFER_SIZE * 16;
		}

		// For character data, retrieve remaining bytes via SQLGetData.
		// The bind buffer already contains the first portion (before truncation).
		if (c_type == SQL_C_CHAR || c_type == SQL_C_BINARY || c_type == SQL_C_WCHAR) {
			size_t already_have = bound_payload_capacity;
			size_t terminator_size = c_type == SQL_C_CHAR ? 1 : 0;
			if (c_type == SQL_C_WCHAR) {
				terminator_size = sizeof(SQLWCHAR);
			}
			f.value_buffer.resize(total_len + terminator_size);
			if (already_have > 0) {
				memcpy(f.value_buffer.data(), f.bind_buffer.data(), already_have);
			}

			SQLLEN remaining_len = 0;
			SQLRETURN retcode = MeasuredGetData(
			    stmt.get(), static_cast<SQLUSMALLINT>(i + 1), c_type, f.value_buffer.data() + already_have,
			    static_cast<SQLLEN>(f.value_buffer.size() - already_have), &remaining_len, metrics);

			if (SQL_SUCCEEDED(retcode) && original_length > 0) {
				f.bind_length = MinValue<SQLLEN>(original_length, static_cast<SQLLEN>(total_len));
			} else if (SQL_SUCCEEDED(retcode) && remaining_len >= 0) {
				f.bind_length =
				    MinValue<SQLLEN>(static_cast<SQLLEN>(already_have) + remaining_len, static_cast<SQLLEN>(total_len));
			} else if (retcode == SQL_SUCCESS_WITH_INFO) {
				f.bind_length = static_cast<SQLLEN>(total_len);
			} else {
				ThrowQueryODBCError(SQL_HANDLE_STMT, stmt.get(), connection ? connection->GetConn() : SQL_NULL_HDBC,
				                    "source_fetch", query, "oracle");
			}
		} else {
			// Non-character types: just resize and re-bind for next fetch
			f.bind_buffer.resize(total_len);
			auto status = SQLBindCol(stmt.get(), static_cast<SQLUSMALLINT>(i + 1), c_type, f.bind_buffer.data(),
			                         static_cast<SQLLEN>(f.bind_buffer.size()), &f.bind_length);
			if (!SQL_SUCCEEDED(status)) {
				ThrowQueryODBCError(SQL_HANDLE_STMT, stmt.get(), connection ? connection->GetConn() : SQL_NULL_HDBC,
				                    "source_bind", query, "oracle");
			}
		}
	}
}

bool ODBCResult::HasSparseMetadataText(idx_t column) const {
	if (is_streaming || column >= fields.size())
		throw InternalException("Sparse Oracle metadata requires a materialized text column");
	return OracleMetadataHasText(cached_chunks, column);
}

void ODBCResult::MergeSparseMetadataText(idx_t column, const vector<idx_t> &keys, const ODBCResult *sparse) {
	if (is_streaming || column >= fields.size() || (sparse && sparse->is_streaming))
		throw InternalException("Sparse Oracle metadata requires materialized results");
	const vector<unique_ptr<DataChunk>> empty;
	MergeOracleMetadataText(cached_chunks, column, keys, sparse ? sparse->cached_chunks : empty);
}

DataChunk &ODBCResult::NextChunk(ClientContext *context) {
	if (is_streaming) {
		data_chunk.Reset();

		if (stream_exhausted) {
			data_chunk.SetCardinality(0);
			return data_chunk;
		}

		idx_t r = 0;
		{
			if (connection && ((context && context->IsInterrupted()) ||
			                   (has_deadline && std::chrono::steady_clock::now() >= deadline))) {
				connection->MarkBroken();
			}
			ODBCStatementCancelGuard cancel_guard(context, stmt.get(), has_deadline, deadline, "source_fetch");
			try {
				for (; r < STANDARD_VECTOR_SIZE; r++) {
					cancel_guard.ThrowIfInterruptedOrTimedOut("source_fetch");
					if (!FetchNext(&cancel_guard)) {
						cancel_guard.ThrowIfInterruptedOrTimedOut("source_fetch");
						stream_exhausted = true;
						break;
					}
					WriteToChunk(data_chunk, r);
				}
				cancel_guard.ThrowIfInterruptedOrTimedOut("source_fetch");
			} catch (...) {
				if (connection && (cancel_guard.WasInterrupted() || cancel_guard.WasTimedOut())) {
					connection->MarkBroken();
				}
				cancel_guard.ThrowIfInterrupted();
				throw;
			}
		}

		data_chunk.SetCardinality(r);

		if (stream_exhausted) {
			stmt.reset();
			if (connection && !connection_released) {
				connection->ReleaseConnection();
				connection_released = true;
			}
		}

		return data_chunk;
	}

	// Materialized mode: return from cache
	if (current_chunk_idx < cached_chunks.size()) {
		// Return the owned chunk itself. Retargeting data_chunk here can mutate
		// vectors that are still referenced by a table-function output chunk.
		return *cached_chunks[current_chunk_idx++];
	}

	data_chunk.Reset();
	data_chunk.SetCardinality(0);
	return data_chunk;
}

bool ODBCResult::FetchNext(const ODBCStatementCancelGuard *cancel_guard) {
	if (fields.empty()) {
		return false;
	}
	if (cancel_guard) {
		cancel_guard->ThrowIfInterruptedOrTimedOut("source_fetch");
	}

	for (auto &f : fields) {
		f.ResetBind();
	}

	SQLRETURN retcode;
	{
		auto started = metrics ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point {};
		retcode = SQLFetch(stmt.get());
		if (metrics)
			metrics->RecordFetch(
			    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - started)
			        .count(),
			    retcode);
	}
	if (cancel_guard) {
		cancel_guard->ThrowIfInterruptedOrTimedOut("source_fetch");
	}

	if (retcode == SQL_ERROR) {
		ThrowQueryODBCError(SQL_HANDLE_STMT, stmt.get(), connection ? connection->GetConn() : SQL_NULL_HDBC,
		                    "source_fetch", query, "oracle");
	}

	if (retcode == SQL_NO_DATA) {
		return false;
	}

	ReadUnboundData(fields, stmt.get(), query, metrics, connection ? connection->GetConn() : SQL_NULL_HDBC,
	                unbound_read_buffer, unbound_read_dirty, cancel_guard);
	HandleTruncatedData();

	for (size_t i = 0; i < fields.size(); i++) {
		fields[i].bind_is_null = (fields[i].bind_length == SQL_NULL_DATA);
	}

	bool result = (retcode == SQL_SUCCESS || retcode == SQL_SUCCESS_WITH_INFO);
	if (metrics && result) {
		metrics->rows++;
		for (const auto &field : fields) {
			if (field.bind_length > 0)
				metrics->value_bytes += static_cast<uint64_t>(field.bind_length);
		}
	}
	return result;
}

bool ODBCResult::Next(ClientContext *context) {
	if (current_row_chunk && row_idx + 1 < current_row_chunk->size()) {
		row_idx += 1;
		return true;
	}

	auto &chunk = NextChunk(context);
	current_row_chunk = &chunk;
	row_idx = 0;
	bool result = chunk.size() > 0;
	return result;
}

DataChunk &ODBCResult::CurrentRowChunk() {
	return current_row_chunk ? *current_row_chunk : data_chunk;
}

void ODBCResult::CheckColumnIdx(idx_t col) {
	auto &chunk = CurrentRowChunk();
	if (col >= chunk.ColumnCount()) {
		throw IOException("Column: %zu out of range of field count: %zu, ODBC query \"%s\"\n", col, chunk.ColumnCount(),
		                  query.c_str());
	}
}

void ODBCResult::CheckNotNull(idx_t col) {
	if (IsNull(col)) {
		throw InternalException("Get called for a NULL value, column: %zu, ODBC query \"%s\"\n", col, query.c_str());
	}
}

string ODBCResult::GetString(idx_t col) {
	CheckNotNull(col);
	ODBCField &f = fields[col];
	if (f.duckdb_type.id() == LogicalTypeId::VARCHAR || f.duckdb_type.id() == LogicalTypeId::BLOB) {
		Vector &vec = CurrentRowChunk().data[col];
		string_t *data = FlatVector::GetData<string_t>(vec);
		string_t &st = data[row_idx];
		return string(st.GetData(), st.GetSize());
	}
	throw InternalException("Get called for a String type, actual type: \"%s\", column: %zu, ODBC query \"%s\"\n",
	                        f.duckdb_type.ToString(), col, query.c_str());
}

int32_t ODBCResult::GetInt32(idx_t col) {
	CheckNotNull(col);
	ODBCField &f = fields[col];
	Vector &vec = CurrentRowChunk().data[col];
	if (f.duckdb_type.id() == LogicalTypeId::INTEGER) {
		int32_t *data = FlatVector::GetData<int32_t>(vec);
		return data[row_idx];
	} else if (f.duckdb_type.id() == LogicalTypeId::UINTEGER) {
		uint32_t *data = FlatVector::GetData<uint32_t>(vec);
		return static_cast<int32_t>(data[row_idx]);
	}
	throw InternalException("Get called for an Int32 type, actual type: \"%s\", column: %zu, ODBC query \"%s\"\n",
	                        f.duckdb_type.ToString(), col, query.c_str());
}

int64_t ODBCResult::GetInt64(idx_t col) {
	CheckNotNull(col);
	ODBCField &f = fields[col];
	Vector &vec = CurrentRowChunk().data[col];

	// Handle various integer types that can be converted to int64_t
	switch (f.duckdb_type.id()) {
	case LogicalTypeId::TINYINT: {
		int8_t *data = FlatVector::GetData<int8_t>(vec);
		return static_cast<int64_t>(data[row_idx]);
	}
	case LogicalTypeId::UTINYINT: {
		uint8_t *data = FlatVector::GetData<uint8_t>(vec);
		return static_cast<int64_t>(data[row_idx]);
	}
	case LogicalTypeId::SMALLINT: {
		int16_t *data = FlatVector::GetData<int16_t>(vec);
		return static_cast<int64_t>(data[row_idx]);
	}
	case LogicalTypeId::USMALLINT: {
		uint16_t *data = FlatVector::GetData<uint16_t>(vec);
		return static_cast<int64_t>(data[row_idx]);
	}
	case LogicalTypeId::INTEGER: {
		int32_t *data = FlatVector::GetData<int32_t>(vec);
		return static_cast<int64_t>(data[row_idx]);
	}
	case LogicalTypeId::UINTEGER: {
		uint32_t *data = FlatVector::GetData<uint32_t>(vec);
		return static_cast<int64_t>(data[row_idx]);
	}
	case LogicalTypeId::BIGINT: {
		int64_t *data = FlatVector::GetData<int64_t>(vec);
		return data[row_idx];
	}
	case LogicalTypeId::UBIGINT: {
		uint64_t *data = FlatVector::GetData<uint64_t>(vec);
		return static_cast<int64_t>(data[row_idx]);
	}
	case LogicalTypeId::DOUBLE: {
		if (vec.GetType().id() == LogicalTypeId::DOUBLE) {
			double *data = FlatVector::GetData<double>(vec);
			return static_cast<int64_t>(data[row_idx]);
		} else if (vec.GetType().id() == LogicalTypeId::VARCHAR) {
			string_t *data = FlatVector::GetData<string_t>(vec);
			string_t st = data[row_idx];
			return atoll(st.GetData());
		}
		break;
	}
	default:
		break;
	}

	throw InternalException("Get called for an Int64 type, actual type: \"%s\", column: %zu, ODBC query \"%s\"\n",
	                        f.duckdb_type.ToString(), col, query.c_str());
}

bool ODBCResult::IsNull(idx_t col) {
	CheckColumnIdx(col);
	Vector &vec = CurrentRowChunk().data[col];
	return FlatVector::IsNull(vec, row_idx);
}

idx_t ODBCResult::AffectedRows() {
	if (affected_rows == idx_t(-1)) {
		throw InternalException("ODBCResult::AffectedRows called for result "
		                        "that didn't affect any rows, query \"%s\"\n",
		                        query.c_str());
	}
	return affected_rows;
}

const vector<ODBCField> &ODBCResult::Fields() {
	return fields;
}

static void WriteTimeAsString(ODBCField &f, Vector &vec, idx_t row) {
	dtime_t tm;
	if (f.c_type == SQL_C_TYPE_TIME) {
		if (f.bind_buffer.size() < sizeof(SQL_TIME_STRUCT)) {
			throw ConversionException("ODBC TIME buffer too small for column %s", f.name);
		}
		auto *time_value = reinterpret_cast<SQL_TIME_STRUCT *>(f.bind_buffer.data());
		tm = Time::FromTime(time_value->hour, time_value->minute, time_value->second, 0);
	} else if (f.c_type == SQL_C_TYPE_TIMESTAMP) {
		if (f.bind_buffer.size() < sizeof(SQL_TIMESTAMP_STRUCT)) {
			throw ConversionException("ODBC TIMESTAMP buffer too small for TIME column %s", f.name);
		}
		auto *ts = reinterpret_cast<SQL_TIMESTAMP_STRUCT *>(f.bind_buffer.data());
		tm = Time::FromTime(ts->hour, ts->minute, ts->second, ts->fraction / 1000);
	} else {
		throw ConversionException("Unsupported ODBC C type %d for TIME column %s", f.c_type, f.name);
	}
	string time_str = Time::ToString(tm);
	string_t st(time_str.c_str(), time_str.length());
	auto data = FlatVector::GetData<string_t>(vec);
	data[row] = StringVector::AddStringOrBlob(vec, std::move(st));
}

template <class T>
static void WriteExactDecimal(const string &text, Vector &vec, idx_t row, uint8_t precision, uint8_t scale) {
	T value;
	string error;
	CastParameters parameters(true, &error);
	if (!TryCastToDecimal::Operation(string_t(text), value, parameters, precision, scale)) {
		throw ConversionException("ODBC DECIMAL value does not fit the declared precision/scale");
	}
	if (ODBCExactNumericKey(text) != ODBCExactNumericKey(Value::DECIMAL(value, precision, scale).ToString())) {
		throw ConversionException("ODBC DECIMAL value %s cannot be represented exactly as DECIMAL(%d,%d)", text,
		                          precision, scale);
	}
	FlatVector::GetData<T>(vec)[row] = value;
}

static void WriteDecimal(ODBCField &f, Vector &vec, idx_t row) {
	if (f.bind_length == SQL_NULL_DATA) {
		FlatVector::SetNull(vec, row, true);
		return;
	}
	if (f.bind_length <= 0 || static_cast<size_t>(f.bind_length) > f.ValueBufferSize()) {
		throw ConversionException("ODBC DECIMAL value has an invalid transfer length");
	}
	string text(f.ValueData(), static_cast<size_t>(f.bind_length));
	auto precision = DecimalType::GetWidth(vec.GetType());
	auto scale = DecimalType::GetScale(vec.GetType());
	// Oracle may send fixed NUMBER values in scientific notation. Use the
	// checked DuckDB parser, then verify exact equality so its rounding rules
	// cannot silently discard any nonzero source digits.
	if (precision <= 4) {
		WriteExactDecimal<int16_t>(text, vec, row, precision, scale);
	} else if (precision <= 9) {
		WriteExactDecimal<int32_t>(text, vec, row, precision, scale);
	} else if (precision <= 18) {
		WriteExactDecimal<int64_t>(text, vec, row, precision, scale);
	} else {
		WriteExactDecimal<hugeint_t>(text, vec, row, precision, scale);
	}
}

static void WriteDoubleFromString(ODBCField &f, Vector &vec, idx_t row) {
	if (f.bind_length <= 0 || static_cast<size_t>(f.bind_length) > f.ValueBufferSize()) {
		FlatVector::SetNull(vec, row, true);
		return;
	}
	string value(f.ValueData(), NumericCast<size_t>(f.bind_length));
	try {
		FlatVector::GetData<double>(vec)[row] = std::stod(value);
	} catch (const std::exception &e) {
		throw InvalidInputException("Failed to parse Oracle NUMBER value '%s' as DOUBLE: %s", value, e.what());
	}
}

static void WriteString(ODBCField &f, Vector &vec, idx_t row) {
	D_ASSERT(vec.GetType().id() == LogicalTypeId::VARCHAR || vec.GetType().id() == LogicalTypeId::BLOB);

	if ((f.odbc_type == SQL_TIME || f.odbc_type == SQL_TYPE_TIME) &&
	    (f.c_type == SQL_C_TYPE_TIME || f.c_type == SQL_C_TYPE_TIMESTAMP)) {
		WriteTimeAsString(f, vec, row);
		return;
	}

	if (f.bind_length == 0) {
		FlatVector::GetData<string_t>(vec)[row] = StringVector::AddStringOrBlob(vec, "", 0);
		return;
	}

	if (f.ValueBufferSize() == 0) {
		FlatVector::SetNull(vec, row, true);
		return;
	}

	if (f.bind_length < 0) {
		FlatVector::SetNull(vec, row, true);
		return;
	}

	SQLSMALLINT c_type = f.c_type;
	if (c_type == SQL_C_WCHAR) {
		if (f.bind_length <= 0 || f.ValueBufferSize() < sizeof(SQLWCHAR)) {
			FlatVector::SetNull(vec, row, true);
			return;
		}
		size_t byte_len = static_cast<size_t>(f.bind_length);
		if (byte_len > f.ValueBufferSize()) {
			byte_len = f.ValueBufferSize();
		}
		size_t unit_len = byte_len / sizeof(SQLWCHAR);
		auto *wdata = reinterpret_cast<const SQLWCHAR *>(f.ValueData());
		while (unit_len > 0 && wdata[unit_len - 1] == 0) {
			unit_len--;
		}
		string utf8_val = UTF16UnitsToUTF8(wdata, unit_len);
		string_t st(utf8_val.c_str(), utf8_val.length());
		auto data = FlatVector::GetData<string_t>(vec);
		data[row] = StringVector::AddStringOrBlob(vec, std::move(st));
		return;
	}

	if (static_cast<size_t>(f.bind_length) > f.ValueBufferSize()) {
		f.bind_length = static_cast<SQLLEN>(f.ValueBufferSize());
	}

	string_t st(f.ValueData(), f.bind_length);
	auto data = FlatVector::GetData<string_t>(vec);
	data[row] = StringVector::AddStringOrBlob(vec, std::move(st));
}

static void WriteBool(ODBCField &f, Vector &vec, idx_t row) {

	D_ASSERT(f.bind_buffer.size() >= sizeof(int8_t));
	auto data = FlatVector::GetData<bool>(vec);
	if (f.odbc_type == SQL_TINYINT || f.odbc_type == SQL_BIT) {
		int8_t val = *reinterpret_cast<int8_t *>(f.bind_buffer.data());
		data[row] = val != 0;
	}
	if (f.bind_length == 0) {
		throw BinderException("Failed to cast ODBC boolean - expected 1 byte "
		                      "element but got element of size %d\n",
		                      f.bind_length);
	}
	// For ODBC, boolean values can be represented in various ways
	// We check the first character for common boolean representations
	char first = f.bind_buffer[0];
	if (first == '\0' || first == '0' || first == 'f' || first == 'F' || first == '-') {
		data[row] = false;
	} else {
		data[row] = true;
	}
}

template <typename NUM_TYPE>
static void WriteNumber(ODBCField &f, Vector &vec, idx_t row) {

	D_ASSERT(f.bind_buffer.size() >= sizeof(NUM_TYPE));
	NUM_TYPE num = *reinterpret_cast<NUM_TYPE *>(f.bind_buffer.data());

	auto data = FlatVector::GetData<NUM_TYPE>(vec);
	data[row] = num;
}

static void WriteDateTime(ODBCField &f, Vector &vec, idx_t row) {
	if (vec.GetType().id() == LogicalTypeId::TIMESTAMP_TZ) {
		if (f.c_type != SQL_C_CHAR) {
			throw ConversionException("Unsupported ODBC C type %d for TIMESTAMP_TZ column %s (offset required)",
			                          f.c_type, f.name);
		}
		if (f.bind_length <= 0 || static_cast<size_t>(f.bind_length) > f.ValueBufferSize()) {
			throw ConversionException("ODBC TIMESTAMP_TZ value has an invalid transfer length");
		}
		auto text_len = strnlen(f.ValueData(), static_cast<size_t>(f.bind_length));
		string text(f.ValueData(), text_len);
		timestamp_tz_t parsed_tz;
		// Oracle ODBC raw SQLGetData for TSTZ/TSLTZ omits the offset suffix under pinned SESSIONTIMEZONE='+00:00'.
		if (!ParseOracleTimestampTZText(text, true, parsed_tz)) {
			throw ConversionException("Invalid ODBC TIMESTAMP WITH TIME ZONE value: \"%s\"", text);
		}
		FlatVector::GetData<timestamp_tz_t>(vec)[row] = parsed_tz;
		return;
	}

	if (vec.GetType().id() == LogicalTypeId::DATE) {
		if (f.c_type == SQL_C_TYPE_DATE) {
			if (f.bind_buffer.size() < sizeof(SQL_DATE_STRUCT)) {
				throw ConversionException("ODBC DATE buffer too small for column %s", f.name);
			}
			auto *ds = reinterpret_cast<SQL_DATE_STRUCT *>(f.bind_buffer.data());
			if (ds->year == 0 && ds->month == 0 && ds->day == 0) {
				FlatVector::SetNull(vec, row, true);
				return;
			}
			FlatVector::GetData<date_t>(vec)[row] = Date::FromDate(OracleYearToDuckDBYear(ds->year), ds->month, ds->day);
			return;
		}
		if (f.c_type == SQL_C_TYPE_TIMESTAMP) {
			if (f.bind_buffer.size() < sizeof(SQL_TIMESTAMP_STRUCT)) {
				throw ConversionException("ODBC TIMESTAMP buffer too small for DATE column %s", f.name);
			}
			auto *ts = reinterpret_cast<SQL_TIMESTAMP_STRUCT *>(f.bind_buffer.data());
			if (ts->year == 0 && ts->month == 0 && ts->day == 0) {
				FlatVector::SetNull(vec, row, true);
				return;
			}
			FlatVector::GetData<date_t>(vec)[row] = Date::FromDate(OracleYearToDuckDBYear(ts->year), ts->month, ts->day);
			return;
		}
		if (f.c_type == SQL_C_CHAR) {
			if (f.bind_length <= 0 || static_cast<size_t>(f.bind_length) > f.ValueBufferSize()) {
				throw ConversionException("ODBC DATE value has an invalid transfer length");
			}
			auto text_len = strnlen(f.ValueData(), static_cast<size_t>(f.bind_length));
			string text(f.ValueData(), text_len);
			StringUtil::Trim(text);
			if (text.size() >= 10 && text[0] == '-' && std::isdigit(static_cast<unsigned char>(text[1]))) {
				text = text.substr(1) + " (BC)";
			}
			idx_t pos = 0;
			bool special = false;
			date_t dd;
			if (Date::TryConvertDate(text.c_str(), text.size(), pos, dd, special, false) != DateCastResult::SUCCESS ||
			    pos != text.size() || special) {
				throw ConversionException("Invalid ODBC DATE value: \"%s\"", text);
			}
			FlatVector::GetData<date_t>(vec)[row] = dd;
			return;
		}
		throw ConversionException("Unsupported ODBC C type %d for DATE column %s", f.c_type, f.name);
	}

	if (vec.GetType().id() == LogicalTypeId::TIME) {
		if (f.c_type == SQL_C_CHAR) {
			if (f.bind_length <= 0 || static_cast<size_t>(f.bind_length) > f.ValueBufferSize()) {
				throw ConversionException("ODBC TIME value has an invalid transfer length");
			}
			auto text_len = strnlen(f.ValueData(), static_cast<size_t>(f.bind_length));
			string text(f.ValueData(), text_len);
			StringUtil::Trim(text);
			idx_t pos = 0;
			dtime_t tm;
			if (!Time::TryConvertTime(text.c_str(), text.size(), pos, tm, true)) {
				throw ConversionException("Invalid ODBC TIME value: \"%s\"", text);
			}
			FlatVector::GetData<dtime_t>(vec)[row] = tm;
			return;
		}
		if (f.c_type == SQL_C_TYPE_TIME) {
			if (f.bind_buffer.size() < sizeof(SQL_TIME_STRUCT)) {
				throw ConversionException("ODBC TIME buffer too small for column %s", f.name);
			}
			auto *tv = reinterpret_cast<SQL_TIME_STRUCT *>(f.bind_buffer.data());
			FlatVector::GetData<dtime_t>(vec)[row] = Time::FromTime(tv->hour, tv->minute, tv->second, 0);
			return;
		}
		if (f.c_type == SQL_C_TYPE_TIMESTAMP) {
			if (f.bind_buffer.size() < sizeof(SQL_TIMESTAMP_STRUCT)) {
				throw ConversionException("ODBC TIMESTAMP buffer too small for TIME column %s", f.name);
			}
			auto *ts = reinterpret_cast<SQL_TIMESTAMP_STRUCT *>(f.bind_buffer.data());
			if (ts->hour < 0 || ts->hour > 24 ||
			    (ts->hour == 24 && (ts->minute > 0 || ts->second > 0 || ts->fraction > 0))) {
				throw BinderException("time field value out of range, hour value: " + std::to_string(ts->hour));
			}
			FlatVector::GetData<dtime_t>(vec)[row] =
			    Time::FromTime(ts->hour, ts->minute, ts->second, ts->fraction / 1000);
			return;
		}
		throw ConversionException("Unsupported ODBC C type %d for TIME column %s", f.c_type, f.name);
	}

	if (vec.GetType().id() != LogicalTypeId::TIMESTAMP) {
		throw InternalException("Unsupported date/time type: " + vec.GetType().ToString());
	}
	if (f.c_type != SQL_C_TYPE_TIMESTAMP) {
		throw ConversionException("Unsupported ODBC C type %d for TIMESTAMP column %s", f.c_type, f.name);
	}
	if (f.bind_buffer.size() < sizeof(SQL_TIMESTAMP_STRUCT)) {
		throw ConversionException("ODBC TIMESTAMP buffer too small for column %s", f.name);
	}
	SQL_TIMESTAMP_STRUCT *ts = reinterpret_cast<SQL_TIMESTAMP_STRUCT *>(f.bind_buffer.data());
	if ((ts->year == 0 && ts->month == 0 && ts->day == 0 && ts->hour == 0 && ts->minute == 0 && ts->second == 0 &&
	     ts->fraction == 0) ||
	    (ts->year == 0 && ts->month == 0 && ts->day == 0)) {
		FlatVector::SetNull(vec, row, true);
		return;
	}
	date_t dt = Date::FromDate(OracleYearToDuckDBYear(ts->year), ts->month, ts->day);
	dtime_t tm = Time::FromTime(ts->hour, ts->minute, ts->second, ts->fraction / 1000);
	FlatVector::GetData<timestamp_t>(vec)[row] = Timestamp::FromDatetime(dt, tm);
}

void ODBCResult::WriteToChunk(DataChunk &chunk, idx_t row) {
	ODBCPhaseTimer timer(metrics ? &metrics->convert_us : nullptr);
	for (idx_t col = 0; col < chunk.ColumnCount(); col++) {
		if (col >= fields.size()) {
			throw InternalException("Column index out of bounds in WriteToChunk");
		}

		ODBCField &f = fields[col];
		Vector &vec = chunk.data[col];

		if (f.bind_length == SQL_NULL_DATA) {
			FlatVector::SetNull(vec, row, true);
			continue;
		}

		try {
			switch (vec.GetType().id()) {
			case LogicalTypeId::BOOLEAN: {
				WriteBool(f, vec, row);
				break;
			}
			case LogicalTypeId::TINYINT: {
				WriteNumber<int8_t>(f, vec, row);
				break;
			}
			case LogicalTypeId::UTINYINT: {
				WriteNumber<uint8_t>(f, vec, row);
				break;
			}
			case LogicalTypeId::SMALLINT: {
				WriteNumber<int16_t>(f, vec, row);
				break;
			}
			case LogicalTypeId::USMALLINT: {
				WriteNumber<uint16_t>(f, vec, row);
				break;
			}
			case LogicalTypeId::INTEGER: {
				WriteNumber<int32_t>(f, vec, row);
				break;
			}
			case LogicalTypeId::UINTEGER: {
				WriteNumber<uint32_t>(f, vec, row);
				break;
			}
			case LogicalTypeId::BIGINT: {
				WriteNumber<int64_t>(f, vec, row);
				break;
			}
			case LogicalTypeId::UBIGINT: {
				WriteNumber<uint64_t>(f, vec, row);
				break;
			}
			case LogicalTypeId::FLOAT: {
				WriteNumber<float>(f, vec, row);
				break;
			}
			case LogicalTypeId::DOUBLE: {
				if (f.c_type == SQL_C_CHAR) {
					WriteDoubleFromString(f, vec, row);
				} else if (f.c_type == SQL_C_DOUBLE) {
					WriteNumber<double>(f, vec, row);
				} else {
					throw InvalidInputException("Unsupported Oracle DOUBLE transfer type for column %s", f.name);
				}
				break;
			}
			case LogicalTypeId::VARCHAR: {
				WriteString(f, vec, row);
				break;
			}
			case LogicalTypeId::BLOB: {
				WriteString(f, vec, row);
				break;
			}
			case LogicalTypeId::DECIMAL: {
				// DECIMAL types are typically passed as strings in ODBC
				// We need to parse the string and convert to appropriate decimal value
				WriteDecimal(f, vec, row);
				break;
			}
			case LogicalTypeId::DATE:
			case LogicalTypeId::TIME:
			case LogicalTypeId::TIMESTAMP:
			case LogicalTypeId::TIMESTAMP_TZ: {
				WriteDateTime(f, vec, row);
				break;
			}
			default: {
				WriteString(f, vec, row);
			}
			}
		} catch (const std::exception &error) {
			auto diagnostic = QueryResultErrorMessage(error, "odbc", query, f.name, vec.GetType().ToString());
			if (diagnostic.empty()) {
				throw;
			}
			throw IOException("%s", diagnostic);
		}
	}
}

} // namespace duckdb

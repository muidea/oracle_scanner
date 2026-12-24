#pragma once

#include "duckdb.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/types/vector.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/extension/extension_loader.hpp"

#include <atomic>
#include <cstdint>

namespace duckdb {

class FQEFetchMetricsState : public ClientContextState {
public:
	std::atomic<uint64_t> rows_fetched {0};
	std::atomic<uint64_t> bytes_fetched {0};
};

inline uint64_t FQEEstimateChunkBytes(DataChunk &chunk) {
	idx_t count = chunk.size();
	if (count == 0) {
		return 0;
	}
	uint64_t total = 0;
	for (idx_t c = 0; c < chunk.ColumnCount(); c++) {
		auto &vec = chunk.data[c];
		auto phys = vec.GetType().InternalType();
		if (phys == PhysicalType::VARCHAR) {
			UnifiedVectorFormat vdata;
			vec.ToUnifiedFormat(vdata);
			auto strings = UnifiedVectorFormat::GetData<string_t>(vdata);
			for (idx_t r = 0; r < count; r++) {
				auto idx = vdata.sel->get_index(r);
				if (vdata.validity.RowIsValid(idx)) {
					total += static_cast<uint64_t>(strings[idx].GetSize());
				}
			}
		} else {
			auto type_size = GetTypeIdSize(phys);
			if (type_size > 0) {
				total += static_cast<uint64_t>(type_size) * static_cast<uint64_t>(count);
			}
		}
	}
	return total;
}

inline void FQERecordFetchMetrics(ClientContext &context, const string &key, DataChunk &chunk) {
	idx_t rows = chunk.size();
	if (rows == 0 || !context.registered_state) {
		return;
	}
	auto state = context.registered_state->GetOrCreate<FQEFetchMetricsState>(key);
	state->rows_fetched.fetch_add(static_cast<uint64_t>(rows), std::memory_order_relaxed);
	state->bytes_fetched.fetch_add(FQEEstimateChunkBytes(chunk), std::memory_order_relaxed);
}

struct FQEFetchMetricsGlobalState : public GlobalTableFunctionState {
	bool emitted = false;
	idx_t MaxThreads() const override {
		return 1;
	}
};

struct FQEFetchMetricsBindData : public FunctionData {
	explicit FQEFetchMetricsBindData(string state_key_p) : state_key(std::move(state_key_p)) {
	}
	string state_key;
	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<FQEFetchMetricsBindData>(state_key);
	}
	bool Equals(const FunctionData &other_p) const override {
		return state_key == other_p.Cast<FQEFetchMetricsBindData>().state_key;
	}
};

inline void FQEFetchMetricsScan(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &gstate = input.global_state->Cast<FQEFetchMetricsGlobalState>();
	if (gstate.emitted) {
		output.SetChildCardinality(0);
		return;
	}
	gstate.emitted = true;
	auto &bind_data = input.bind_data->Cast<FQEFetchMetricsBindData>();
	int64_t rows = 0;
	int64_t bytes = 0;
	if (context.registered_state) {
		auto state = context.registered_state->Get<FQEFetchMetricsState>(bind_data.state_key);
		if (state) {
			rows = static_cast<int64_t>(state->rows_fetched.load(std::memory_order_relaxed));
			bytes = static_cast<int64_t>(state->bytes_fetched.load(std::memory_order_relaxed));
		}
	}
	output.data[0].SetValue(0, Value::BIGINT(rows));
	output.data[1].SetValue(0, Value::BIGINT(bytes));
	output.SetChildCardinality(1);
}

inline unique_ptr<GlobalTableFunctionState> FQEFetchMetricsInit(ClientContext &, TableFunctionInitInput &) {
	return make_uniq<FQEFetchMetricsGlobalState>();
}

inline void RegisterFQEFetchMetricsFunction(ExtensionLoader &loader, const string &fn_name,
                                            table_function_bind_t bind_fn) {
	TableFunction fn(Identifier(fn_name), vector<LogicalType> {}, FQEFetchMetricsScan, bind_fn, FQEFetchMetricsInit);
	loader.RegisterFunction(std::move(fn));
}

} // namespace duckdb

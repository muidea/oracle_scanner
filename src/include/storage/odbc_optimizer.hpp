//===----------------------------------------------------------------------===//
//                         DuckDB
//
// storage/odbc_optimizer.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/optimizer/optimizer_extension.hpp"

namespace duckdb {
class ODBCOptimizer {
public:
	static void Optimize(OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &plan);
	static void OptimizeODBCScan(ClientContext &context, unique_ptr<LogicalOperator> &op);
};

} // namespace duckdb

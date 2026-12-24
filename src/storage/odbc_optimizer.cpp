#include "storage/odbc_optimizer.hpp"
#include "storage/odbc_catalog.hpp"
#include "duckdb/common/limits.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_top_n.hpp"
#include "odbc_filter_pushdown.hpp"
#include "odbc_scanner.hpp"

namespace duckdb {

struct ODBCOperators {
	reference_map_t<ODBCCatalog, vector<reference<LogicalGet>>> scans;
};

void GatherODBCScans(LogicalOperator &op, ODBCOperators &result) {
	if (op.type == LogicalOperatorType::LOGICAL_GET) {
		auto &get = op.Cast<LogicalGet>();
		auto &table_scan = get.function;
		if (ODBCCatalog::IsODBCScan(table_scan.GetName().GetIdentifierName())) {
			// odbc table scan - add to the catalog
			auto &bind_data = get.bind_data->Cast<ODBCBindData>();
			auto &catalog = bind_data.table.ParentCatalog().Cast<ODBCCatalog>();
			result.scans[catalog].push_back(get);
		}
		if (ODBCCatalog::IsODBCQuery(table_scan.GetName().GetIdentifierName())) {
			auto &bind_data = get.bind_data->Cast<ODBCQueryBindData>();
			auto &catalog = bind_data.catalog.Cast<ODBCCatalog>();
			result.scans[catalog].push_back(get);
		}
	}
	// recurse into children
	for (auto &child : op.children) {
		GatherODBCScans(*child, result);
	}
}

static bool IsTopNPushdownEnabled(ClientContext &context) {
	Value val;
	if (context.TryGetCurrentSetting(Identifier("oracle_topn_pushdown"), val) && !val.IsNull()) {
		return BooleanValue::Get(val);
	}
	return true;
}

static bool FindOracleGet(LogicalOperator &start, LogicalGet *&get_out, ODBCBindData *&bind_out) {
	reference<LogicalOperator> current = start;
	while (current.get().type == LogicalOperatorType::LOGICAL_PROJECTION) {
		if (current.get().children.empty()) {
			return false;
		}
		current = *current.get().children[0];
	}
	if (current.get().type != LogicalOperatorType::LOGICAL_GET) {
		return false;
	}
	auto &get = current.get().Cast<LogicalGet>();
	if (!ODBCCatalog::IsODBCScan(get.function.GetName().GetIdentifierName())) {
		return false;
	}
	get_out = &get;
	bind_out = &get.bind_data->Cast<ODBCBindData>();
	return true;
}

static bool HasSafeIntermediateProjections(LogicalOperator &start) {
	reference<LogicalOperator> current = start;
	while (current.get().type == LogicalOperatorType::LOGICAL_PROJECTION) {
		if (current.get().children.empty()) {
			return false;
		}
		auto &proj = current.get().Cast<LogicalProjection>();
		for (auto &expr : proj.expressions) {
			if (expr->IsVolatile() || expr->CanThrow()) {
				return false;
			}
		}
		current = *current.get().children[0];
	}
	return current.get().type == LogicalOperatorType::LOGICAL_GET;
}

static bool CanPushAllOracleFilters(LogicalGet &get, const ODBCBindData &bind_data) {
	if (get.table_filters.HasMultiColumnFilters()) {
		return false;
	}
	if (!get.table_filters.HasFilters()) {
		return true;
	}
	vector<column_t> col_ids;
	const auto &logical_col_ids = get.GetColumnIds();
	col_ids.reserve(logical_col_ids.size());
	for (const auto &col_idx : logical_col_ids) {
		col_ids.push_back(col_idx.IsRowIdColumn() ? COLUMN_IDENTIFIER_ROW_ID : col_idx.GetPrimaryIndex());
	}
	const auto &filter_names = bind_data.remote_names.empty() ? bind_data.names : bind_data.remote_names;
	auto pushdown = ODBCFilterPushdown::TransformFiltersWithFallback(col_ids, &get.table_filters, filter_names);
	return pushdown.unpushed_filter_columns.empty();
}

static bool TraceOrderColumnToOracleGet(const Expression &expr, LogicalOperator &child, LogicalGet &get,
                                        const ODBCBindData &bind_data, idx_t &actual_col_idx_out) {
	if (expr.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
		return false;
	}
	auto &outer_ref = expr.Cast<BoundColumnRefExpression>();
	if (outer_ref.Depth() > 0) {
		return false;
	}
	ColumnBinding binding = outer_ref.Binding();

	reference<LogicalOperator> current = child;
	while (current.get().type == LogicalOperatorType::LOGICAL_PROJECTION) {
		auto &proj = current.get().Cast<LogicalProjection>();
		if (binding.table_index != proj.table_index) {
			break;
		}
		if (current.get().children.empty() || binding.column_index.GetIndex() >= proj.expressions.size()) {
			return false;
		}
		auto &proj_expr = *proj.expressions[binding.column_index.GetIndex()];
		if (proj_expr.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
			return false;
		}
		auto &inner_ref = proj_expr.Cast<BoundColumnRefExpression>();
		if (inner_ref.Depth() > 0) {
			return false;
		}
		binding = inner_ref.Binding();
		current = *current.get().children[0];
	}

	if (binding.table_index != get.table_index) {
		return false;
	}
	const auto &column_ids = get.GetColumnIds();
	if (binding.column_index.GetIndex() >= column_ids.size()) {
		return false;
	}
	const auto &col_index = column_ids[binding.column_index.GetIndex()];
	if (col_index.IsVirtualColumn() || col_index.IsRowIdColumn() || col_index.HasType()) {
		return false;
	}
	auto actual_col_idx = col_index.GetPrimaryIndex();
	if (actual_col_idx >= bind_data.types.size()) {
		return false;
	}
	if (expr.GetReturnType() != bind_data.types[actual_col_idx]) {
		return false;
	}
	const string &source_type =
	    actual_col_idx < bind_data.source_types.size() ? bind_data.source_types[actual_col_idx] : string();
	if (!IsOracleOrderByColumnPushable(bind_data.types[actual_col_idx], source_type)) {
		return false;
	}
	actual_col_idx_out = actual_col_idx;
	return true;
}

static bool TryBuildOracleOrderBy(ClientContext &context, const vector<BoundOrderByNode> &orders,
                                  LogicalOperator &child, LogicalGet &get, const ODBCBindData &bind_data,
                                  vector<OracleOrderByItem> &out) {
	if (orders.empty()) {
		return false;
	}
	auto &db_config = DBConfig::GetConfig(context);
	vector<OracleOrderByItem> items;
	items.reserve(orders.size());
	for (const auto &order : orders) {
		if (!order.expression) {
			return false;
		}
		idx_t col_idx = 0;
		if (!TraceOrderColumnToOracleGet(*order.expression, child, get, bind_data, col_idx)) {
			return false;
		}
		OracleOrderByItem item;
		item.column_index = col_idx;
		item.direction = db_config.ResolveOrder(context, order.type);
		item.null_order = db_config.ResolveNullOrder(context, item.direction, order.null_order);
		items.push_back(item);
	}
	out = std::move(items);
	return true;
}

void ODBCOptimizer::OptimizeODBCScan(ClientContext &context, unique_ptr<LogicalOperator> &op) {
	if (op->type == LogicalOperatorType::LOGICAL_TOP_N) {
		auto &topn = op->Cast<LogicalTopN>();
		if (IsTopNPushdownEnabled(context) && !op->children.empty()) {
			LogicalGet *get = nullptr;
			ODBCBindData *bind_data = nullptr;
			if (FindOracleGet(*op->children[0], get, bind_data) && !bind_data->has_limit &&
			    bind_data->order_by.empty() && HasSafeIntermediateProjections(*op->children[0]) &&
			    CanPushAllOracleFilters(*get, *bind_data) &&
			    topn.offset <= NumericLimits<idx_t>::Maximum() - topn.limit) {
				vector<OracleOrderByItem> order_items;
				if (TryBuildOracleOrderBy(context, topn.orders, *op->children[0], *get, *bind_data, order_items)) {
					bind_data->order_by = std::move(order_items);
					bind_data->has_limit = true;
					bind_data->limit_count = topn.limit;
					bind_data->offset_count = topn.offset;
					op = std::move(op->children[0]);
					return;
				}
			}
		}
		for (auto &child : op->children) {
			ODBCOptimizer::OptimizeODBCScan(context, child);
		}
		return;
	}

	if (op->type == LogicalOperatorType::LOGICAL_LIMIT) {
		auto &limit = op->Cast<LogicalLimit>();
		bool valid_limit_types =
		    (limit.limit_val.Type() == LimitNodeType::CONSTANT_VALUE || limit.limit_val.Type() == LimitNodeType::UNSET) &&
		    (limit.offset_val.Type() == LimitNodeType::CONSTANT_VALUE || limit.offset_val.Type() == LimitNodeType::UNSET);
		if (valid_limit_types && !op->children.empty()) {
			// Check plain LIMIT -> [PROJECTION*] -> GET (no OFFSET, compatible with existing behavior).
			LogicalGet *get = nullptr;
			ODBCBindData *bind_data = nullptr;
			if (limit.offset_val.Type() == LimitNodeType::UNSET &&
			    FindOracleGet(*op->children[0], get, bind_data) && !bind_data->has_limit &&
			    bind_data->order_by.empty() && HasSafeIntermediateProjections(*op->children[0]) &&
			    CanPushAllOracleFilters(*get, *bind_data)) {
				if (limit.limit_val.Type() != LimitNodeType::UNSET) {
					bind_data->has_limit = true;
					bind_data->limit_count = limit.limit_val.GetConstantValue();
					bind_data->offset_count = 0;
				}
				op = std::move(op->children[0]);
				return;
			}

			// Handle unfused LIMIT -> [PROJECTION*] -> ORDER BY -> [PROJECTION*] -> GET.
			if (IsTopNPushdownEnabled(context) && limit.limit_val.Type() == LimitNodeType::CONSTANT_VALUE) {
				unique_ptr<LogicalOperator> *order_slot = &op->children[0];
				bool safe_outer_projs = true;
				while ((*order_slot)->type == LogicalOperatorType::LOGICAL_PROJECTION) {
					if ((*order_slot)->children.empty()) {
						safe_outer_projs = false;
						break;
					}
					auto &proj = (*order_slot)->Cast<LogicalProjection>();
					for (auto &expr : proj.expressions) {
						if (expr->IsVolatile() || expr->CanThrow()) {
							safe_outer_projs = false;
							break;
						}
					}
					if (!safe_outer_projs) {
						break;
					}
					order_slot = &(*order_slot)->children[0];
				}
				if (safe_outer_projs && (*order_slot)->type == LogicalOperatorType::LOGICAL_ORDER_BY &&
				    !(*order_slot)->children.empty()) {
					auto &order = (*order_slot)->Cast<LogicalOrder>();
					idx_t limit_val = limit.limit_val.GetConstantValue();
					idx_t offset_val =
					    limit.offset_val.Type() == LimitNodeType::CONSTANT_VALUE ? limit.offset_val.GetConstantValue() : 0;
					if (order.projection_map.empty() && offset_val <= NumericLimits<idx_t>::Maximum() - limit_val &&
					    FindOracleGet(*order.children[0], get, bind_data) && !bind_data->has_limit &&
					    bind_data->order_by.empty() && HasSafeIntermediateProjections(*order.children[0]) &&
					    CanPushAllOracleFilters(*get, *bind_data)) {
						vector<OracleOrderByItem> order_items;
						if (TryBuildOracleOrderBy(context, order.orders, *order.children[0], *get, *bind_data,
						                          order_items)) {
							bind_data->order_by = std::move(order_items);
							bind_data->has_limit = true;
							bind_data->limit_count = limit_val;
							bind_data->offset_count = offset_val;
							*order_slot = std::move((*order_slot)->children[0]);
							op = std::move(op->children[0]);
							return;
						}
					}
				}
			}
		}
		for (auto &child : op->children) {
			ODBCOptimizer::OptimizeODBCScan(context, child);
		}
		return;
	}

	// Unbounded LOGICAL_ORDER_BY stays local to DuckDB; recurse into children.
	for (auto &child : op->children) {
		ODBCOptimizer::OptimizeODBCScan(context, child);
	}
}

void ODBCOptimizer::Optimize(OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &plan) {
	ODBCOperators operators;
	GatherODBCScans(*plan, operators);
	for (auto &entry : operators.scans) {
		ODBCResultStreaming result_streaming = ODBCResultStreaming::FORCE_MATERIALIZATION;
		if (entry.second.size() == 1) {
			// if we have exactly one scan for a given catalog we can stream it
			result_streaming = ODBCResultStreaming::ALLOW_STREAMING;
		}
		for (auto &logical_get : entry.second) {
			auto &get = logical_get.get();
			if (ODBCCatalog::IsODBCScan(get.function.GetName().GetIdentifierName())) {
				// odbc table scan - add to the catalog
				auto &bind_data = get.bind_data->Cast<ODBCBindData>();
				if (bind_data.streaming == ODBCResultStreaming::UNINITIALIZED ||
				    result_streaming == ODBCResultStreaming::FORCE_MATERIALIZATION) {
					bind_data.streaming = result_streaming;
				}
			}
			if (ODBCCatalog::IsODBCQuery(get.function.GetName().GetIdentifierName())) {
				auto &bind_data = get.bind_data->Cast<ODBCQueryBindData>();
				if (bind_data.streaming == ODBCResultStreaming::UNINITIALIZED ||
				    result_streaming == ODBCResultStreaming::FORCE_MATERIALIZATION) {
					bind_data.streaming = result_streaming;
				}
			}
		}
	}

	ODBCOptimizer::OptimizeODBCScan(input.context, plan);
}

} // namespace duckdb

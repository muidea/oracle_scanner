#include "duckdb.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/common/limits.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/planner/bound_result_modifier.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/filter/conjunction_filter.hpp"
#include "duckdb/planner/filter/constant_filter.hpp"
#include "duckdb/planner/filter/dynamic_filter.hpp"
#include "duckdb/planner/filter/null_filter.hpp"
#include "duckdb/planner/filter/optional_filter.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_top_n.hpp"
#include "odbc_scanner.hpp"
#include "oracle_temporal_utils.hpp"
#include "storage/odbc_optimizer.hpp"
#include "storage/odbc_table_entry.hpp"

#include <iostream>
#include <stdexcept>

using namespace duckdb;

static void RequireAt(bool ok, int line) {
	if (!ok) {
		throw std::runtime_error("Oracle TopN pushdown test failed at line " + std::to_string(line));
	}
}
#define Require(ok) RequireAt((ok), __LINE__)

static unique_ptr<ODBCTableEntry> CreateTestTableEntry(ClientContext &context) {
	auto &catalog = Catalog::GetCatalog(context, "");
	auto &schema = catalog.GetSchema(context, DEFAULT_SCHEMA);

	ODBCTableInfo info(schema, "AOD_MATER");
	auto add_col = [&](const string &name, LogicalType logical_type, const string &oracle_type) {
		info.create_info->columns.AddColumn(ColumnDefinition(name, std::move(logical_type)));
		info.remote_column_names.push_back(name);
		info.source_column_types.push_back(oracle_type);
	};
	add_col("ID", LogicalType::VARCHAR, "VARCHAR2");
	add_col("HEAT_NO", LogicalType::VARCHAR, "VARCHAR2");
	add_col("QTY", LogicalType::VARCHAR_COLLATION("oracle_exact_numeric"), "NUMBER");
	add_col("REMARK", LogicalType::VARCHAR, "CLOB");
	add_col("UPDATED_AT", LogicalType::TIMESTAMP_TZ, "TIMESTAMP WITH TIME ZONE");
	return make_uniq<ODBCTableEntry>(catalog, schema, info);
}

static unique_ptr<LogicalGet> CreateOracleGet(ClientContext &context, ODBCTableEntry &table_entry, idx_t table_index,
                                              ODBCBindData *&bind_data_out) {
	unique_ptr<FunctionData> raw_bind;
	auto scan_fn = table_entry.GetScanFunction(context, raw_bind);
	auto &bind_ref = raw_bind->Cast<ODBCBindData>();
	bind_data_out = &bind_ref;

	vector<LogicalType> returned_types = bind_ref.types;
	vector<string> returned_names = bind_ref.names;
	auto get = make_uniq<LogicalGet>(table_index, std::move(scan_fn), std::move(raw_bind), std::move(returned_types),
	                                 std::move(returned_names));
	vector<ColumnIndex> col_ids;
	for (idx_t i = 0; i < bind_ref.names.size(); i++) {
		col_ids.emplace_back(i);
	}
	get->SetColumnIds(std::move(col_ids));
	get->ResolveOperatorTypes();
	return get;
}

int main() {
	// 1. Session SQL must enforce binary NLS comparison/sort alongside UTC/ISO formats.
	string session_sql = ORACLE_SESSION_TEMPORAL_SQL;
	Require(session_sql.find("NLS_COMP = 'BINARY'") != string::npos);
	Require(session_sql.find("NLS_SORT = 'BINARY'") != string::npos);

	// 2. Column pushability whitelist and CLOB/LONG/collation guards.
	Require(IsOracleOrderByColumnPushable(LogicalType::INTEGER, "NUMBER"));
	Require(IsOracleOrderByColumnPushable(LogicalType::BIGINT, "NUMBER"));
	Require(IsOracleOrderByColumnPushable(LogicalType::DECIMAL(18, 2), "NUMBER"));
	Require(IsOracleOrderByColumnPushable(LogicalType::DOUBLE, "BINARY_DOUBLE"));
	Require(IsOracleOrderByColumnPushable(LogicalType::TIMESTAMP, "DATE"));
	Require(IsOracleOrderByColumnPushable(LogicalType::TIMESTAMP_TZ, "TIMESTAMP(6) WITH TIME ZONE"));
	Require(IsOracleOrderByColumnPushable(LogicalType::VARCHAR_COLLATION("oracle_exact_numeric"), "NUMBER"));
	Require(IsOracleOrderByColumnPushable(LogicalType::VARCHAR, "VARCHAR2"));
	Require(IsOracleOrderByColumnPushable(LogicalType::VARCHAR, "varchar2(64)"));
	Require(IsOracleOrderByColumnPushable(LogicalType::VARCHAR, "NVARCHAR2"));
	Require(IsOracleOrderByColumnPushable(LogicalType::VARCHAR, "CHAR"));
	Require(IsOracleOrderByColumnPushable(LogicalType::VARCHAR, "NCHAR"));
	Require(IsOracleOrderByColumnPushable(LogicalType::VARCHAR, "ROWID"));
	Require(IsOracleOrderByColumnPushable(LogicalType::VARCHAR, "UROWID"));

	Require(!IsOracleOrderByColumnPushable(LogicalType::VARCHAR, "CLOB"));
	Require(!IsOracleOrderByColumnPushable(LogicalType::VARCHAR, "NCLOB"));
	Require(!IsOracleOrderByColumnPushable(LogicalType::VARCHAR, "LONG"));
	Require(!IsOracleOrderByColumnPushable(LogicalType::VARCHAR, "XMLTYPE"));
	Require(!IsOracleOrderByColumnPushable(LogicalType::VARCHAR, "JSON"));
	Require(!IsOracleOrderByColumnPushable(LogicalType::VARCHAR, "INTERVAL DAY(2) TO SECOND(6)"));
	Require(!IsOracleOrderByColumnPushable(LogicalType::VARCHAR, ""));
	Require(!IsOracleOrderByColumnPushable(LogicalType::VARCHAR_COLLATION("NOCASE"), "VARCHAR2"));
	Require(!IsOracleOrderByColumnPushable(LogicalType::BLOB, "BLOB"));
	Require(!IsOracleOrderByColumnPushable(LogicalType::BOOLEAN, "NUMBER"));

	// 3. BuildOracleScanSQL generation checks.
	auto make_col = [](const string &name, bool is_row_id, bool is_tz) {
		OracleSelectColumn c;
		c.remote_name = name;
		c.is_row_id = is_row_id;
		c.is_timestamp_tz = is_tz;
		return c;
	};
	auto make_order = [](const string &name, OrderType dir, OrderByNullType nulls) {
		OracleOrderBySQLItem o;
		o.remote_name = name;
		o.direction = dir;
		o.null_order = nulls;
		return o;
	};
	{
		vector<OracleSelectColumn> cols = {
		    make_col("ID", false, false),
		    make_col("HEAT_NO", false, false),
		    make_col("MATER_NO", false, false),
		    make_col("MATER_NAME", false, false),
		};
		// Plain scan
		Require(BuildOracleScanSQL("ZJIMS", "AOD_MATER", cols, "", {}, false, 0, 0, true) ==
		        "SELECT \"ID\", \"HEAT_NO\", \"MATER_NO\", \"MATER_NAME\" FROM \"ZJIMS\".\"AOD_MATER\"");

		// Plain LIMIT without ORDER BY
		Require(BuildOracleScanSQL("ZJIMS", "AOD_MATER", cols, "", {}, true, 21, 0, true) ==
		        "SELECT \"ID\", \"HEAT_NO\", \"MATER_NO\", \"MATER_NAME\" FROM \"ZJIMS\".\"AOD_MATER\" WHERE ROWNUM <= 21");

		// Customer query shape: ORDER BY "ID" ASC NULLS LAST LIMIT 21
		vector<OracleOrderBySQLItem> orders = {
		    make_order("ID", OrderType::ASCENDING, OrderByNullType::NULLS_LAST),
		};
		Require(BuildOracleScanSQL("ZJIMS", "AOD_MATER", cols, "", orders, true, 21, 0, true) ==
		        "SELECT \"__c0\", \"__c1\", \"__c2\", \"__c3\" FROM ("
		        "SELECT \"__t\".\"ID\" AS \"__c0\", \"__t\".\"HEAT_NO\" AS \"__c1\", "
		        "\"__t\".\"MATER_NO\" AS \"__c2\", \"__t\".\"MATER_NAME\" AS \"__c3\" "
		        "FROM \"ZJIMS\".\"AOD_MATER\" \"__t\" ORDER BY \"__t\".\"ID\" ASC NULLS LAST"
		        ") WHERE ROWNUM <= 21");

		// Pagination with OFFSET > 0
		Require(BuildOracleScanSQL("ZJIMS", "AOD_MATER", cols, "", orders, true, 21, 40, true) ==
		        "SELECT \"__c0\", \"__c1\", \"__c2\", \"__c3\" FROM ("
		        "SELECT \"__c0\", \"__c1\", \"__c2\", \"__c3\", ROWNUM AS \"__rn\" FROM ("
		        "SELECT \"__t\".\"ID\" AS \"__c0\", \"__t\".\"HEAT_NO\" AS \"__c1\", "
		        "\"__t\".\"MATER_NO\" AS \"__c2\", \"__t\".\"MATER_NAME\" AS \"__c3\" "
		        "FROM \"ZJIMS\".\"AOD_MATER\" \"__t\" ORDER BY \"__t\".\"ID\" ASC NULLS LAST"
		        ") WHERE ROWNUM <= 61) WHERE \"__rn\" > 40");

		// LIMIT 0
		Require(BuildOracleScanSQL("ZJIMS", "AOD_MATER", cols, "", orders, true, 0, 0, true)
		            .find("WHERE ROWNUM <= 0") != string::npos);

		// WHERE + ORDER BY + LIMIT + mixed NULLS + TIMESTAMP_TZ projection/sort
		vector<OracleSelectColumn> tz_cols = {
		    make_col("UPDATED_AT", false, true),
		    make_col("ID", false, false),
		};
		vector<OracleOrderBySQLItem> mixed_orders = {
		    make_order("UPDATED_AT", OrderType::DESCENDING, OrderByNullType::NULLS_FIRST),
		    make_order("ID", OrderType::ASCENDING, OrderByNullType::NULLS_LAST),
		};
		auto tz_sql = BuildOracleScanSQL("ZJIMS", "AOD_MATER", tz_cols, "\"ID\" IS NOT NULL", mixed_orders, true, 10, 0,
		                                 true);
		Require(tz_sql ==
		        "SELECT \"__c0\", \"__c1\" FROM ("
		        "SELECT TO_CHAR(\"__t\".\"UPDATED_AT\" AT TIME ZONE '+00:00', 'SYYYY-MM-DD HH24:MI:SS.FF6 TZH:TZM') AS \"__c0\", "
		        "\"__t\".\"ID\" AS \"__c1\" "
		        "FROM \"ZJIMS\".\"AOD_MATER\" \"__t\" WHERE (\"ID\" IS NOT NULL) "
		        "ORDER BY \"__t\".\"UPDATED_AT\" DESC NULLS FIRST, \"__t\".\"ID\" ASC NULLS LAST"
		        ") WHERE ROWNUM <= 10");

		// Defensive guard when allow_limit_pushdown=false
		auto no_limit_sql = BuildOracleScanSQL("ZJIMS", "AOD_MATER", cols, "", orders, true, 21, 0, false);
		Require(no_limit_sql.find("ROWNUM <=") == string::npos);
		Require(no_limit_sql.find("ORDER BY \"__t\".\"ID\" ASC NULLS LAST") != string::npos);

		// Sort key omitted from SELECT list still compiles cleanly in inner query.
		vector<OracleSelectColumn> heat_only = {make_col("HEAT_NO", false, false)};
		auto unprojected_sort_sql = BuildOracleScanSQL("ZJIMS", "AOD_MATER", heat_only, "", orders, true, 5, 0, true);
		Require(unprojected_sort_sql ==
		        "SELECT \"__c0\" FROM ("
		        "SELECT \"__t\".\"HEAT_NO\" AS \"__c0\" "
		        "FROM \"ZJIMS\".\"AOD_MATER\" \"__t\" ORDER BY \"__t\".\"ID\" ASC NULLS LAST"
		        ") WHERE ROWNUM <= 5");
	}

	// 4. Optimizer logical-plan pushdown & rejection checks.
	DuckDB db(nullptr);
	auto &db_config = DBConfig::GetConfig(*db.instance);
	if (!db_config.GetOptionByName("oracle_topn_pushdown")) {
		db_config.AddExtensionOption("oracle_topn_pushdown",
		                             "Whether to push down ORDER BY ... LIMIT [OFFSET] (TopN) queries to Oracle",
		                             LogicalType::BOOLEAN, Value::BOOLEAN(true));
	}
	Connection con(db);
	Require(con.Query("SET default_null_order = 'NULLS_LAST_ON_ASC_FIRST_ON_DESC'")->HasError() == false);
	con.BeginTransaction();
	auto table_entry = CreateTestTableEntry(*con.context);

	// 4a. LogicalTopN -> LogicalProjection -> LogicalGet pushes down & resolves NULLS order.
	{
		ODBCBindData *bind_data = nullptr;
		auto get = CreateOracleGet(*con.context, *table_entry, 10, bind_data);

		vector<unique_ptr<Expression>> proj_exprs;
		proj_exprs.push_back(make_uniq<BoundColumnRefExpression>(LogicalType::VARCHAR, ColumnBinding(10, 0)));
		proj_exprs.push_back(make_uniq<BoundColumnRefExpression>(LogicalType::VARCHAR, ColumnBinding(10, 1)));
		auto proj = make_uniq<LogicalProjection>(11, std::move(proj_exprs));
		proj->children.push_back(std::move(get));
		proj->ResolveOperatorTypes();

		vector<BoundOrderByNode> orders;
		orders.emplace_back(OrderType::ASCENDING, OrderByNullType::ORDER_DEFAULT,
		                    make_uniq<BoundColumnRefExpression>(LogicalType::VARCHAR, ColumnBinding(11, 0)));
		orders.emplace_back(OrderType::DESCENDING, OrderByNullType::ORDER_DEFAULT,
		                    make_uniq<BoundColumnRefExpression>(LogicalType::VARCHAR, ColumnBinding(11, 1)));
		auto topn = make_uniq<LogicalTopN>(std::move(orders), 21, 5);
		topn->children.push_back(std::move(proj));
		topn->ResolveOperatorTypes();

		unique_ptr<LogicalOperator> plan = std::move(topn);
		ODBCOptimizer::OptimizeODBCScan(*con.context, plan);
		Require(plan->type == LogicalOperatorType::LOGICAL_PROJECTION);
		Require(bind_data->has_limit && bind_data->limit_count == 21 && bind_data->offset_count == 5);
		Require(bind_data->order_by.size() == 2);
		Require(bind_data->order_by[0].column_index == 0 && bind_data->order_by[0].direction == OrderType::ASCENDING &&
		        bind_data->order_by[0].null_order == OrderByNullType::NULLS_LAST);
		Require(bind_data->order_by[1].column_index == 1 && bind_data->order_by[1].direction == OrderType::DESCENDING &&
		        bind_data->order_by[1].null_order == OrderByNullType::NULLS_FIRST);
	}

	// 4b. CLOB column ORDER BY must NOT be pushed down.
	{
		ODBCBindData *bind_data = nullptr;
		auto get = CreateOracleGet(*con.context, *table_entry, 20, bind_data);
		vector<BoundOrderByNode> orders;
		orders.emplace_back(OrderType::ASCENDING, OrderByNullType::NULLS_LAST,
		                    make_uniq<BoundColumnRefExpression>(LogicalType::VARCHAR, ColumnBinding(20, 3)));
		auto topn = make_uniq<LogicalTopN>(std::move(orders), 21, 0);
		topn->children.push_back(std::move(get));
		topn->ResolveOperatorTypes();

		unique_ptr<LogicalOperator> plan = std::move(topn);
		ODBCOptimizer::OptimizeODBCScan(*con.context, plan);
		Require(plan->type == LogicalOperatorType::LOGICAL_TOP_N);
		Require(!bind_data->has_limit && bind_data->order_by.empty());
	}

	// 4c. Intermediate LogicalFilter blocks pushdown.
	{
		ODBCBindData *bind_data = nullptr;
		auto get = CreateOracleGet(*con.context, *table_entry, 30, bind_data);
		auto filter = make_uniq<LogicalFilter>(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
		filter->children.push_back(std::move(get));
		filter->ResolveOperatorTypes();

		vector<BoundOrderByNode> orders;
		orders.emplace_back(OrderType::ASCENDING, OrderByNullType::NULLS_LAST,
		                    make_uniq<BoundColumnRefExpression>(LogicalType::VARCHAR, ColumnBinding(30, 0)));
		auto topn = make_uniq<LogicalTopN>(std::move(orders), 21, 0);
		topn->children.push_back(std::move(filter));
		topn->ResolveOperatorTypes();

		unique_ptr<LogicalOperator> plan = std::move(topn);
		ODBCOptimizer::OptimizeODBCScan(*con.context, plan);
		Require(plan->type == LogicalOperatorType::LOGICAL_TOP_N);
		Require(!bind_data->has_limit && bind_data->order_by.empty());
	}

	// 4d. Expression ORDER BY (BoundCastExpression) stays local.
	{
		ODBCBindData *bind_data = nullptr;
		auto get = CreateOracleGet(*con.context, *table_entry, 40, bind_data);
		auto cast_expr = BoundCastExpression::AddCastToType(
		    *con.context, make_uniq<BoundColumnRefExpression>(LogicalType::VARCHAR, ColumnBinding(40, 0)),
		    LogicalType::BIGINT);
		vector<BoundOrderByNode> orders;
		orders.emplace_back(OrderType::ASCENDING, OrderByNullType::NULLS_LAST, std::move(cast_expr));
		auto topn = make_uniq<LogicalTopN>(std::move(orders), 21, 0);
		topn->children.push_back(std::move(get));
		topn->ResolveOperatorTypes();

		unique_ptr<LogicalOperator> plan = std::move(topn);
		ODBCOptimizer::OptimizeODBCScan(*con.context, plan);
		Require(plan->type == LogicalOperatorType::LOGICAL_TOP_N);
		Require(!bind_data->has_limit && bind_data->order_by.empty());
	}

	// 4e. Unpushable table filter on LogicalGet blocks pushdown.
	{
		ODBCBindData *bind_data = nullptr;
		auto get = CreateOracleGet(*con.context, *table_entry, 50, bind_data);
		get->table_filters.filters[99] = make_uniq<ConstantFilter>(ExpressionType::COMPARE_EQUAL, Value("abc"));
		vector<BoundOrderByNode> orders;
		orders.emplace_back(OrderType::ASCENDING, OrderByNullType::NULLS_LAST,
		                    make_uniq<BoundColumnRefExpression>(LogicalType::VARCHAR, ColumnBinding(50, 0)));
		auto topn = make_uniq<LogicalTopN>(std::move(orders), 21, 0);
		topn->children.push_back(std::move(get));
		topn->ResolveOperatorTypes();

		unique_ptr<LogicalOperator> plan = std::move(topn);
		ODBCOptimizer::OptimizeODBCScan(*con.context, plan);
		Require(plan->type == LogicalOperatorType::LOGICAL_TOP_N);
		Require(!bind_data->has_limit && bind_data->order_by.empty());
	}

	// 4f. OFFSET + LIMIT overflow blocks pushdown.
	{
		ODBCBindData *bind_data = nullptr;
		auto get = CreateOracleGet(*con.context, *table_entry, 60, bind_data);
		vector<BoundOrderByNode> orders;
		orders.emplace_back(OrderType::ASCENDING, OrderByNullType::NULLS_LAST,
		                    make_uniq<BoundColumnRefExpression>(LogicalType::VARCHAR, ColumnBinding(60, 0)));
		auto topn = make_uniq<LogicalTopN>(std::move(orders), 21, NumericLimits<idx_t>::Maximum());
		topn->children.push_back(std::move(get));
		topn->ResolveOperatorTypes();

		unique_ptr<LogicalOperator> plan = std::move(topn);
		ODBCOptimizer::OptimizeODBCScan(*con.context, plan);
		Require(plan->type == LogicalOperatorType::LOGICAL_TOP_N);
		Require(!bind_data->has_limit && bind_data->order_by.empty());
	}

	// 4g. Unfused LogicalLimit -> LogicalOrder -> LogicalGet fuses and pushes down.
	{
		ODBCBindData *bind_data = nullptr;
		auto get = CreateOracleGet(*con.context, *table_entry, 70, bind_data);
		vector<BoundOrderByNode> orders;
		orders.emplace_back(OrderType::ASCENDING, OrderByNullType::NULLS_LAST,
		                    make_uniq<BoundColumnRefExpression>(LogicalType::VARCHAR_COLLATION("oracle_exact_numeric"),
		                                                        ColumnBinding(70, 2)));
		auto order = make_uniq<LogicalOrder>(std::move(orders));
		order->children.push_back(std::move(get));
		order->ResolveOperatorTypes();

		auto limit = make_uniq<LogicalLimit>(BoundLimitNode::ConstantValue(21), BoundLimitNode::ConstantValue(10));
		limit->children.push_back(std::move(order));
		limit->ResolveOperatorTypes();

		unique_ptr<LogicalOperator> plan = std::move(limit);
		ODBCOptimizer::OptimizeODBCScan(*con.context, plan);
		Require(plan->type == LogicalOperatorType::LOGICAL_GET);
		Require(bind_data->has_limit && bind_data->limit_count == 21 && bind_data->offset_count == 10);
		Require(bind_data->order_by.size() == 1 && bind_data->order_by[0].column_index == 2);
	}

	// 4h. Unbounded LogicalOrder without LIMIT must NOT be pushed down.
	{
		ODBCBindData *bind_data = nullptr;
		auto get = CreateOracleGet(*con.context, *table_entry, 80, bind_data);
		vector<BoundOrderByNode> orders;
		orders.emplace_back(OrderType::ASCENDING, OrderByNullType::NULLS_LAST,
		                    make_uniq<BoundColumnRefExpression>(LogicalType::VARCHAR, ColumnBinding(80, 0)));
		auto order = make_uniq<LogicalOrder>(std::move(orders));
		order->children.push_back(std::move(get));
		order->ResolveOperatorTypes();

		unique_ptr<LogicalOperator> plan = std::move(order);
		ODBCOptimizer::OptimizeODBCScan(*con.context, plan);
		Require(plan->type == LogicalOperatorType::LOGICAL_ORDER_BY);
		Require(!bind_data->has_limit && bind_data->order_by.empty());
	}

	// 4i. Projected column subset (column_ids={4}) + absolute table_filters key 4 (pushable ConstantFilter +
	// DuckDB TopN OptionalFilter(DynamicFilter)) MUST push down cleanly.
	{
		unique_ptr<FunctionData> raw_bind;
		auto scan_fn = table_entry->GetScanFunction(*con.context, raw_bind);
		auto *bind_data = &raw_bind->Cast<ODBCBindData>();
		auto get = make_uniq<LogicalGet>(95, scan_fn, std::move(raw_bind), bind_data->types, bind_data->names);
		vector<ColumnIndex> subset_cols;
		subset_cols.emplace_back(4); // UPDATED_AT only -> column_ids.size() == 1, absolute index == 4
		get->SetColumnIds(std::move(subset_cols));
		get->ResolveOperatorTypes();

		auto filter_data = make_shared_ptr<DynamicFilterData>();
		filter_data->filter = make_uniq<ConstantFilter>(ExpressionType::COMPARE_GREATERTHAN, Value::TIMESTAMPTZ(timestamp_tz_t(0)));
		auto or_filter = make_uniq<ConjunctionOrFilter>();
		or_filter->child_filters.push_back(make_uniq<IsNullFilter>());
		or_filter->child_filters.push_back(make_uniq<DynamicFilter>(filter_data));
		auto and_filter = make_uniq<ConjunctionAndFilter>();
		and_filter->child_filters.push_back(
		    make_uniq<ConstantFilter>(ExpressionType::COMPARE_GREATERTHANOREQUALTO, Value::TIMESTAMPTZ(timestamp_tz_t(100))));
		and_filter->child_filters.push_back(make_uniq<OptionalFilter>(std::move(or_filter)));
		get->table_filters.filters[4] = std::move(and_filter);

		vector<BoundOrderByNode> orders;
		orders.emplace_back(OrderType::ASCENDING, OrderByNullType::NULLS_LAST,
		                    make_uniq<BoundColumnRefExpression>(LogicalType::TIMESTAMP_TZ, ColumnBinding(95, 0)));
		auto topn = make_uniq<LogicalTopN>(std::move(orders), 21, 5);
		topn->children.push_back(std::move(get));
		topn->ResolveOperatorTypes();

		unique_ptr<LogicalOperator> plan = std::move(topn);
		ODBCOptimizer::OptimizeODBCScan(*con.context, plan);
		Require(plan->type == LogicalOperatorType::LOGICAL_GET);
		Require(bind_data->has_limit && bind_data->limit_count == 21 && bind_data->offset_count == 5);
		Require(bind_data->order_by.size() == 1 && bind_data->order_by[0].column_index == 4);

		// Also verify ODBCScanToString displays OrderBy, Limit and Offset.
		TableFunctionToStringInput to_str_input(scan_fn, bind_data);
		auto info = scan_fn.to_string(to_str_input);
		Require(info["Table"] == "AOD_MATER");
		Require(info["OrderBy"] == "UPDATED_AT ASC NULLS LAST");
		Require(info["Limit"] == "21");
		Require(info["Offset"] == "5");
	}

	// 4j. Unpushable ConstantFilter (TIME value) on valid column index 0 blocks TopN pushdown.
	{
		ODBCBindData *bind_data = nullptr;
		auto get = CreateOracleGet(*con.context, *table_entry, 100, bind_data);
		get->table_filters.filters[0] = make_uniq<ConstantFilter>(ExpressionType::COMPARE_EQUAL, Value::TIME(12, 0, 0, 0));
		vector<BoundOrderByNode> orders;
		orders.emplace_back(OrderType::ASCENDING, OrderByNullType::NULLS_LAST,
		                    make_uniq<BoundColumnRefExpression>(LogicalType::VARCHAR, ColumnBinding(100, 0)));
		auto topn = make_uniq<LogicalTopN>(std::move(orders), 21, 0);
		topn->children.push_back(std::move(get));
		topn->ResolveOperatorTypes();

		unique_ptr<LogicalOperator> plan = std::move(topn);
		ODBCOptimizer::OptimizeODBCScan(*con.context, plan);
		Require(plan->type == LogicalOperatorType::LOGICAL_TOP_N);
		Require(!bind_data->has_limit && bind_data->order_by.empty());
	}

	// 4k. Unfused LogicalLimit -> outer Projection -> LogicalOrder -> inner Projection -> LogicalGet.
	{
		ODBCBindData *bind_data = nullptr;
		auto get = CreateOracleGet(*con.context, *table_entry, 110, bind_data);
		vector<unique_ptr<Expression>> inner_exprs;
		inner_exprs.push_back(make_uniq<BoundColumnRefExpression>(LogicalType::VARCHAR, ColumnBinding(110, 0)));
		auto inner_proj = make_uniq<LogicalProjection>(111, std::move(inner_exprs));
		inner_proj->children.push_back(std::move(get));
		inner_proj->ResolveOperatorTypes();

		vector<BoundOrderByNode> orders;
		orders.emplace_back(OrderType::ASCENDING, OrderByNullType::NULLS_LAST,
		                    make_uniq<BoundColumnRefExpression>(LogicalType::VARCHAR, ColumnBinding(111, 0)));
		auto order = make_uniq<LogicalOrder>(std::move(orders));
		order->children.push_back(std::move(inner_proj));
		order->ResolveOperatorTypes();

		vector<unique_ptr<Expression>> outer_exprs;
		outer_exprs.push_back(make_uniq<BoundColumnRefExpression>(LogicalType::VARCHAR, ColumnBinding(111, 0)));
		auto outer_proj = make_uniq<LogicalProjection>(112, std::move(outer_exprs));
		outer_proj->children.push_back(std::move(order));
		outer_proj->ResolveOperatorTypes();

		auto limit = make_uniq<LogicalLimit>(BoundLimitNode::ConstantValue(21), BoundLimitNode::ConstantValue(5));
		limit->children.push_back(std::move(outer_proj));
		limit->ResolveOperatorTypes();

		unique_ptr<LogicalOperator> plan = std::move(limit);
		ODBCOptimizer::OptimizeODBCScan(*con.context, plan);
		Require(plan->type == LogicalOperatorType::LOGICAL_PROJECTION);
		Require(plan->children.size() == 1 && plan->children[0]->type == LogicalOperatorType::LOGICAL_PROJECTION);
		Require(plan->children[0]->children.size() == 1 &&
		        plan->children[0]->children[0]->type == LogicalOperatorType::LOGICAL_GET);
		Require(bind_data->has_limit && bind_data->limit_count == 21 && bind_data->offset_count == 5);
		Require(bind_data->order_by.size() == 1 && bind_data->order_by[0].column_index == 0);
	}

	// 4l. Unfused LogicalOrder with non-empty projection_map must NOT be pushed down.
	{
		ODBCBindData *bind_data = nullptr;
		auto get = CreateOracleGet(*con.context, *table_entry, 120, bind_data);
		vector<BoundOrderByNode> orders;
		orders.emplace_back(OrderType::ASCENDING, OrderByNullType::NULLS_LAST,
		                    make_uniq<BoundColumnRefExpression>(LogicalType::VARCHAR, ColumnBinding(120, 0)));
		auto order = make_uniq<LogicalOrder>(std::move(orders));
		order->projection_map.push_back(0);
		order->children.push_back(std::move(get));
		order->ResolveOperatorTypes();

		auto limit = make_uniq<LogicalLimit>(BoundLimitNode::ConstantValue(21), BoundLimitNode());
		limit->children.push_back(std::move(order));
		limit->ResolveOperatorTypes();

		unique_ptr<LogicalOperator> plan = std::move(limit);
		ODBCOptimizer::OptimizeODBCScan(*con.context, plan);
		Require(plan->type == LogicalOperatorType::LOGICAL_LIMIT);
		Require(!bind_data->has_limit && bind_data->order_by.empty());
	}

	// 4m. oracle_topn_pushdown = false disables TopN pushdown while keeping plain LIMIT pushdown.
	con.Commit();
	Require(con.Query("SET oracle_topn_pushdown = false")->HasError() == false);
	con.BeginTransaction();
	{
		ODBCBindData *bind_data = nullptr;
		auto get = CreateOracleGet(*con.context, *table_entry, 90, bind_data);
		vector<BoundOrderByNode> orders;
		orders.emplace_back(OrderType::ASCENDING, OrderByNullType::NULLS_LAST,
		                    make_uniq<BoundColumnRefExpression>(LogicalType::VARCHAR, ColumnBinding(90, 0)));
		auto topn = make_uniq<LogicalTopN>(std::move(orders), 21, 0);
		topn->children.push_back(std::move(get));
		topn->ResolveOperatorTypes();

		unique_ptr<LogicalOperator> plan = std::move(topn);
		ODBCOptimizer::OptimizeODBCScan(*con.context, plan);
		Require(plan->type == LogicalOperatorType::LOGICAL_TOP_N);
		Require(!bind_data->has_limit && bind_data->order_by.empty());
	}
	con.Commit();

	std::cout << "PASS: Oracle LOGICAL_TOP_N pushdown contracts and optimizer plan tests\n";
	return 0;
}

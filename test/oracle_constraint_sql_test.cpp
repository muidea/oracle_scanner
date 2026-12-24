#include "odbc_scanner.hpp"
#include "storage/odbc_catalog.hpp"
#include <iostream>
#include <stdexcept>

using namespace duckdb;

static void RequireAt(bool ok, int line) {
	if (!ok) {
		throw std::runtime_error("Oracle constraint SQL contract failed at line " + std::to_string(line));
	}
}
#define Require(ok) RequireAt((ok), __LINE__)

int main() {
	// Guard against Oracle 11g ORA-01417 (multiple outer-join table predicates) while
	// preserving the scalar index_owner subquery guard when index_name is NULL.
	for (bool search_condition_vc : {false, true}) {
		OracleRelationalCapabilities caps {search_condition_vc, false, false, false};
		auto sql = OracleRelationalMetadataSQL("constraints", "TEST_USER", caps, {"ORDERS"});
		Require(sql.find("CASE WHEN c.index_name IS NOT NULL THEN NVL(") != string::npos);
		Require(sql.find("LEFT JOIN all_constraints rc ON rc.owner=c.r_owner AND rc.constraint_name=c.r_constraint_name") !=
		        string::npos);
		Require(sql.find("LEFT JOIN all_cons_columns rcc ON rcc.owner=rc.owner AND rcc.constraint_name=rc.constraint_name") !=
		        string::npos);
		Require(sql.find("ON c.constraint_type='R'") == string::npos);
		Require(sql.find("ON rc.owner IS NOT NULL") == string::npos);
		Require(sql.find("AND c.table_name IN ('ORDERS')") != string::npos);
	}
	for (bool virtual_columns : {false, true}) {
		OracleRelationalCapabilities caps {false, false, false, virtual_columns};
		auto sql = OracleRelationalMetadataSQL("columnProperties", "TEST_USER", caps, {"ORDERS"});
		Require(sql.find("AND c.column_id IS NOT NULL") != string::npos);
		Require(sql.find("AND c.table_name IN ('ORDERS')") != string::npos);
		if (virtual_columns) {
			Require(sql.find("FROM all_tab_cols c") != string::npos);
		} else {
			Require(sql.find("FROM all_tab_columns c") != string::npos);
		}
	}
	std::cout << "PASS: Oracle constraints SQL avoids ORA-01417 outer-join predicates and preserves index_owner guard\n";
	return 0;
}

#pragma once

#include "duckdb.hpp"
#include "duckdb/common/types/value.hpp"
#include "duckdb/storage/table/scan_state.hpp"
#include "duckdb/planner/expression.hpp"
#include "duckdb/planner/table_filter_set.hpp"

namespace duckdb {
namespace snowflake {

//! SnowflakeQueryBuilder: writes the Snowflake SQL for a pushed-down scan
//!
//! DuckDB hands the scan its projected columns and a TableFilterSet. Both are
//! written straight to Snowflake SQL here. DuckDB's own SQL writer is not used:
//! it emits DuckDB type names (TIMESTAMP_US, ...) and DuckDB string escaping,
//! which Snowflake reads differently.
class SnowflakeQueryBuilder {
public:
	//! Build a complete SELECT query
	//! Input:
	//!   - table_name: Qualified table name (e.g., "database.schema.table")
	//!   - projection_columns: Columns to select (empty = SELECT *)
	//!   - filter_set: DuckDB's pushed-down filters
	//!   - column_names: Maps filter column indices to names
	static string BuildQuery(const string &table_name, const vector<string> &projection_columns,
	                         TableFilterSet *filter_set, const vector<string> &column_names);

	//! Write a constant as a Snowflake SQL expression of the same type and value.
	//! Returns an empty string if Snowflake cannot represent the value.
	static string WriteConstant(const Value &value);

	//! Whether filters on a column can be pushed to Snowflake with the same
	//! result. snowflake_type is the column's Snowflake type from the Arrow field
	//! metadata (TEXT, VARIANT, ...), empty if the driver did not send it.
	static bool SupportsFilterPushdown(const string &snowflake_type, const LogicalType &type);

private:
	//! Build the WHERE clause condition from DuckDB filters
	//! Returns an empty string if there are no filters
	static string BuildWhereClause(TableFilterSet *filter_set, const vector<string> &column_names);

	//! Write a bound filter expression on one (already quoted) column as Snowflake SQL.
	//! Returns an empty string if the expression cannot be written as Snowflake SQL.
	static string TransformFilterExpression(const Expression &expr, const string &column_name);

	//! True if the filter is an internal filter (optional, dynamic, ...), or an
	//! AND of only internal filters. Internal filters only prune rows, so they
	//! can be dropped without a change to the result.
	static bool IsInternalOnly(const Expression &expr);
};

//! Quote a Snowflake identifier when its characters or case would otherwise
//! make Snowflake's parser fold it to uppercase or reject it. Snowflake's
//! unquoted-identifier rules: first char A-Z or _, subsequent A-Z, 0-9, _, $.
//! Anything else (including lowercase) gets wrapped in double quotes with
//! internal quotes escaped by doubling.
string QuoteSnowflakeIdentifier(const string &name);

//! Test-only: render the SQL that SnowflakeQueryBuilder::BuildQuery would emit
//! for a given table, projection list (comma-separated), and optional single
//! equality filter on one of the projected columns. Lets query_builder.test
//! assert Snowflake-correct identifier quoting without a live Snowflake table
//! that has lowercase column names.
string RenderPushdownQueryForTest(const string &table_name, const string &projection_csv,
                                  const string &filter_eq_column);

} // namespace snowflake
} // namespace duckdb

#include "snowflake_query_builder.hpp"
#include "snowflake_debug.hpp"
#include "duckdb/common/exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/common/types/time.hpp"
#include "duckdb/common/types/timestamp.hpp"
#include "duckdb/common/types/interval.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/filter/table_filter_functions.hpp"
#include "duckdb/planner/table_filter_set.hpp"

namespace duckdb {
namespace snowflake {

string QuoteSnowflakeIdentifier(const string &name) {
	if (name.empty()) {
		return name;
	}
	auto is_first_ok = [](char c) {
		return (c >= 'A' && c <= 'Z') || c == '_';
	};
	auto is_rest_ok = [](char c) {
		return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '$';
	};
	bool needs_quotes = !is_first_ok(name[0]);
	for (size_t i = 1; !needs_quotes && i < name.size(); ++i) {
		if (!is_rest_ok(name[i])) {
			needs_quotes = true;
		}
	}
	if (!needs_quotes) {
		return name;
	}
	string out;
	out.reserve(name.size() + 2);
	out += '"';
	for (char ch : name) {
		if (ch == '"') {
			out += '"';
		}
		out += ch;
	}
	out += '"';
	return out;
}

//! Split a dotted identifier path on '.' boundaries while keeping quoted
//! identifiers ("a.b.c") intact.
static vector<string> SplitDottedIdentifier(const string &name) {
	vector<string> out;
	string current;
	bool in_quotes = false;
	for (size_t i = 0; i < name.size(); ++i) {
		char ch = name[i];
		if (ch == '"') {
			// Doubled quote inside a quoted identifier is an escaped quote.
			if (in_quotes && i + 1 < name.size() && name[i + 1] == '"') {
				current += ch;
				current += name[i + 1];
				++i;
				continue;
			}
			in_quotes = !in_quotes;
			current += ch;
		} else if (ch == '.' && !in_quotes) {
			out.push_back(current);
			current.clear();
		} else {
			current += ch;
		}
	}
	out.push_back(current);
	return out;
}

//! If the part is wrapped in double quotes, strip the outer quotes and
//! collapse doubled internal "" back to a single ". Otherwise return as-is.
static string UnquoteSnowflakeIdentifier(const string &part) {
	if (part.size() < 2 || part.front() != '"' || part.back() != '"') {
		return part;
	}
	string out;
	out.reserve(part.size() - 2);
	for (size_t i = 1; i + 1 < part.size(); ++i) {
		if (part[i] == '"' && i + 2 < part.size() && part[i + 1] == '"') {
			out += '"';
			++i;
		} else {
			out += part[i];
		}
	}
	return out;
}

//! Re-quote each dotted segment of a (possibly already-quoted) identifier
//! path per Snowflake's rules.
static string RequoteDottedIdentifier(const string &name) {
	auto parts = SplitDottedIdentifier(name);
	for (auto &p : parts) {
		p = QuoteSnowflakeIdentifier(UnquoteSnowflakeIdentifier(p));
	}
	return StringUtil::Join(parts, ".");
}

string SnowflakeQueryBuilder::BuildQuery(const string &table_name, const vector<string> &projection_columns,
                                         TableFilterSet *filter_set, const vector<string> &column_names) {
	auto split_parts = SplitDottedIdentifier(table_name);
	if (split_parts.empty() || (split_parts.size() == 1 && split_parts[0].empty())) {
		throw InvalidInputException("Invalid table name format: %s", table_name);
	}

	string sql = "SELECT ";
	if (projection_columns.empty()) {
		sql += "*";
	} else {
		for (idx_t i = 0; i < projection_columns.size(); i++) {
			if (i > 0) {
				sql += ", ";
			}
			sql += QuoteSnowflakeIdentifier(projection_columns[i]);
		}
	}
	sql += " FROM " + RequoteDottedIdentifier(table_name);

	auto where_clause = BuildWhereClause(filter_set, column_names);
	if (!where_clause.empty()) {
		sql += " WHERE " + where_clause;
	}
	return sql;
}

string SnowflakeQueryBuilder::BuildWhereClause(TableFilterSet *filter_set, const vector<string> &column_names) {
	if (!filter_set || !filter_set->HasFilters()) {
		return string();
	}

	vector<string> conditions;
	for (const auto &entry : *filter_set) {
		idx_t column_idx = entry.GetIndex().GetIndex();
		const auto &filter = entry.Filter();

		if (column_idx >= column_names.size()) {
			throw InternalException("Filter column index %llu out of range (have %llu columns)", column_idx,
			                        column_names.size());
		}

		const string &column_name = column_names[column_idx];
		auto &expr = ExpressionFilter::GetExpressionFilter(filter, "SnowflakeQueryBuilder::BuildWhereClause").expr;
		auto condition = TransformFilterExpression(*expr, QuoteSnowflakeIdentifier(column_name));
		if (!condition.empty()) {
			conditions.push_back(std::move(condition));
			continue;
		}
		// DuckDB removes a pushed filter from the plan and does not apply it again.
		// Only internal filters (optional, dynamic) may be dropped: they only prune rows.
		if (!IsInternalOnly(*expr)) {
			throw NotImplementedException("Filter '%s' on column '%s' is not supported for Snowflake pushdown. "
			                              "To use this query, disable pushdown with: ATTACH '' AS name (TYPE "
			                              "snowflake, ..., enable_pushdown false)",
			                              expr->ToString(), column_name);
		}
		DPRINT("Skipping internal filter on column '%s'\n", column_name.c_str());
	}
	return StringUtil::Join(conditions, " AND ");
}

static bool IsInternalFilterFunction(const Expression &expr) {
	return expr.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION &&
	       TableFilterFunctions::IsTableFilterFunction(expr.Cast<BoundFunctionExpression>().Function());
}

bool SnowflakeQueryBuilder::IsInternalOnly(const Expression &expr) {
	if (IsInternalFilterFunction(expr)) {
		return true;
	}
	if (expr.GetExpressionType() != ExpressionType::CONJUNCTION_AND) {
		return false;
	}
	for (auto &child : expr.Cast<BoundConjunctionExpression>().GetChildren()) {
		if (!IsInternalOnly(*child)) {
			return false;
		}
	}
	return true;
}

//! The filter subject is the scanned column itself
static bool IsColumnSubject(const Expression &expr) {
	return expr.GetExpressionClass() == ExpressionClass::BOUND_REF ||
	       expr.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF;
}

static string ComparisonOperator(ExpressionType type) {
	switch (type) {
	case ExpressionType::COMPARE_EQUAL:
		return "=";
	case ExpressionType::COMPARE_NOTEQUAL:
		return "!=";
	case ExpressionType::COMPARE_LESSTHAN:
		return "<";
	case ExpressionType::COMPARE_LESSTHANOREQUALTO:
		return "<=";
	case ExpressionType::COMPARE_GREATERTHAN:
		return ">";
	case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
		return ">=";
	case ExpressionType::COMPARE_DISTINCT_FROM:
		return "IS DISTINCT FROM";
	case ExpressionType::COMPARE_NOT_DISTINCT_FROM:
		return "IS NOT DISTINCT FROM";
	default:
		return string();
	}
}

//! Snowflake reads a backslash in a single-quoted string as an escape, so it is
//! escaped along with the quote.
static string WriteStringLiteral(const string &text) {
	string result = "'";
	for (char c : text) {
		switch (c) {
		case '\'':
			result += "''";
			break;
		case '\\':
			result += "\\\\";
			break;
		case '\0':
			result += "\\0";
			break;
		default:
			result += c;
			break;
		}
	}
	return result + "'";
}

//! Snowflake dates and timestamps span years 1 to 9999
static bool TryFormatDate(date_t date, string &result) {
	if (!Value::IsFinite(date)) {
		return false;
	}
	int32_t year, month, day;
	Date::Convert(date, year, month, day);
	if (year < 1 || year > 9999) {
		return false;
	}
	result = StringUtil::Format("%04d-%02d-%02d", year, month, day);
	return true;
}

//! Format nanoseconds since midnight as HH24:MI:SS.FF9
static bool TryFormatTimeOfDay(int64_t nanos, string &result) {
	if (nanos < 0 || nanos >= Interval::NANOS_PER_DAY) {
		// DuckDB allows 24:00:00, Snowflake does not
		return false;
	}
	auto seconds = nanos / Interval::NANOS_PER_SEC;
	result = StringUtil::Format("%02d:%02d:%02d.%09d", static_cast<int32_t>(seconds / 3600),
	                            static_cast<int32_t>(seconds / 60 % 60), static_cast<int32_t>(seconds % 60),
	                            static_cast<int32_t>(nanos % Interval::NANOS_PER_SEC));
	return true;
}

static bool TryFormatTimestamp(date_t date, int64_t time_nanos, string &result) {
	string date_part, time_part;
	if (!TryFormatDate(date, date_part) || !TryFormatTimeOfDay(time_nanos, time_part)) {
		return false;
	}
	result = date_part + " " + time_part;
	return true;
}

static bool TryFormatTimestamp(timestamp_t timestamp, string &result) {
	if (!Value::IsFinite(timestamp)) {
		return false;
	}
	date_t date;
	dtime_t time;
	Timestamp::Convert(timestamp, date, time);
	return TryFormatTimestamp(date, time.value * Interval::NANOS_PER_MICRO, result);
}

static bool TryFormatTimestamp(timestamp_ns_t timestamp, string &result) {
	if (!Value::IsFinite(timestamp)) {
		return false;
	}
	date_t date;
	dtime_t time;
	int32_t nanos;
	Timestamp::Convert(timestamp, date, time, nanos);
	return TryFormatTimestamp(date, time.value * Interval::NANOS_PER_MICRO + nanos, result);
}

static string WriteBlobLiteral(const string &bytes) {
	static constexpr const char *HEX_DIGITS = "0123456789ABCDEF";
	string hex;
	hex.reserve(bytes.size() * 2);
	for (auto c : bytes) {
		auto byte = static_cast<uint8_t>(c);
		hex += HEX_DIGITS[byte >> 4];
		hex += HEX_DIGITS[byte & 0xF];
	}
	return "TO_BINARY('" + hex + "', 'HEX')";
}

string SnowflakeQueryBuilder::WriteConstant(const Value &value) {
	if (value.IsNull()) {
		return "NULL";
	}
	string formatted;
	// Temporal values go through TO_* with an explicit format, so neither the
	// session's input formats nor TIMESTAMP_TYPE_MAPPING can change their meaning.
	switch (value.type().id()) {
	case LogicalTypeId::BOOLEAN:
		return BooleanValue::Get(value) ? "TRUE" : "FALSE";
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::DECIMAL:
		return value.ToString();
	case LogicalTypeId::DOUBLE: {
		auto dbl = DoubleValue::Get(value);
		if (Value::IsNan(dbl)) {
			return "'NaN'::FLOAT";
		}
		if (!Value::DoubleIsFinite(dbl)) {
			return dbl < 0 ? "'-inf'::FLOAT" : "'inf'::FLOAT";
		}
		return value.ToString();
	}
	case LogicalTypeId::VARCHAR:
		return WriteStringLiteral(StringValue::Get(value));
	case LogicalTypeId::BLOB:
		return WriteBlobLiteral(StringValue::Get(value));
	case LogicalTypeId::DATE:
		if (!TryFormatDate(DateValue::Get(value), formatted)) {
			return string();
		}
		return "TO_DATE('" + formatted + "', 'YYYY-MM-DD')";
	case LogicalTypeId::TIME:
		if (!TryFormatTimeOfDay(TimeValue::Get(value).value * Interval::NANOS_PER_MICRO, formatted)) {
			return string();
		}
		return "TO_TIME('" + formatted + "', 'HH24:MI:SS.FF9')";
	case LogicalTypeId::TIME_NS:
		if (!TryFormatTimeOfDay(value.GetValueUnsafe<int64_t>(), formatted)) {
			return string();
		}
		return "TO_TIME('" + formatted + "', 'HH24:MI:SS.FF9')";
	case LogicalTypeId::TIMESTAMP_SEC:
	case LogicalTypeId::TIMESTAMP_MS:
		return WriteConstant(value.DefaultCastAs(LogicalType::TIMESTAMP));
	case LogicalTypeId::TIMESTAMP:
		if (!TryFormatTimestamp(TimestampValue::Get(value), formatted)) {
			return string();
		}
		return "TO_TIMESTAMP_NTZ('" + formatted + "', 'YYYY-MM-DD HH24:MI:SS.FF9')";
	case LogicalTypeId::TIMESTAMP_NS:
		if (!TryFormatTimestamp(TimestampNSValue::Get(value), formatted)) {
			return string();
		}
		return "TO_TIMESTAMP_NTZ('" + formatted + "', 'YYYY-MM-DD HH24:MI:SS.FF9')";
	// TIMESTAMPTZ values are UTC instants
	case LogicalTypeId::TIMESTAMP_TZ:
		if (!TryFormatTimestamp(timestamp_t(TimestampTZValue::Get(value).value), formatted)) {
			return string();
		}
		return "TO_TIMESTAMP_TZ('" + formatted + " +00:00', 'YYYY-MM-DD HH24:MI:SS.FF9 TZH:TZM')";
	case LogicalTypeId::TIMESTAMP_TZ_NS:
		if (!TryFormatTimestamp(timestamp_ns_t(TimestampTZNSValue::Get(value).value), formatted)) {
			return string();
		}
		return "TO_TIMESTAMP_TZ('" + formatted + " +00:00', 'YYYY-MM-DD HH24:MI:SS.FF9 TZH:TZM')";
	default:
		return string();
	}
}

bool SnowflakeQueryBuilder::SupportsFilterPushdown(const string &snowflake_type, const LogicalType &type) {
	// WriteConstant must be able to write constants of the column type
	switch (type.id()) {
	case LogicalTypeId::BOOLEAN:
	case LogicalTypeId::TINYINT:
	case LogicalTypeId::SMALLINT:
	case LogicalTypeId::INTEGER:
	case LogicalTypeId::BIGINT:
	case LogicalTypeId::DECIMAL:
	case LogicalTypeId::DOUBLE:
	case LogicalTypeId::VARCHAR:
	case LogicalTypeId::BLOB:
	case LogicalTypeId::DATE:
	case LogicalTypeId::TIME:
	case LogicalTypeId::TIME_NS:
	case LogicalTypeId::TIMESTAMP_SEC:
	case LogicalTypeId::TIMESTAMP_MS:
	case LogicalTypeId::TIMESTAMP:
	case LogicalTypeId::TIMESTAMP_NS:
	case LogicalTypeId::TIMESTAMP_TZ:
	case LogicalTypeId::TIMESTAMP_TZ_NS:
		break;
	default:
		return false;
	}
	// VARIANT, OBJECT and ARRAY values arrive as JSON text, which DuckDB and
	// Snowflake compare differently. Without the Snowflake type a VARCHAR column
	// could be any of them.
	if (snowflake_type.empty()) {
		return type.id() != LogicalTypeId::VARCHAR;
	}
	auto upper = StringUtil::Upper(snowflake_type);
	return upper == "FIXED" || upper == "REAL" || upper == "TEXT" || upper == "BINARY" || upper == "BOOLEAN" ||
	       upper == "DATE" || upper == "TIME" || upper == "TIMESTAMP_NTZ" || upper == "TIMESTAMP_LTZ" ||
	       upper == "TIMESTAMP_TZ";
}

string SnowflakeQueryBuilder::TransformFilterExpression(const Expression &expr, const string &column_name) {
	if (BoundComparisonExpression::IsComparison(expr)) {
		auto &comparison = expr.Cast<BoundFunctionExpression>();
		auto comparison_type = comparison.GetExpressionType();
		auto &left = BoundComparisonExpression::Left(comparison);
		auto &right = BoundComparisonExpression::Right(comparison);
		optional_ptr<const BoundConstantExpression> constant;
		if (IsColumnSubject(left) && right.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
			constant = right.Cast<BoundConstantExpression>();
		} else if (IsColumnSubject(right) && left.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
			constant = left.Cast<BoundConstantExpression>();
			comparison_type = FlipComparisonExpression(comparison_type);
		} else {
			return string();
		}
		auto op = ComparisonOperator(comparison_type);
		auto constant_sql = WriteConstant(constant->GetValue());
		if (op.empty() || constant_sql.empty()) {
			return string();
		}
		return column_name + " " + op + " " + constant_sql;
	}

	switch (expr.GetExpressionClass()) {
	case ExpressionClass::BOUND_CONJUNCTION: {
		auto &conjunction = expr.Cast<BoundConjunctionExpression>();
		bool is_and = conjunction.GetExpressionType() == ExpressionType::CONJUNCTION_AND;
		vector<string> conditions;
		for (auto &child : conjunction.GetChildren()) {
			auto condition = TransformFilterExpression(*child, column_name);
			if (!condition.empty()) {
				conditions.push_back(std::move(condition));
			} else if (!is_and || !IsInternalOnly(*child)) {
				// Without this child the conjunction would select other rows
				return string();
			}
		}
		if (conditions.empty()) {
			return string();
		}
		return "(" + StringUtil::Join(conditions, is_and ? " AND " : " OR ") + ")";
	}
	case ExpressionClass::BOUND_OPERATOR: {
		auto &op = expr.Cast<BoundOperatorExpression>();
		auto &children = op.GetChildren();
		if (children.empty() || !IsColumnSubject(*children[0])) {
			return string();
		}
		switch (op.GetExpressionType()) {
		case ExpressionType::OPERATOR_IS_NULL:
			return column_name + " IS NULL";
		case ExpressionType::OPERATOR_IS_NOT_NULL:
			return column_name + " IS NOT NULL";
		case ExpressionType::COMPARE_IN: {
			vector<string> values;
			for (idx_t i = 1; i < children.size(); i++) {
				if (children[i]->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
					return string();
				}
				auto value = WriteConstant(children[i]->Cast<BoundConstantExpression>().GetValue());
				if (value.empty()) {
					return string();
				}
				values.push_back(std::move(value));
			}
			if (values.empty()) {
				return string();
			}
			return column_name + " IN (" + StringUtil::Join(values, ", ") + ")";
		}
		default:
			return string();
		}
	}
	case ExpressionClass::BOUND_FUNCTION: {
		auto &func = expr.Cast<BoundFunctionExpression>();
		auto &function_name = func.Function().GetName();
		if (function_name == OptionalFilterScalarFun::NAME && func.BindInfo()) {
			auto &data = func.BindInfo()->Cast<OptionalFilterFunctionData>();
			return data.child_filter_expr ? TransformFilterExpression(*data.child_filter_expr, column_name) : string();
		}
		if (function_name == SelectivityOptionalFilterScalarFun::NAME && func.BindInfo()) {
			auto &data = func.BindInfo()->Cast<SelectivityOptionalFilterFunctionData>();
			return data.child_filter_expr ? TransformFilterExpression(*data.child_filter_expr, column_name) : string();
		}
		if (function_name == DynamicFilterScalarFun::NAME && func.BindInfo() && !func.GetChildren().empty()) {
			// Runtime filter from a join: push its value once the join has set it
			auto &data = func.BindInfo()->Cast<DynamicFilterFunctionData>();
			if (!data.filter_data || !data.filter_data->initialized) {
				return string();
			}
			auto comparison = data.filter_data->ToExpression(*func.GetChildren()[0]);
			return TransformFilterExpression(*comparison, column_name);
		}
		return string();
	}
	default:
		return string();
	}
}

string RenderPushdownQueryForTest(const string &table_name, const string &projection_csv,
                                  const string &filter_eq_column) {
	vector<string> projection_columns;
	if (!projection_csv.empty()) {
		auto parts = StringUtil::Split(projection_csv, ",");
		for (auto &part : parts) {
			StringUtil::Trim(part);
			if (!part.empty()) {
				projection_columns.push_back(part);
			}
		}
	}

	TableFilterSet filter_set;
	TableFilterSet *filter_ptr = nullptr;
	if (!filter_eq_column.empty()) {
		if (projection_columns.empty()) {
			throw InvalidInputException(
			    "RenderPushdownQueryForTest: filter_eq_column requires a non-empty projection_csv");
		}
		idx_t found = projection_columns.size();
		for (idx_t i = 0; i < projection_columns.size(); ++i) {
			if (projection_columns[i] == filter_eq_column) {
				found = i;
				break;
			}
		}
		if (found == projection_columns.size()) {
			throw InvalidInputException("RenderPushdownQueryForTest: filter_eq_column '%s' not in projection list",
			                            filter_eq_column);
		}
		filter_set.PushFilter(ProjectionIndex(found), ExpressionFilter::CreateComparisonFilter(
		                                                  ExpressionType::COMPARE_EQUAL, Value("test_value")));
		filter_ptr = &filter_set;
	}

	return SnowflakeQueryBuilder::BuildQuery(table_name, projection_columns, filter_ptr, projection_columns);
}

} // namespace snowflake
} // namespace duckdb

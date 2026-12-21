#pragma once

#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/planner/sql_export_helpers.hpp"
#include "duckdb/planner/bound_expression_sql_exporter.hpp"
#include "duckdb/planner/logical_operator_ptr.hpp"
#include <cmath>
#include <cstring>

namespace bound_expression_sql_export_test {

using namespace duckdb;

using ExportResult = LogicalPlanVerificationResult<unique_ptr<ParsedExpression>>;

LogicalOperatorPtr OptimizeExportQuery(Connection &connection, const string &query);

LogicalOperatorPtr BindExportQuery(Connection &connection, const string &query);

optional_ptr<const Expression> FindExpression(const Expression &expression,
                                              const std::function<bool(const Expression &)> &matches);

optional_ptr<const Expression> FindExpression(const LogicalOperator &op,
                                              const std::function<bool(const Expression &)> &matches);

BoundExpressionSQLExportContext ResolveBinding(ColumnBinding target, vector<Identifier> names, LogicalType type);

void RequireRoundTrip(Connection &connection, const Expression &expression,
                      const BoundExpressionSQLExportContext &context, const string &from_clause,
                      const string &oracle_expression);

void RequireIssue(const ExportResult &result, LogicalPlanVerificationIssueCode code,
                  const LogicalPlanVerificationPath &path);

ExpressionPtr Constant(Value value);

ExpressionPtr BinaryRoundTrip(ClientContext &context, const Expression &expression,
                              const StorageCompatibility &compatibility = StorageCompatibility::Latest());

struct SQLBindingEntry {
	ColumnBinding binding;
	LogicalType type;
	Identifier name;
};

void CollectSQLBindings(const Expression &expression, vector<SQLBindingEntry> &entries);

} // namespace bound_expression_sql_export_test

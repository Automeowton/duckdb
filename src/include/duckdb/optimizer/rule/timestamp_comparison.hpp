//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/rule/timestamp_comparison.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/optimizer/rule.hpp"
#include "duckdb/function/scalar/string_functions.hpp"

namespace duckdb {

class TimeStampComparison : public Rule {
public:
	explicit TimeStampComparison(ExpressionRewriter &rewriter);

	ExpressionPtr Apply(LogicalOperator &op, const vector<reference<const ExpressionPtr>> &bindings,
	                    bool is_root) override;

	ExpressionPtr ApplyRule(BoundFunctionExpression *expr, ScalarFunction function, string pattern, bool is_not_like);

private:
	ClientContext &context;
};

} // namespace duckdb

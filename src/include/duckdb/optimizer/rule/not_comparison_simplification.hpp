//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/rule/not_comparison_simplification.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/optimizer/rule.hpp"

namespace duckdb {

// Rewrites NOT(comparison) into the negated comparison: NOT(a > b) -> a <= b
class NotComparisonSimplificationRule : public Rule {
public:
	explicit NotComparisonSimplificationRule(ExpressionRewriter &rewriter);

	ExpressionPtr Apply(LogicalOperator &op, const vector<reference<const ExpressionPtr>> &bindings,
	                    bool is_root) override;
};

} // namespace duckdb

//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/rule/conjunction_simplification.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/optimizer/rule.hpp"

namespace duckdb {

// The Conjunction Simplification rule rewrites conjunctions with a constant
class ConjunctionSimplificationRule : public Rule {
public:
	explicit ConjunctionSimplificationRule(ExpressionRewriter &rewriter);

	ExpressionPtr Apply(LogicalOperator &op, vector<reference<Expression>> &bindings, bool &changes_made,
	                    bool is_root) override;

	ExpressionPtr RemoveExpression(BoundConjunctionExpression &conj, const Expression &expr);
};

} // namespace duckdb

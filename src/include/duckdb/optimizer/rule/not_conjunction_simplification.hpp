//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/rule/not_conjunction_simplification.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/optimizer/rule.hpp"

namespace duckdb {

// Applies De Morgan's law: NOT(a AND b) -> (NOT a) OR (NOT b), NOT(a OR b) -> (NOT a) AND (NOT b)
class NotConjunctionSimplificationRule : public Rule {
public:
	explicit NotConjunctionSimplificationRule(ExpressionRewriter &rewriter);

	ExpressionPtr Apply(LogicalOperator &op, const vector<reference<const ExpressionPtr>> &bindings,
	                    bool is_root) override;
};

} // namespace duckdb

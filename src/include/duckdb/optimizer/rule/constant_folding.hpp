//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/rule/constant_folding.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/optimizer/rule.hpp"

namespace duckdb {

// Fold any constant scalar expressions into a single constant (i.e. [2 + 2] => [4], [2 = 2] => [True], etc...)
class ConstantFoldingRule : public Rule {
public:
	explicit ConstantFoldingRule(ExpressionRewriter &rewriter);

	static ExpressionPtr TryFold(ClientContext &context, const ExpressionPtr &expr);

	ExpressionPtr Apply(LogicalOperator &op, const vector<reference<const ExpressionPtr>> &bindings,
	                    bool is_root) override;
};

} // namespace duckdb

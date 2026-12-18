#pragma once

#include "duckdb/optimizer/rule.hpp"

namespace duckdb {

class LeastGreatestSimplificationRule : public Rule {
public:
	explicit LeastGreatestSimplificationRule(ExpressionRewriter &rewriter);

	ExpressionPtr Apply(LogicalOperator &op, const vector<reference<const ExpressionPtr>> &bindings,
	                    bool is_root) override;
};

} // namespace duckdb

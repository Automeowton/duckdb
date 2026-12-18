#pragma once
#include "duckdb/optimizer/rule.hpp"

namespace duckdb {

class ContainsToInClauseRule : public Rule {
public:
	explicit ContainsToInClauseRule(ExpressionRewriter &rewriter);
	ExpressionPtr Apply(LogicalOperator &op, vector<reference<Expression>> &bindings, bool &changes_made,
	                    bool is_root) override;
};

} // namespace duckdb

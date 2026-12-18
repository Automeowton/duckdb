//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/rule/distinct_aggregate_optimizer.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/optimizer/rule.hpp"
#include "duckdb/parser/expression_map.hpp"

namespace duckdb {

class DistinctAggregateOptimizer : public Rule {
public:
	explicit DistinctAggregateOptimizer(ExpressionRewriter &rewriter);

	static ExpressionPtr Apply(ClientContext &context, BoundAggregateExpression &aggr, bool &changes_made);
	ExpressionPtr Apply(LogicalOperator &op, vector<reference<Expression>> &bindings, bool &changes_made,
	                    bool is_root) override;
};

class DistinctWindowedOptimizer : public Rule {
public:
	explicit DistinctWindowedOptimizer(ExpressionRewriter &rewriter);

	static ExpressionPtr Apply(ClientContext &context, BoundWindowExpression &wexpr, bool &changes_made);
	ExpressionPtr Apply(LogicalOperator &op, vector<reference<Expression>> &bindings, bool &changes_made,
	                    bool is_root) override;
};

} // namespace duckdb

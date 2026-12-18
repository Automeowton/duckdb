//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/rule/ordered_aggregate_optimizer.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/optimizer/rule.hpp"
#include "duckdb/parser/expression_map.hpp"
#include "duckdb/parser/group_by_node.hpp"

namespace duckdb {

class OrderedAggregateOptimizer : public Rule {
public:
	explicit OrderedAggregateOptimizer(ExpressionRewriter &rewriter);

	static ExpressionPtr Apply(ClientContext &context, BoundAggregateExpression &aggr, vector<ExpressionPtr> &groups,
	                           optional_ptr<vector<GroupingSet>> grouping_sets, bool &changes_made);
	ExpressionPtr Apply(LogicalOperator &op, vector<reference<Expression>> &bindings, bool &changes_made,
	                    bool is_root) override;
};

} // namespace duckdb

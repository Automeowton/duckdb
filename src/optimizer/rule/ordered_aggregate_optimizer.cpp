#include "duckdb/optimizer/matcher/expression_matcher.hpp"
#include "duckdb/optimizer/aggregate_rewrite.hpp"
#include "duckdb/optimizer/expression_rewriter.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/optimizer/rule/ordered_aggregate_optimizer.hpp"

namespace duckdb {

//! Whether the ORDER BY of the aggregate can be removed or simplified
static bool HasRedundantOrderBy(const BoundAggregateExpression &aggr, const vector<ExpressionPtr> &groups,
                                optional_ptr<vector<GroupingSet>> grouping_sets) {
	if (aggr.Function().GetOrderDependent() == AggregateOrderDependent::NOT_ORDER_DEPENDENT) {
		return true;
	}
	// simplify a copy of the order nodes, which share their expressions
	auto order_bys = aggr.GetOrderBys()->Copy();
	const auto order_count = order_bys->orders.size();
	order_bys->Simplify(groups, grouping_sets);
	return order_bys->orders.size() != order_count;
}

OrderedAggregateOptimizer::OrderedAggregateOptimizer(ExpressionRewriter &rewriter) : Rule(rewriter) {
	// we match on an OR expression within a LogicalFilter node
	root = make_uniq<ExpressionMatcher>();
	root->expr_class = ExpressionClass::BOUND_AGGREGATE;
}

ExpressionPtr OrderedAggregateOptimizer::Apply(ClientContext &context, BoundAggregateExpression &aggr,
                                               vector<ExpressionPtr> &groups,
                                               optional_ptr<vector<GroupingSet>> grouping_sets, bool &changes_made) {
	if (!aggr.GetOrderBys()) {
		// no ORDER BYs defined
		return nullptr;
	}
	if (aggr.Function().GetOrderDependent() == AggregateOrderDependent::NOT_ORDER_DEPENDENT) {
		// not an order dependent aggregate but we have an ORDER BY clause - remove it
		aggr.GetOrderBysMutable().reset();
		changes_made = true;
		return nullptr;
	}

	// Remove unnecessary ORDER BY clauses and return if nothing remains
	if (aggr.GetOrderBys()->Simplify(groups, grouping_sets)) {
		aggr.GetOrderBysMutable().reset();
		changes_made = true;
		return nullptr;
	}

	AggregateRewriteInput input(context, aggr);
	auto rewrite = TryDirectAggregateRewrite(input);
	changes_made |= rewrite != nullptr;
	return rewrite;
}

ExpressionPtr OrderedAggregateOptimizer::Apply(LogicalOperator &op,
                                               const vector<reference<const ExpressionPtr>> &bindings, bool is_root) {
	auto &aggr = bindings[0].get()->Cast<BoundAggregateExpression>();

	// only apply to LogicalAggregate nodes
	if (op.type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		return nullptr;
	}
	// don't rewrite state-export aggregates - the rewrite would lose the STATE_EXPORT mode
	if (aggr.StateExportMode() == AggregateStateExportMode::STATE_EXPORT) {
		return nullptr;
	}
	if (!aggr.GetOrderBys()) {
		// no ORDER BYs defined
		return nullptr;
	}
	auto &aggregate_op = op.Cast<LogicalAggregate>();
	if (!HasRedundantOrderBy(aggr, aggregate_op.groups, aggregate_op.grouping_sets)) {
		// the ORDER BY stays as it is: only a direct rewrite replaces the aggregate
		AggregateRewriteInput input(rewriter.context, aggr);
		return TryDirectAggregateRewrite(input);
	}
	auto result = aggr.Copy();
	bool changes_made = false;
	auto rewrite = Apply(rewriter.context, result->Cast<BoundAggregateExpression>(), aggregate_op.groups,
	                     aggregate_op.grouping_sets, changes_made);
	if (rewrite) {
		return rewrite;
	}
	return std::move(result);
}

} // namespace duckdb

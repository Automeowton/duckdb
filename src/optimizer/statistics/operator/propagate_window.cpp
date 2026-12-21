#include "duckdb/optimizer/statistics_propagator.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_window_expression.hpp"
#include "duckdb/planner/operator/logical_window.hpp"
#include "duckdb/function/aggregate_function.hpp"
#include "duckdb/storage/statistics/base_statistics.hpp"

namespace duckdb {

unique_ptr<NodeStatistics> StatisticsPropagator::PropagateStatistics(LogicalWindow &window,
                                                                     unique_ptr<LogicalOperator> &node_ptr) {
	// first propagate to the child
	node_stats = PropagateStatistics(window.children[0]);

	// then propagate to each of the order expressions
	for (auto &window_expr : window.expressions) {
		auto &over_expr = window_expr.write().Cast<BoundWindowExpression>();
		// statistics can be propagated more than once: replace the statistics of an earlier run
		vector<unique_ptr<BaseStatistics>> partition_stats;
		for (auto &expr : over_expr.PartitionsMutable()) {
			partition_stats.push_back(PropagateExpression(expr));
		}
		for (auto &bound_order : over_expr.OrderByMutable()) {
			auto order_stats = PropagateExpression(bound_order.expression);
			if (ChangesPlan()) {
				bound_order.stats = std::move(order_stats);
			}
		}
		vector<unique_ptr<BaseStatistics>> expr_stats;
		expr_stats.push_back(over_expr.StartExpr() ? PropagateExpression(over_expr.StartExprMutable()) : nullptr);
		expr_stats.push_back(over_expr.EndExpr() ? PropagateExpression(over_expr.EndExprMutable()) : nullptr);
		for (auto &bound_order : over_expr.ArgOrdersMutable()) {
			auto order_stats = PropagateExpression(bound_order.expression);
			if (ChangesPlan()) {
				bound_order.stats = std::move(order_stats);
			}
		}
		if (ChangesPlan()) {
			over_expr.PartitionsStatsMutable() = std::move(partition_stats);
			over_expr.ExprStatsMutable() = std::move(expr_stats);
		}

		// Aggregate window functions need their statistics callback invoked so that
		// stats-dependent aggregates such as bitstring_agg receive their required statistics.
		if (over_expr.AggregateFunction()) {
			auto &agg_children = over_expr.GetChildrenMutable();
			vector<BaseStatistics> child_stats;
			child_stats.reserve(agg_children.size());
			for (auto &child : agg_children) {
				auto stat = PropagateExpression(child);
				if (!stat) {
					child_stats.push_back(BaseStatistics::CreateUnknown(child->GetReturnType()));
				} else {
					child_stats.push_back(stat->Copy());
				}
			}
			auto &aggregate = *over_expr.AggregateFunctionMutable();
			if (ChangesPlan() && aggregate.HasStatsOptimizeCallback()) {
				// The callbacks take a BoundAggregateExpression; a window aggregate has none, so
				// synthesise one over the same function, children and bind data. The optimize callback may
				// replace all of them (count becomes count_star and drops its children), so write them back.
				ExpressionPtr synthetic = make_uniq<BoundAggregateExpression>(
				    aggregate, std::move(agg_children), nullptr, over_expr.BindInfo(),
				    over_expr.Distinct() ? AggregateType::DISTINCT : AggregateType::NON_DISTINCT);
				PropagateAggregate(synthetic, child_stats);
				auto &optimized = synthetic.write().Cast<BoundAggregateExpression>();
				agg_children = std::move(optimized.GetChildrenMutable());
				aggregate = optimized.Function();
				over_expr.BindInfoMutable() = optimized.BindInfo();
			}
		}
	}
	return std::move(node_stats);
}

} // namespace duckdb

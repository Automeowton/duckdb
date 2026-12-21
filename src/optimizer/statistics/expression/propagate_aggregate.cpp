#include "duckdb/optimizer/statistics_propagator.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"

namespace duckdb {

unique_ptr<BaseStatistics> StatisticsPropagator::PropagateExpression(BoundAggregateExpression &aggr,
                                                                     ExpressionPtr &expr_ptr) {
	if (aggr.GetFilter()) {
		// a filter that is true for every row is no filter
		auto &filter = aggr.GetFilterMutable();
		auto filter_stats = PropagateExpression(filter);
		if (filter_stats && filter_stats->GetType().id() == LogicalTypeId::BOOLEAN && !filter_stats->CanHaveNull() &&
		    filter_stats->GetStatsType() == StatisticsType::NUMERIC_STATS && NumericStats::HasMinMax(*filter_stats) &&
		    BooleanValue::Get(NumericStats::Min(*filter_stats)) && ChangesPlan()) {
			filter.reset();
			// the columns that only the filter read can be pruned from the scan
			removed_expressions = true;
		}
	}
	vector<BaseStatistics> stats;
	stats.reserve(aggr.GetChildren().size());
	for (auto &child : aggr.GetChildrenMutable()) {
		auto stat = PropagateExpression(child);
		if (!stat) {
			stats.push_back(BaseStatistics::CreateUnknown(child->GetReturnType()));
		} else {
			stats.push_back(stat->Copy());
		}
	}
	return PropagateAggregate(expr_ptr, stats);
}

unique_ptr<BaseStatistics> StatisticsPropagator::PropagateAggregate(ExpressionPtr &expr_ptr,
                                                                    const vector<BaseStatistics> &stats) {
	auto &aggr = expr_ptr->Cast<BoundAggregateExpression>();
	auto &function = aggr.Function();
	unique_ptr<BaseStatistics> result;
	if (function.HasStatsPropagateCallback()) {
		AggregateStatisticsInput input(aggr, stats, node_stats.get());
		result = function.GetStatsPropagateCallback()(context, input);
	}
	if (ChangesPlan() && function.HasStatsOptimizeCallback()) {
		AggregateStatsOptimizeInput input(expr_ptr, stats, node_stats.get());
		const idx_t child_count = aggr.GetChildren().size();
		auto replacement = function.GetStatsOptimizeCallback()(context, input);
		if (replacement) {
			// the replacement produces the same values, so the statistics hold for it
			D_ASSERT(replacement->GetReturnType() == aggr.GetReturnType());
			// the columns that only a removed argument read can be pruned from the scan
			removed_expressions |= replacement->GetChildren().size() < child_count;
			expr_ptr = std::move(replacement);
		}
	}
	return result;
}

} // namespace duckdb

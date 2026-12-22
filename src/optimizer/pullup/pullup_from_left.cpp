#include "duckdb/optimizer/filter_pullup.hpp"
#include "duckdb/optimizer/filter_combiner.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_join.hpp"

namespace duckdb {

LogicalOperatorPtr FilterPullup::PullupFromLeft(LogicalOperatorPtr op) {
	D_ASSERT(op->type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN ||
	         op->type == LogicalOperatorType::LOGICAL_ASOF_JOIN || op->type == LogicalOperatorType::LOGICAL_ANY_JOIN ||
	         op->type == LogicalOperatorType::LOGICAL_EXCEPT || op->type == LogicalOperatorType::LOGICAL_INTERSECT ||
	         op->type == LogicalOperatorType::LOGICAL_DELIM_JOIN);

	FilterPullup left_pullup(context, true);
	FilterPullup right_pullup(context, false);

	op.write().children[0] = left_pullup.Rewrite(std::move(op.write().children[0]));
	op.write().children[1] = right_pullup.Rewrite(std::move(op.write().children[1]));

	vector<ExpressionPtr> constraints;
	for (auto &filter : left_pullup.filters_expr_pullup) {
		if (FilterCombiner::CanCopyFilter(*filter)) {
			constraints.push_back(filter);
		}
	}
	op.write().children[0] = GeneratePullupFilter(std::move(op.write().children[0]), left_pullup.filters_expr_pullup);
	return ReturnConstraints(std::move(op), std::move(constraints));
}

} // namespace duckdb

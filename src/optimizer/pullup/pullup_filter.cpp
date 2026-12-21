#include "duckdb/optimizer/filter_pullup.hpp"
#include "duckdb/planner/expression/legacy_bound_between_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"

namespace duckdb {

LogicalOperatorPtr FilterPullup::PullupFilter(LogicalOperatorPtr op) {
	D_ASSERT(op->type == LogicalOperatorType::LOGICAL_FILTER);

	auto &filter = op->Cast<LogicalFilter>();
	if (can_pullup && !filter.HasProjectionMap()) {
		for (auto &expression : filter.expressions) {
			if (expression->CanThrow() || expression->IsVolatile()) {
				return FinishPullup(std::move(op));
			}
		}
		LogicalOperatorPtr child = std::move(op.write().children[0]);
		child = Rewrite(std::move(child));
		// moving filter's expressions
		for (idx_t i = 0; i < op->expressions.size(); ++i) {
			filters_expr_pullup.push_back(std::move(op.write().expressions[i]));
		}
		return child;
	}
	op.write().children[0] = Rewrite(std::move(op.write().children[0]));
	return op;
}

} // namespace duckdb

#include "duckdb/optimizer/rule/distinct_aggregate_optimizer.hpp"
#include "duckdb/optimizer/expression_rewriter.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_window_expression.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"

namespace duckdb {

//! Whether the aggregate has a DISTINCT modifier that does not affect its result
static bool HasRedundantDistinct(const BoundAggregateExpression &aggr) {
	if (!aggr.IsDistinct()) {
		// no DISTINCT defined
		return false;
	}
	return aggr.Function().GetDistinctDependent() == AggregateDistinctDependent::NOT_DISTINCT_DEPENDENT;
}

//! Whether the windowed aggregate has a DISTINCT modifier that does not affect its result
static bool HasRedundantDistinct(const BoundWindowExpression &wexpr) {
	if (!wexpr.Distinct()) {
		// no DISTINCT defined
		return false;
	}
	if (!wexpr.AggregateFunction()) {
		// not an aggregate
		return false;
	}
	return wexpr.AggregateFunction()->GetDistinctDependent() == AggregateDistinctDependent::NOT_DISTINCT_DEPENDENT;
}

DistinctAggregateOptimizer::DistinctAggregateOptimizer(ExpressionRewriter &rewriter) : Rule(rewriter) {
	root = make_uniq<ExpressionMatcher>();
	root->expr_class = ExpressionClass::BOUND_AGGREGATE;
}

ExpressionPtr DistinctAggregateOptimizer::Apply(ClientContext &context, BoundAggregateExpression &aggr,
                                                bool &changes_made) {
	if (HasRedundantDistinct(aggr)) {
		// not a distinct-sensitive aggregate but we have an DISTINCT modifier - remove it
		aggr.GetAggregateTypeMutable() = AggregateType::NON_DISTINCT;
		changes_made = true;
	}
	return nullptr;
}

ExpressionPtr DistinctAggregateOptimizer::Apply(LogicalOperator &op,
                                                const vector<reference<const ExpressionPtr>> &bindings, bool is_root) {
	auto &aggr = bindings[0].get()->Cast<BoundAggregateExpression>();
	if (!HasRedundantDistinct(aggr)) {
		return nullptr;
	}
	auto result = aggr.Copy();
	bool changes_made = false;
	Apply(rewriter.context, result->Cast<BoundAggregateExpression>(), changes_made);
	return std::move(result);
}

DistinctWindowedOptimizer::DistinctWindowedOptimizer(ExpressionRewriter &rewriter) : Rule(rewriter) {
	root = make_uniq<ExpressionMatcher>();
	root->expr_class = ExpressionClass::BOUND_WINDOW;
}

ExpressionPtr DistinctWindowedOptimizer::Apply(ClientContext &context, BoundWindowExpression &wexpr,
                                               bool &changes_made) {
	if (HasRedundantDistinct(wexpr)) {
		// not a distinct-sensitive aggregate but we have an DISTINCT modifier - remove it
		wexpr.DistinctMutable() = false;
		changes_made = true;
	}
	return nullptr;
}

ExpressionPtr DistinctWindowedOptimizer::Apply(LogicalOperator &op,
                                               const vector<reference<const ExpressionPtr>> &bindings, bool is_root) {
	auto &wexpr = bindings[0].get()->Cast<BoundWindowExpression>();
	if (!HasRedundantDistinct(wexpr)) {
		return nullptr;
	}
	auto result = wexpr.Copy();
	bool changes_made = false;
	Apply(rewriter.context, result->Cast<BoundWindowExpression>(), changes_made);
	return std::move(result);
}

} // namespace duckdb

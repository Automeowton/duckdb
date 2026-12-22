//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/filter_pullup.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/unordered_set.hpp"
#include "duckdb/planner/logical_operator.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/common/vector.hpp"

namespace duckdb {
class ClientContext;

class FilterPullup {
public:
	//! The context is needed for the collations an EXCEPT / INTERSECT compares its columns with
	explicit FilterPullup(optional_ptr<ClientContext> context = nullptr, bool pullup = false)
	    : context(context), can_pullup(pullup) {
	}

	//! Perform filter pullup
	LogicalOperatorPtr Rewrite(LogicalOperatorPtr op);

private:
	optional_ptr<ClientContext> context;
	vector<ExpressionPtr> filters_expr_pullup;

	// only pull up filters when there is a fork
	bool can_pullup = false;

private:
	// Generate logical filters pulled up
	LogicalOperatorPtr GeneratePullupFilter(LogicalOperatorPtr child, vector<ExpressionPtr> &expressions);

	//! Pull up a LogicalFilter op
	LogicalOperatorPtr PullupFilter(LogicalOperatorPtr op);
	//! Pull up filter in a LogicalProjection op
	LogicalOperatorPtr PullupProjection(LogicalOperatorPtr op);
	//! Pull up filter in a LogicalCrossProduct op
	LogicalOperatorPtr PullupCrossProduct(LogicalOperatorPtr op);
	//! Pullup a filter in a LogicalJoin
	LogicalOperatorPtr PullupJoin(LogicalOperatorPtr op);
	//! Pullup filter in a left join
	LogicalOperatorPtr PullupFromLeft(LogicalOperatorPtr op);
	//! Pullup filter in a semi join, with the filters on the left that the filters on the right imply
	LogicalOperatorPtr PullupSemiJoin(LogicalOperatorPtr op);
	//! Pullup filter in an inner join
	LogicalOperatorPtr PullupInnerJoin(LogicalOperatorPtr op);
	//! Pullup the filters on the partitions of a window
	LogicalOperatorPtr PullupWindow(LogicalOperatorPtr op);
	//! Derive key constraints, retaining the original filters below the operator.
	LogicalOperatorPtr PullupAggregate(LogicalOperatorPtr op);
	LogicalOperatorPtr PullupUnion(LogicalOperatorPtr op);
	LogicalOperatorPtr ReturnConstraints(LogicalOperatorPtr op, vector<ExpressionPtr> constraints);
	//! Pullup filter in LogicalIntersect or LogicalExcept op
	LogicalOperatorPtr PullupSetOperation(LogicalOperatorPtr op);
	//! Pullup filter in both sides of a join
	LogicalOperatorPtr PullupBothSide(LogicalOperatorPtr op);

	//! Finish pull up at this operator
	LogicalOperatorPtr FinishPullup(LogicalOperatorPtr op);
}; // end FilterPullup

} // namespace duckdb

//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/scalar_fn_pushdown.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once
#include "duckdb/optimizer/type_pushdown.hpp"
#include "duckdb/planner/logical_operator_ptr.hpp"

namespace duckdb {

/**
 * Collect fn(col) expressions i.e. expressions where a single function (not
 * a function chain) wraps a single bound column. If "col" is used without
 * function application in "plan", record in "analyses.conflicts"
 */
struct ScalarFnCollect final : LogicalOperatorVisitor {
	Analyses &analyses;
	const Projections &projections;

	ScalarFnCollect(Analyses &analyses, const Projections &projections);
	void VisitOperator(LogicalOperator &op) override;
	void VisitExpression(ExpressionPtr *expression) override;
	void VisitExpression(const BoundColumnRefExpression &expr) override;
	//! Records a function over a column: returns whether the expression is one
	bool CollectFunction(const BoundFunctionExpression &expr);
};

/*
 * For "col" in columns collected by ScalarFnCollect, replace fn(col) to "col"
 * if "col" doesn't have conflicting usage. Update return types for bound
 * columns and logical projections referencing this column.
 */
struct ScalarFnReplace final : LogicalOperatorVisitor {
	Analyses &analyses;
	const Projections &projections;

	ScalarFnReplace(Analyses &analyses, const Projections &aliases);
	ExpressionPtr VisitReplace(const BoundColumnRefExpression &expr) override;
	ExpressionPtr VisitReplace(const BoundFunctionExpression &expr) override;
};

class ScalarFnPushdown {
public:
	explicit inline ScalarFnPushdown(ClientContext &context) : context(context) {
	}
	LogicalOperatorPtr Optimize(LogicalOperatorPtr op) {
		return PushdownOptimize<ScalarFnCollect, ScalarFnReplace>(context, std::move(op));
	}

private:
	ClientContext &context;
};
} // namespace duckdb

//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/grouping_sets_optimizer.hpp
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/planner/column_binding_map.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/logical_operator_ptr.hpp"

namespace duckdb {
class Optimizer;

//! The GroupingSetsOptimizer rewrites aggregates over multiple grouping sets (ROLLUP/CUBE/GROUPING SETS) into
//! explicit aggregate branches. Compatible aggregates use a cascade that combines exported states; other aggregates
//! use one branch per grouping set over a shared materialized input.
class GroupingSetsOptimizer : public LogicalOperatorVisitor {
public:
	explicit GroupingSetsOptimizer(Optimizer &optimizer, bool mandatory_aggregate_lowering = false);

	void VisitOperator(LogicalOperatorPtr &op) override;

private:
	bool TryRewriteGroupingSets(LogicalOperatorPtr &op);
	bool TryExpandGroupingSets(LogicalOperatorPtr &op);
	ExpressionPtr VisitReplace(const BoundColumnRefExpression &expr) override;

private:
	Optimizer &optimizer;
	bool mandatory_aggregate_lowering;
	column_binding_map_t<ColumnBinding> replacement_map;
};
} // namespace duckdb

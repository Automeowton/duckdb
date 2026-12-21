//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/aggregate_reuse.hpp
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/planner/column_binding_map.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/logical_operator_ptr.hpp"

namespace duckdb {

class LogicalMaterializedCTE;
class Optimizer;

//! Reuses grouped aggregate work already available through SEMI joins or materialized CTEs.
class AggregateReuseOptimizer : public LogicalOperatorVisitor {
public:
	explicit AggregateReuseOptimizer(Optimizer &optimizer);

	void CollectCTEs(LogicalOperator &op);
	void VisitOperator(LogicalOperatorPtr &op) override;

private:
	ExpressionPtr VisitReplace(const BoundColumnRefExpression &expression) override;
	bool TryReuseSemiAggregate(LogicalOperatorPtr &op);
	bool TryReuseMaterializedAggregate(LogicalOperatorPtr &op);

private:
	Optimizer &optimizer;
	column_binding_map_t<ColumnBinding> replacement_map;
	unordered_map<idx_t, reference<LogicalMaterializedCTE>> cte_definitions;
};

} // namespace duckdb

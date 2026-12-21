//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/count_window_elimination.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/optimizer/optimizer.hpp"

#include "duckdb/optimizer/column_binding_replacer.hpp"
#include "duckdb/planner/bound_parameter_map.hpp"
#include "duckdb/planner/logical_operator_ptr.hpp"

namespace duckdb {

class WindowSelfJoinOptimizer {
public:
	static bool CanOptimize(const LogicalOperator &op);

	explicit WindowSelfJoinOptimizer(Optimizer &optimizer);

	LogicalOperatorPtr Optimize(LogicalOperatorPtr op);

private:
	bool CanOptimize(const BoundWindowExpression &w_expr, const BoundWindowExpression &w_expr0) const;
	LogicalOperatorPtr OptimizeInternal(LogicalOperatorPtr op, ColumnBindingReplacer &replacer);

	Optimizer &optimizer;
	//! The parameters of the enclosing PREPARE, which copied parameter expressions must keep pointing to
	optional_ptr<bound_parameter_map_t> parameter_data;
};

} // namespace duckdb

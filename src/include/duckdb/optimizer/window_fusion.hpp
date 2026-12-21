//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/window_fusion.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/planner/column_binding_map.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/storage/statistics/base_statistics.hpp"
#include "duckdb/planner/logical_operator_ptr.hpp"

namespace duckdb {

class ClientContext;

class WindowFusion : public LogicalOperatorVisitor {
public:
	WindowFusion(ClientContext &client, optional_ptr<column_binding_map_t<unique_ptr<BaseStatistics>>> stats);

	LogicalOperatorPtr Optimize(LogicalOperatorPtr op);

	optional_idx CanOptimize(LogicalOperator &op) const;

private:
	LogicalOperatorPtr OptimizeInternal(LogicalOperatorPtr op);
	bool IsCompatible(const BoundWindowExpression &wexpr0, const Expression &expr,
	                  const BoundWindowExpression &longest) const;

	ClientContext &client;
	optional_ptr<column_binding_map_t<unique_ptr<BaseStatistics>>> stats;
};

} // namespace duckdb

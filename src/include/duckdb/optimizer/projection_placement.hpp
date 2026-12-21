//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/projection_placement.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/planner/column_binding_map.hpp"
#include "duckdb/planner/logical_operator_ptr.hpp"

namespace duckdb {

class BaseStatistics;
class LogicalOperator;
class Optimizer;

class ProjectionPlacementOptimizer {
public:
	ProjectionPlacementOptimizer(Optimizer &optimizer,
	                             column_binding_map_t<unique_ptr<BaseStatistics>> &statistics_map);

	void Optimize(LogicalOperatorPtr &plan);

private:
	Optimizer &optimizer;
	column_binding_map_t<unique_ptr<BaseStatistics>> &statistics_map;
};

} // namespace duckdb

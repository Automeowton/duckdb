//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/window_join_pushdown.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/planner/logical_operator.hpp"

namespace duckdb {

class WindowJoinPushdown {
public:
	static bool CanOptimize(const LogicalOperator &op);

public:
	LogicalOperatorPtr Optimize(LogicalOperatorPtr op);

private:
	LogicalOperatorPtr OptimizeInternal(LogicalOperatorPtr op);
};

} // namespace duckdb

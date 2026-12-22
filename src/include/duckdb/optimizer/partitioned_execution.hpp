//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/partitioned_execution.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/planner/logical_operator.hpp"

namespace duckdb {

class Optimizer;

class PartitionedExecution {
public:
	PartitionedExecution(Optimizer &optimizer, LogicalOperatorPtr &root);

public:
	void Optimize(LogicalOperatorPtr &op);

private:
	Optimizer &optimizer;
	LogicalOperatorPtr &root;
	const idx_t num_threads;
};

} // namespace duckdb

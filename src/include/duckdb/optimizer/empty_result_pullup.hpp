//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/deliminator.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/optimizer/column_binding_replacer.hpp"
#include "duckdb/planner/logical_operator_ptr.hpp"

namespace duckdb {

//! The EmptyResultPullup Optimizer traverses the logical operator tree and Pulls up empty operators when possible
class EmptyResultPullup : LogicalOperatorVisitor {
public:
	EmptyResultPullup() {
	}

	LogicalOperatorPtr Optimize(LogicalOperatorPtr op);

private:
	LogicalOperatorPtr PullUpEmptyJoinChildren(LogicalOperatorPtr op);
};

} // namespace duckdb

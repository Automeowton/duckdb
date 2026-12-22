//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/row_number_rewriter.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once
#include "duckdb/common/unique_ptr.hpp"
#include "duckdb/planner/logical_operator.hpp"
#include "duckdb/optimizer/column_binding_replacer.hpp"

namespace duckdb {

class Optimizer;

class RowNumberRewriter {
public:
	LogicalOperatorPtr Optimize(LogicalOperatorPtr op);

private:
	LogicalOperatorPtr RewritePlan(LogicalOperatorPtr op, BindingReplacementGraph &replacements);
	bool CanOptimize(LogicalOperator &op);
	LogicalOperatorPtr RewriteGet(LogicalOperatorPtr op, BindingReplacementGraph &replacements);
};

} // namespace duckdb

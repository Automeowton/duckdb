//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/constant_or_null_simplification.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/planner/logical_operator.hpp"

namespace duckdb {
class ClientContext;
class NotNullExpressionAnalyzer;

class ConstantOrNullSimplification {
public:
	explicit ConstantOrNullSimplification(ClientContext &context);

	LogicalOperatorPtr Optimize(LogicalOperatorPtr op);

private:
	void OptimizeInternal(LogicalOperatorPtr &op, bool plan_has_side_effects, NotNullExpressionAnalyzer &analyzer);
	ExpressionPtr SimplifyExpression(LogicalOperator &input, ExpressionPtr expr, NotNullExpressionAnalyzer &analyzer,
	                                 bool allow_folding);
	void OptimizeFilter(LogicalOperatorPtr &op, bool plan_has_side_effects, NotNullExpressionAnalyzer &analyzer);

private:
	ClientContext &context;
};

} // namespace duckdb

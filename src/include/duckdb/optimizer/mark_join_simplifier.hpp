//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/mark_join_simplifier.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/planner/logical_operator.hpp"

namespace duckdb {

class BindingReplacementGraph;
class NotNullExpressionAnalyzer;
class Optimizer;

//! Convert filtered MARK joins while preserving their output schema.
class MarkJoinSimplifier {
public:
	explicit MarkJoinSimplifier(Optimizer &optimizer);
	void OptimizeConstantInput(LogicalOperatorPtr &plan);
	void Optimize(LogicalOperatorPtr &plan);

private:
	class RewriteState;
	bool TrySimplifyConstantInput(LogicalOperatorPtr &op, BindingReplacementGraph &replacements);
	bool TrySimplify(LogicalOperatorPtr &op, NotNullExpressionAnalyzer &nullability,
	                 BindingReplacementGraph &replacements);

	bool TrySimplifyDisjunction(LogicalOperatorPtr &op, NotNullExpressionAnalyzer &nullability,
	                            const vector<reference<LogicalOperator>> &ancestors,
	                            BindingReplacementGraph &replacements);

private:
	Optimizer &optimizer;
};

} // namespace duckdb

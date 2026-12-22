//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/duplicate_eliminated_domain_optimizer.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/optimizer/column_binding_replacer.hpp"
#include "duckdb/optimizer/duplicate_eliminated_domain/domain_analysis.hpp"
#include "duckdb/planner/logical_operator_ptr.hpp"

namespace duckdb {
class Optimizer;
class LogicalAggregate;
class LogicalMaterializedCTE;

//! Choose key domains and result recovery for aggregate and existence consumers.
class DuplicateEliminatedDomainOptimizer : public LayoutPreservingRewriter {
public:
	explicit DuplicateEliminatedDomainOptimizer(Optimizer &optimizer);

public:
	void Optimize(LogicalOperatorPtr &op);

private:
	bool OptimizeConsumer(LogicalOperatorPtr &op, BindingReplacementGraph &replacements);
	bool TryOptimizeExistence(LogicalOperatorPtr &op);
	bool EnterOperator(LogicalOperator &op) override;
	void EnterChild(LogicalOperator &op, idx_t child_index) override;
	void RewriteOperator(LogicalOperatorPtr &op, BindingReplacementGraph &replacements) override;
	bool TryOptimizeDomain(LogicalOperatorPtr &op, idx_t aggregate_side, idx_t condition_index,
	                       BindingReplacementGraph &replacements);
	bool TryOptimizeRuntimeDomain(LogicalOperatorPtr &op, LogicalAggregate &aggregate, idx_t aggregate_side,
	                              idx_t demand_index, ExpressionType comparison, BindingReplacementGraph &replacements);
	bool TryPullUpOuterDomainJoin(LogicalOperatorPtr &op, BindingReplacementGraph &replacements);

private:
	Optimizer &optimizer;
	DomainAnalysis analysis;
};
} // namespace duckdb

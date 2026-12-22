//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/logical_operator_deep_copy.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/common.hpp"
#include "duckdb/planner/bound_tokens.hpp"
#include "duckdb/planner/logical_tokens.hpp"

#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/bound_parameter_map.hpp"
#include "duckdb/planner/logical_operator_ptr.hpp"

namespace duckdb {

//! Copies a part of a logical plan so that the copy can be used in the same plan as the original: the copy
//! gets new table indexes. The map from the original table indexes to the new ones is used by the
//! TableBindingReplacer to correct all column accesses.
//! The copy shares with the original what the new table indexes do not change, such as the expressions that
//! do not refer to a column. Scans are bound again.
class LogicalOperatorDeepCopy {
public:
	LogicalOperatorDeepCopy(Binder &binder, optional_ptr<bound_parameter_map_t> parameter_data);

	LogicalOperatorPtr DeepCopy(const LogicalOperatorPtr &op);

private:
	//! Makes the operator in the slot, and everything below it, a copy that has new table indexes
	void CopyOperator(LogicalOperatorPtr &op, bool is_copy);
	//! Gives the operator new table indexes
	void ReplaceTableIndexes(LogicalOperator &op);

private:
	// Single-field version
	template <typename T>
	void ReplaceTableIndex(LogicalOperator &op);
	// Multi-field version
	template <typename T>
	void ReplaceTableIndexMulti(LogicalOperator &op);

private:
	Binder &binder;
	std::unordered_map<TableIndex, TableIndex> table_idx_replacements;
	optional_ptr<bound_parameter_map_t> parameter_data;
};

//! The TableBindingReplacer updates table bindings, utility for optimizers
class TableBindingReplacer : LogicalOperatorVisitor {
public:
	TableBindingReplacer(unordered_map<TableIndex, TableIndex> &table_idx_replacements,
	                     optional_ptr<bound_parameter_map_t> parameter_data);

public:
	//! Update each operator of the plan
	void VisitOperator(LogicalOperator &op) override;
	//! Visit an expression and update its column bindings
	void VisitExpression(ExpressionPtr *expression) override;

public:
	//! Contains all bindings that need to be updated
	const unordered_map<TableIndex, TableIndex> &table_idx_replacements;
	optional_ptr<bound_parameter_map_t> parameter_data;
};
} // namespace duckdb

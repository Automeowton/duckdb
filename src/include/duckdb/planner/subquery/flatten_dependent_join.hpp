//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/subquery/flatten_dependent_join.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/reference_map.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/optimizer/column_binding_replacer.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/column_binding_map.hpp"
#include "duckdb/planner/logical_operator.hpp"
#include "duckdb/planner/subquery/rewrite_correlated_expressions.hpp"

namespace duckdb {

class LogicalAggregate;
class LogicalComparisonJoin;
class LogicalCTERef;
class LogicalDependentJoin;
class LogicalExpressionGet;
class LogicalJoin;

//! The FlattenDependentJoins class is responsible for pushing the dependent join down into the plan to create a
//! flattened subquery
class FlattenDependentJoins {
public:
	static LogicalOperatorPtr DecorrelateIndependent(Binder &binder, LogicalOperatorPtr plan);

private:
	struct UnnestingState {
		explicit UnnestingState(vector<ColumnBinding> bindings_p) : bindings(std::move(bindings_p)) {
		}

		vector<ColumnBinding> bindings;
		BindingReplacementGraph replacement_graph;
	};
	struct DependentJoinOutput {
		vector<ColumnBinding> left_payload;
		vector<ColumnBinding> right_payload;
	};
	struct SubtreeAccess {
		bool correlated = false;
		bool volatile_expression = false;

		void Merge(const SubtreeAccess &other) {
			correlated = correlated || other.correlated;
			volatile_expression = volatile_expression || other.volatile_expression;
		}
	};

	FlattenDependentJoins(Binder &binder, const CorrelatedColumns &correlated, bool perform_delim = true,
	                      bool any_join = false, optional_ptr<FlattenDependentJoins> parent = nullptr);
	UnnestingState DecorrelateIndependentSubtree(LogicalOperatorPtr &plan, bool propagate_null_values = true);
	vector<ColumnBinding> CreateContiguousState(ColumnBinding base_binding) const;

	UnnestingState DecorrelateSubtree(LogicalOperatorPtr &plan, bool propagate_null_values,
	                                  vector<ColumnBinding> state);
	UnnestingState DecorrelateSubtreeInternal(LogicalOperatorPtr &plan, bool propagate_null_values,
	                                          vector<ColumnBinding> state);
	static void CreateDelimJoinConditions(vector<JoinCondition> &conditions,
	                                      const CorrelatedColumns &correlated_columns,
	                                      const vector<ColumnBinding> &state, bool perform_delim);
	column_binding_map_t<ColumnBinding> GetCurrentBindings(const vector<ColumnBinding> &state) const;
	void RewriteCorrelatedBindings(LogicalOperator &op, const vector<ColumnBinding> &state);
	void InvalidateAccessCache();
	//! Checks whether a subtree must be evaluated in this flattener's active domain.
	bool RequiresDomain(LogicalOperator &op) const;
	//! Checks whether a join's condition operands owned by the given side pin that child to the domain.
	bool JoinOperandRequiresDomain(LogicalOperator &op, idx_t side) const;
	SubtreeAccess GetSubtreeAccess(LogicalOperator &op) const;
	idx_t GetDelimKeyIndex(idx_t index) const;

	//! propagate_null_values: everything above cannot distinguish one row with all-NULL original columns from
	//! no row at all. Must be cleared when descending below any operator that breaks that equivalence.
	UnnestingState PushDownCorrelatedNode(LogicalOperatorPtr &plan, bool propagate_null_values = true);
	UnnestingState PushDownCorrelatedNode(LogicalOperatorPtr &plan, bool propagate_null_values,
	                                      vector<ColumnBinding> state);
	UnnestingState AttachDomainToIndependentSubtree(LogicalOperatorPtr &plan, bool propagate_null_values);
	UnnestingState PushDownCorrelatedNodeInternal(LogicalOperatorPtr &plan, bool propagate_null_values,
	                                              vector<ColumnBinding> state);
	bool VerifyUnnestingState(const LogicalOperator &plan, const UnnestingState &state) const;
	optional_ptr<const ColumnBinding> GetCorrelatedBase(const ColumnBinding &binding) const;
	optional_idx GetCorrelatedIndex(const ColumnBinding &binding) const;
	void MergeCorrelatedAliases(const FlattenDependentJoins &source);
	void AddReplacementAliases(const BindingReplacementGraph &replacements);
	Binder &binder;
	column_binding_map_t<ColumnBinding> correlated_aliases;
	column_binding_map_t<CorrelatedAggregateReplacement> replacement_map;
	const CorrelatedColumns &correlated_columns;
	vector<LogicalType> delim_types;

	bool perform_delim;
	bool any_join;
	optional_ptr<FlattenDependentJoins> parent;
	mutable reference_map_t<LogicalOperator, SubtreeAccess> access_cache;
	void AppendCorrelatedColumns(vector<ExpressionPtr> &expressions, const vector<ColumnBinding> &state,
	                             bool include_names) const;
	void AddDelimColumnsToGroup(LogicalAggregate &aggr, const vector<ColumnBinding> &state) const;
	void AddCorrelatedFirstAggregates(LogicalAggregate &aggr, const vector<ColumnBinding> &state) const;
	vector<optional_idx> GetCTERefCorrelatedPositions(const LogicalCTERef &cteref) const;
	void AddCTERefJoinConditions(LogicalComparisonJoin &join, const LogicalCTERef &cteref,
	                             const vector<optional_idx> &positions, const vector<ColumnBinding> &state) const;
	void AddCorrelatedJoinConditions(LogicalJoin &join, const vector<ColumnBinding> &left_state,
	                                 const vector<ColumnBinding> &right_state) const;
	vector<ColumnBinding> CreateDelimCrossProduct(LogicalOperatorPtr &plan, LogicalOperatorPtr delim_scan,
	                                              vector<ColumnBinding> state) const;
	void PatchAccessingOperators(LogicalOperator &subtree_root, TableIndex table_index,
	                             const CorrelatedColumns &correlated_columns);
	UnnestingState PrepareDependentJoinLeft(LogicalOperatorPtr &plan, bool propagate_null_values,
	                                        vector<ColumnBinding> state);
	UnnestingState PushDownChild(LogicalOperatorPtr &plan, bool propagate_null_values, vector<ColumnBinding> state,
	                             bool rewrite_parent = true, idx_t child_idx = 0);
	UnnestingState FinalizeDependentJoin(LogicalOperatorPtr &plan, UnnestingState outer_state,
	                                     const UnnestingState &right_state, DependentJoinOutput output);
	void MaterializeCorrelatedAggregateRewrites(LogicalDependentJoin &op, UnnestingState &outer_state);
	UnnestingState AttachDelimToIndependentJoinLeft(LogicalOperatorPtr &plan);
	UnnestingState PushDownSingleCorrelatedChild(LogicalOperatorPtr &plan, bool propagate_null_values,
	                                             vector<ColumnBinding> state, bool correlated_left);
	UnnestingState PushDownProjection(LogicalOperatorPtr &plan, bool propagate_null_values,
	                                  vector<ColumnBinding> state);
	UnnestingState PushDownAggregate(LogicalOperatorPtr &plan, bool propagate_null_values, vector<ColumnBinding> state);
	UnnestingState PushDownCrossProduct(LogicalOperatorPtr &plan, bool propagate_null_values,
	                                    vector<ColumnBinding> state);
	UnnestingState PushDownFullOuterJoin(LogicalOperatorPtr &plan, bool propagate_null_values,
	                                     vector<ColumnBinding> state);
	UnnestingState PushDownJoin(LogicalOperatorPtr &plan, bool propagate_null_values, vector<ColumnBinding> state);
	UnnestingState PushDownLimit(LogicalOperatorPtr &plan, bool propagate_null_values, vector<ColumnBinding> state);
	UnnestingState PushDownWindow(LogicalOperatorPtr &plan, bool propagate_null_values, vector<ColumnBinding> state);
	UnnestingState PushDownSetOperation(LogicalOperatorPtr &plan, vector<ColumnBinding> state);
	UnnestingState PushDownExpressionGet(LogicalOperatorPtr &plan, bool propagate_null_values,
	                                     vector<ColumnBinding> state);
	UnnestingState PushDownDML(LogicalOperatorPtr &plan, bool propagate_null_values, vector<ColumnBinding> state);
	UnnestingState PushDownGet(LogicalOperatorPtr &plan, vector<ColumnBinding> state);
	UnnestingState PushDownCTE(LogicalOperatorPtr &plan, bool propagate_null_values, vector<ColumnBinding> state);
	UnnestingState PushDownCTERef(LogicalOperatorPtr &plan);
};

} // namespace duckdb

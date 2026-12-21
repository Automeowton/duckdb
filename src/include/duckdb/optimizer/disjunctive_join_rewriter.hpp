//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/disjunctive_join_rewriter.hpp
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/optimizer/column_binding_replacer.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/logical_operator_ptr.hpp"

namespace duckdb {

struct JoinCondition;

class DisjunctiveJoinRewriter {
public:
	explicit DisjunctiveJoinRewriter(Binder &binder);

	LogicalOperatorPtr Optimize(LogicalOperatorPtr op);

private:
	struct Branch {
		ExpressionPtr left_expr;
		ExpressionPtr right_expr;
		ExpressionType comparison_type;
	};

	struct CTEInfo {
		TableIndex table_index;
		vector<LogicalType> output_types;
		vector<ColumnBinding> original_bindings;
	};

	Binder &binder;

	TableIndex NewTableIndex();

	LogicalOperatorPtr OptimizeInternal(LogicalOperatorPtr op, BindingReplacementGraph &replacements);

	bool ShouldRewrite(const LogicalOperator &join, const unordered_set<TableIndex> &left_tables,
	                   const unordered_set<TableIndex> &right_tables, vector<Branch> &out_branches) const;
	bool FlattenOR(const Expression &expr, const unordered_set<TableIndex> &left_tables,
	               const unordered_set<TableIndex> &right_tables, vector<Branch> &out) const;

	// Main builders for each join type
	LogicalOperatorPtr BuildInnerJoin(const CTEInfo &left_cte, const CTEInfo &right_cte,
	                                  const vector<Branch> &branches);
	LogicalOperatorPtr BuildLeftJoin(const CTEInfo &left_cte, const CTEInfo &right_cte, const vector<Branch> &branches);
	LogicalOperatorPtr BuildRightJoin(const CTEInfo &left_cte, const CTEInfo &right_cte,
	                                  const vector<Branch> &branches);
	LogicalOperatorPtr BuildFullJoin(const CTEInfo &left_cte, const CTEInfo &right_cte, const vector<Branch> &branches);
	LogicalOperatorPtr BuildSemiJoin(const CTEInfo &left_cte, const CTEInfo &right_cte, const vector<Branch> &branches);
	LogicalOperatorPtr BuildAntiJoin(const CTEInfo &left_cte, const CTEInfo &right_cte, const vector<Branch> &branches);

	// Helper builders
	vector<LogicalOperatorPtr> CreateMatchedBranches(const CTEInfo &left_cte, const CTEInfo &right_cte,
	                                                 const vector<Branch> &branches);
	LogicalOperatorPtr CreateBranchJoin(const CTEInfo &left_cte, const CTEInfo &right_cte,
	                                    const vector<Branch> &branches, idx_t branch_idx);
	LogicalOperatorPtr CreateUnmatchedProbeSide(const CTEInfo &probe_cte, const CTEInfo &build_cte,
	                                            const vector<Branch> &branches);
	LogicalOperatorPtr CreateUnmatchedBuildSide(const CTEInfo &left_cte, const CTEInfo &right_cte,
	                                            const vector<Branch> &branches);
	LogicalOperatorPtr CreateAntiJoinChain(const CTEInfo &probe_cte, const CTEInfo &build_cte,
	                                       const vector<Branch> &branches, TableIndex probe_ref_idx);

	LogicalOperatorPtr CreateUnionAll(vector<LogicalOperatorPtr> children, idx_t total_columns);
	LogicalOperatorPtr NormalizeOutput(LogicalOperatorPtr plan, const vector<ColumnBinding> &orig_bindings,
	                                   const vector<LogicalType> &orig_types, const CTEInfo &left_cte,
	                                   const CTEInfo &right_cte, JoinType join_type,
	                                   BindingReplacementGraph &replacements);

	// Expression and Operator utilities
	JoinCondition CreateJoinCondition(const Branch &branch, ColumnBindingReplacer &left_replacer,
	                                  ColumnBindingReplacer &right_replacer);

	LogicalOperatorPtr CreateCTERef(const CTEInfo &cte, TableIndex ref_idx);
	LogicalOperatorPtr CreateProjection(LogicalOperatorPtr child, vector<ExpressionPtr> expressions);
	ExpressionPtr CreateColRef(ColumnBinding binding, const LogicalType &type, Identifier alias = Identifier());
	ExpressionPtr CreateNullExpr(const LogicalType &type);
	vector<ExpressionPtr> CreateColRefs(TableIndex table_index, const vector<LogicalType> &types);
	vector<ExpressionPtr> CreateNullExprs(const vector<LogicalType> &types);

	vector<Branch> SwapBranches(const vector<Branch> &branches);
};

} // namespace duckdb

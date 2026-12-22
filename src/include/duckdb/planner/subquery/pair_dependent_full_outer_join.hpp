//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/subquery/pair_dependent_full_outer_join.hpp
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/unordered_set.hpp"
#include "duckdb/optimizer/column_binding_replacer.hpp"
#include "duckdb/planner/logical_operator_ptr.hpp"

namespace duckdb {

class Binder;

struct PairDependentJoinPlan {
	LogicalOperatorPtr plan;
	BindingReplacementGraph output_replacements;
};

//! Plans the match-domain rewrite for pair-dependent FULL OUTER JOIN predicates.
class PairDependentFullOuterJoinPlanner {
public:
	static PairDependentJoinPlan Plan(Binder &binder, ExpressionPtr condition, LogicalOperatorPtr left,
	                                  LogicalOperatorPtr right, const unordered_set<TableIndex> &left_bindings,
	                                  const unordered_set<TableIndex> &right_bindings);
};

} // namespace duckdb

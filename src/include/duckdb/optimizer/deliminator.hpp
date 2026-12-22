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

struct DelimCandidate;

//! The Deliminator optimizer traverses the logical operator tree and removes any redundant DelimGets/DelimJoins
class Deliminator {
public:
	explicit Deliminator(ClientContext &context);
	//! Perform DelimJoin elimination
	LogicalOperatorPtr Optimize(LogicalOperatorPtr op);

private:
	//! Finds DelimJoins and their corresponding DelimGets
	void FindCandidates(LogicalOperatorPtr &op, vector<DelimCandidate> &candidates);
	void FindJoinWithDelimGet(LogicalOperatorPtr &op, DelimCandidate &candidate, idx_t depth = 0);
	//! Whether the DelimJoin is selective
	bool HasSelection(const LogicalOperator &delim_join);
	//! Remove joins with a DelimGet
	bool RemoveJoinWithDelimGet(LogicalComparisonJoin &delim_join, const idx_t delim_get_count,
	                            LogicalOperatorPtr &join, bool &all_equality_conditions);
	bool RemoveInequalityJoinWithDelimGet(LogicalComparisonJoin &delim_join, const idx_t delim_get_count,
	                                      LogicalOperatorPtr &join,
	                                      const vector<ReplacementBinding> &replacement_bindings);
	void TrySwitchSingleToLeft(LogicalComparisonJoin &delim_join);

private:
	ClientContext &context;
	optional_ptr<LogicalOperator> root;
};

} // namespace duckdb

//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/rule/invoke_inlining.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/optimizer/rule.hpp"

namespace duckdb {

//! Replaces invoke(lambda p0, ..., on: body, a0, ..., an) by the body, with the arguments in place of the parameters
//! and the captured expressions in place of the captures. invoke evaluates each of these once for every row, before
//! the body. In the body they are evaluated where they are referred to, so the invoke stays unless that is the same
class InvokeInliningRule : public Rule {
public:
	explicit InvokeInliningRule(ExpressionRewriter &rewriter);

	unique_ptr<Expression> Apply(LogicalOperator &op, vector<reference<Expression>> &bindings, bool &changes_made,
	                             bool is_root) override;
};

} // namespace duckdb

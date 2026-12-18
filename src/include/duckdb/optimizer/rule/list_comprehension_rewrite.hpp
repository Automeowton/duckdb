//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/rule/list_comprehension_rewrite.hpp
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/optimizer/rule.hpp"

namespace duckdb {

//! Rewrites list comprehensions that use struct_pack for filter/result into list_filter + list_apply
class ListComprehensionRewriteRule : public Rule {
public:
	explicit ListComprehensionRewriteRule(ExpressionRewriter &rewriter);

	ExpressionPtr Apply(LogicalOperator &op, vector<reference<Expression>> &bindings, bool &fixed_point,
	                    bool is_root) override;
};

} // namespace duckdb

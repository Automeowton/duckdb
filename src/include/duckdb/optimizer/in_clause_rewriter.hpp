//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/in_clause_rewriter.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/logical_operator.hpp"
#include "duckdb/common/optional_ptr.hpp"
#include "duckdb/common/in_clause.hpp"

namespace duckdb {
class ClientContext;
class Optimizer;

class InClauseRewriter : public LogicalOperatorVisitor {
public:
	explicit InClauseRewriter(ClientContext &context, Optimizer &optimizer) : context(context), optimizer(optimizer) {
	}

	ClientContext &context;
	Optimizer &optimizer;
	optional_ptr<LogicalOperator> current_op;
	unique_ptr<LogicalOperator> root;

public:
	static bool HasRewritableInClause(const Expression &expr);
	unique_ptr<LogicalOperator> Rewrite(unique_ptr<LogicalOperator> op);
	//! skips error-capture interiors (TRY, has_error) and guarded conjunction/CASE/COALESCE children:
	//! the rewrite would move the probe's evaluation (and its errors) below the operator, outside the
	//! capture or the guard
	void VisitExpression(ExpressionPtr *expression) override;

private:
	//! Visits the children of an IN clause and replaces it by its rewrite
	void VisitInClause(ExpressionPtr *expression);
	//! Returns the rewrite of an IN clause, or nullptr if it stays as it is
	ExpressionPtr RewriteInClause(const BoundOperatorExpression &in_expr, bool rewrite_to_join);
};

} // namespace duckdb

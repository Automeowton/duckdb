//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/logical_operator_visitor.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/common.hpp"
#include "duckdb/common/optional_ptr.hpp"
#include "duckdb/planner/bound_tokens.hpp"
#include "duckdb/planner/column_binding.hpp"
#include "duckdb/planner/logical_tokens.hpp"
#include "duckdb/common/projection_index.hpp"

#include <functional>

namespace duckdb {
//! The LogicalOperatorVisitor is an abstract base class that implements the
//! Visitor pattern on LogicalOperator.
class LogicalOperatorVisitor {
public:
	virtual ~LogicalOperatorVisitor() {
	}

	virtual void VisitOperator(unique_ptr<LogicalOperator> &op);
	virtual void VisitOperator(LogicalOperator &op);
	//! Visit an expression through a pointer that can be written to or replaced. Below a shared expression the
	//! pointer is only valid during the call: the shared expression is copied if the visit changes it
	virtual void VisitExpression(ExpressionPtr *expression);

	static void EnumerateExpressions(LogicalOperator &op, const std::function<void(ExpressionPtr *child)> &callback);
	static void EnumerateExpressions(const LogicalOperator &op,
	                                 const std::function<void(const ExpressionPtr *child)> &callback);
	//! Return the projection map owned by an operator for the given child, if any
	static optional_ptr<vector<ProjectionIndex>> GetProjectionMap(LogicalOperator &op, idx_t child_index);
	//! Preserve the selected binding identities after a child rewrite changes its output layout
	static void RemapProjectionMap(vector<ProjectionIndex> &projection_map,
	                               const vector<ColumnBinding> &child_bindings_before,
	                               const vector<ColumnBinding> &child_bindings_after);

protected:
	//! Visit an expression tree iteratively, skipping replacement expressions.
	void VisitExpressionIteratively(ExpressionPtr *expression);
	//! Apply the replacement callback for one expression, without visiting its children.
	bool VisitExpressionReplacement(ExpressionPtr *expression);
	//! Visit the children of a shared expression iteratively, copying the expressions that change
	void VisitSharedExpressionChildrenIteratively(ExpressionPtr &expression);

	//! Automatically calls the Visit method for LogicalOperator children of the current operator. Can be overloaded to
	//! change this behavior.
	void VisitOperatorChildren(LogicalOperator &op);
	//! Automatically calls the Visit method for Expression children of the current operator. Can be overloaded to
	//! change this behavior.
	void VisitOperatorExpressions(LogicalOperator &op);
	//! Alternatives for VisitOperatorChildren for operators that have a projection map
	void VisitOperatorWithProjectionMapChildren(LogicalOperator &op);
	void VisitChildOfOperatorWithProjectionMap(unique_ptr<LogicalOperator> &child,
	                                           vector<ProjectionIndex> &projection_map);

	// The VisitExpressionChildren method is called at the end of every call to VisitExpression to recursively visit all
	// expressions in an expression tree. It can be overloaded to prevent automatically visiting the entire tree.
	virtual void VisitExpressionChildren(ExpressionPtr *expression);

	virtual ExpressionPtr VisitReplace(const BoundAggregateExpression &expr, ExpressionPtr *expr_ptr);
	virtual ExpressionPtr VisitReplace(const BoundCaseExpression &expr, ExpressionPtr *expr_ptr);
	virtual ExpressionPtr VisitReplace(const BoundColumnRefExpression &expr, ExpressionPtr *expr_ptr);
	virtual ExpressionPtr VisitReplace(const BoundConjunctionExpression &expr, ExpressionPtr *expr_ptr);
	virtual ExpressionPtr VisitReplace(const BoundConstantExpression &expr, ExpressionPtr *expr_ptr);
	virtual ExpressionPtr VisitReplace(const BoundDefaultExpression &expr, ExpressionPtr *expr_ptr);
	virtual ExpressionPtr VisitReplace(const BoundFunctionExpression &expr, ExpressionPtr *expr_ptr);
	virtual ExpressionPtr VisitReplace(const BoundLambdaExpression &expr, ExpressionPtr *expr_ptr);
	virtual ExpressionPtr VisitReplace(const BoundOperatorExpression &expr, ExpressionPtr *expr_ptr);
	virtual ExpressionPtr VisitReplace(const BoundReferenceExpression &expr, ExpressionPtr *expr_ptr);
	virtual ExpressionPtr VisitReplace(const BoundSubqueryExpression &expr, ExpressionPtr *expr_ptr);
	virtual ExpressionPtr VisitReplace(const BoundParameterExpression &expr, ExpressionPtr *expr_ptr);
	virtual ExpressionPtr VisitReplace(const BoundWindowExpression &expr, ExpressionPtr *expr_ptr);
	virtual ExpressionPtr VisitReplace(const BoundUnnestExpression &expr, ExpressionPtr *expr_ptr);
};
} // namespace duckdb

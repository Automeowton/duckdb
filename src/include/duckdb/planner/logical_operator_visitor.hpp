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

	// The hooks below are called for every expression that VisitExpression visits, by the class of the expression.
	// A visitor that writes to an expression overrides VisitExpression(ExpressionPtr *) instead.

	//! Returns the replacement of an expression, or nullptr to keep it: a replacement is not visited
	virtual ExpressionPtr VisitReplace(const BoundAggregateExpression &expr);
	virtual ExpressionPtr VisitReplace(const BoundCaseExpression &expr);
	virtual ExpressionPtr VisitReplace(const BoundColumnRefExpression &expr);
	virtual ExpressionPtr VisitReplace(const BoundConjunctionExpression &expr);
	virtual ExpressionPtr VisitReplace(const BoundConstantExpression &expr);
	virtual ExpressionPtr VisitReplace(const BoundDefaultExpression &expr);
	virtual ExpressionPtr VisitReplace(const BoundFunctionExpression &expr);
	virtual ExpressionPtr VisitReplace(const BoundLambdaExpression &expr);
	virtual ExpressionPtr VisitReplace(const BoundOperatorExpression &expr);
	virtual ExpressionPtr VisitReplace(const BoundReferenceExpression &expr);
	virtual ExpressionPtr VisitReplace(const BoundSubqueryExpression &expr);
	virtual ExpressionPtr VisitReplace(const BoundParameterExpression &expr);
	virtual ExpressionPtr VisitReplace(const BoundWindowExpression &expr);
	virtual ExpressionPtr VisitReplace(const BoundUnnestExpression &expr);

	//! Visits an expression that is not replaced, before its children are visited
	virtual void VisitExpression(const BoundAggregateExpression &expr);
	virtual void VisitExpression(const BoundCaseExpression &expr);
	virtual void VisitExpression(const BoundColumnRefExpression &expr);
	virtual void VisitExpression(const BoundConjunctionExpression &expr);
	virtual void VisitExpression(const BoundConstantExpression &expr);
	virtual void VisitExpression(const BoundDefaultExpression &expr);
	virtual void VisitExpression(const BoundFunctionExpression &expr);
	virtual void VisitExpression(const BoundLambdaExpression &expr);
	virtual void VisitExpression(const BoundOperatorExpression &expr);
	virtual void VisitExpression(const BoundReferenceExpression &expr);
	virtual void VisitExpression(const BoundSubqueryExpression &expr);
	virtual void VisitExpression(const BoundParameterExpression &expr);
	virtual void VisitExpression(const BoundWindowExpression &expr);
	virtual void VisitExpression(const BoundUnnestExpression &expr);

private:
	template <class T>
	ExpressionPtr VisitExpressionOfClass(const Expression &expr);
};
} // namespace duckdb

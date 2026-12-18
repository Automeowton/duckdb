//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/expression_iterator.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/common.hpp"
#include "duckdb/planner/expression.hpp"

#include <functional>

namespace duckdb {

class ExpressionIterator {
public:
	static void EnumerateChildren(const Expression &expression,
	                              const std::function<void(const Expression &child)> &callback);
	static void EnumerateChildren(const Expression &expression,
	                              const std::function<void(const ExpressionPtr &child)> &callback);
	//! Enumerate the pointers that an expression holds to its children
	static void EnumerateChildren(Expression &expression, const std::function<void(ExpressionPtr &child)> &callback);
	//! Enumerate pointers to the children that can be written to or replaced: a shared expression is only copied
	//! when one of its children changes. The pointers are only valid during the callback
	static void EnumerateChildren(ExpressionPtr &expression, const std::function<void(ExpressionPtr &child)> &callback);

	//! Enumerate an expression tree in pre-order
	static void EnumerateExpression(const Expression &expr,
	                                const std::function<void(const Expression &child)> &callback);
	//! Enumerate an expression tree in pre-order, as EnumerateChildren does for the children of an expression
	static void EnumerateExpression(ExpressionPtr &expr, const std::function<void(ExpressionPtr &child)> &callback);

	static void VisitExpressionClass(const Expression &expr, ExpressionClass expr_class,
	                                 const std::function<void(const Expression &child)> &callback);
	static void VisitExpressionClassMutable(ExpressionPtr &expr, ExpressionClass expr_class,
	                                        const std::function<void(ExpressionPtr &child)> &callback);
	static ExpressionPtr ReplaceExpression(const Expression &expr, const Expression &target,
	                                       const Expression &replacement);

	//! Returns the replacement of an expression, or nullptr to keep the expression
	using ReplaceFunction = std::function<ExpressionPtr(const Expression &expr)>;

	//! Replace expressions in a tree in pre-order and return the new root - replacements are not visited
	static ExpressionPtr PreorderReplace(ExpressionPtr expr, const ReplaceFunction &callback);
	//! Replace expressions of a class in a tree - the children of these expressions are not visited
	static ExpressionPtr PreorderReplaceClass(ExpressionPtr expr, ExpressionClass expr_class,
	                                          const ReplaceFunction &callback);
	template <class T>
	static ExpressionPtr PreorderReplace(ExpressionPtr expr,
	                                     const std::function<ExpressionPtr(const T &expr)> &callback) {
		return PreorderReplaceClass(std::move(expr), T::TYPE,
		                            [&](const Expression &child) { return callback(child.Cast<T>()); });
	}

	//! Visit the pointers to the expressions of a class - the children of these expressions are not visited
	template <class T>
	static void VisitExpressionMutable(ExpressionPtr &expr, const std::function<void(ExpressionPtr &child)> &callback) {
		VisitExpressionClassMutable(expr, T::TYPE, callback);
	}
	template <class T>
	static void VisitExpression(const Expression &expr, const std::function<void(const T &child)> &callback) {
		VisitExpressionClass(expr, T::TYPE, [&](const Expression &child) { callback(child.Cast<T>()); });
	}
};

} // namespace duckdb

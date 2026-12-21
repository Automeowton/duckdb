#include "duckdb/planner/expression_iterator.hpp"

#include "duckdb/planner/expression/list.hpp"
#include "duckdb/planner/tableref/list.hpp"
#include "duckdb/common/enum_util.hpp"

namespace duckdb {

void ExpressionIterator::EnumerateChildren(const Expression &expr,
                                           const std::function<void(const Expression &child)> &callback) {
	EnumerateChildren(expr, [&](const ExpressionPtr &child) { callback(*child); });
}

void ExpressionIterator::EnumerateChildren(const Expression &expr,
                                           const std::function<void(const ExpressionPtr &child)> &callback) {
	EnumerateChildren((Expression &)expr, [&](ExpressionPtr &child) { callback(child); });
}

void ExpressionIterator::EnumerateChildren(ExpressionPtr &expr,
                                           const std::function<void(ExpressionPtr &child)> &callback) {
	if (!expr.is_shared()) {
		EnumerateChildren(expr.write(), callback);
		return;
	}
	// visit copies of the pointers to the children, and write the ones that changed back
	vector<pair<idx_t, ExpressionPtr>> changed_children;
	idx_t child_idx = 0;
	EnumerateChildren(*expr, [&](const ExpressionPtr &child) {
		ExpressionPtr visited_child = child;
		callback(visited_child);
		if (!visited_child.shares_with(child)) {
			changed_children.emplace_back(child_idx, std::move(visited_child));
		}
		child_idx++;
	});
	if (changed_children.empty()) {
		return;
	}
	idx_t changed_idx = 0;
	child_idx = 0;
	EnumerateChildren(expr.write(), [&](ExpressionPtr &child) {
		if (changed_idx < changed_children.size() && changed_children[changed_idx].first == child_idx) {
			child = std::move(changed_children[changed_idx].second);
			changed_idx++;
		}
		child_idx++;
	});
}

void ExpressionIterator::EnumerateChildren(Expression &expr,
                                           const std::function<void(ExpressionPtr &child)> &callback) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::BOUND_AGGREGATE: {
		auto &aggr_expr = expr.Cast<BoundAggregateExpression>();
		for (auto &child : aggr_expr.GetChildrenMutable()) {
			callback(child);
		}
		if (aggr_expr.GetFilter()) {
			callback(aggr_expr.GetFilterMutable());
		}
		if (aggr_expr.GetOrderBys()) {
			for (auto &order : aggr_expr.GetOrderBysMutable()->orders) {
				callback(order.expression);
			}
		}
		break;
	}
	case ExpressionClass::BOUND_CASE: {
		auto &case_expr = expr.Cast<BoundCaseExpression>();
		if (case_expr.Operand()) {
			callback(case_expr.OperandMutable());
		}
		for (auto &case_check : case_expr.CaseChecksMutable()) {
			callback(case_check.when_expr);
			callback(case_check.then_expr);
		}
		callback(case_expr.ElseMutable());
		break;
	}
	case ExpressionClass::BOUND_CONJUNCTION: {
		auto &conj_expr = expr.Cast<BoundConjunctionExpression>();
		for (auto &child : conj_expr.GetChildrenMutable()) {
			callback(child);
		}
		break;
	}
	case ExpressionClass::BOUND_FUNCTION: {
		auto &func_expr = expr.Cast<BoundFunctionExpression>();
		for (auto &child : func_expr.GetChildrenMutable()) {
			callback(child);
		}
		break;
	}
	case ExpressionClass::BOUND_OPERATOR: {
		auto &op_expr = expr.Cast<BoundOperatorExpression>();
		for (auto &child : op_expr.GetChildrenMutable()) {
			callback(child);
		}
		break;
	}
	case ExpressionClass::BOUND_SUBQUERY: {
		auto &subquery_expr = expr.Cast<BoundSubqueryExpression>();
		for (auto &child : subquery_expr.GetChildrenMutable()) {
			callback(child);
		}
		break;
	}
	case ExpressionClass::BOUND_WINDOW: {
		auto &window_expr = expr.Cast<BoundWindowExpression>();
		for (auto &partition : window_expr.PartitionsMutable()) {
			callback(partition);
		}
		for (auto &order : window_expr.OrderByMutable()) {
			callback(order.expression);
		}
		for (auto &child : window_expr.GetChildrenMutable()) {
			callback(child);
		}
		if (window_expr.FilterMutable()) {
			callback(window_expr.FilterMutable());
		}
		if (window_expr.StartExprMutable()) {
			callback(window_expr.StartExprMutable());
		}
		if (window_expr.EndExprMutable()) {
			callback(window_expr.EndExprMutable());
		}
		for (auto &order : window_expr.ArgOrdersMutable()) {
			callback(order.expression);
		}
		break;
	}
	case ExpressionClass::BOUND_UNNEST: {
		auto &unnest_expr = expr.Cast<BoundUnnestExpression>();
		callback(unnest_expr.ChildMutable());
		break;
	}
	case ExpressionClass::BOUND_LAMBDA: {
		// only the captures are evaluated in the enclosing scope.
		// TODO: enumerate the lambda body here. That would give volatility, CanThrow and Hash for free,
		// but the body's BoundReferenceExpressions index the lambda's own input chunk rather than the
		// outer one, so every pass that rewrites references must first be shown to leave them alone.
		auto &lambda_expr = expr.Cast<BoundLambdaExpression>();
		for (auto &capture : lambda_expr.CapturesMutable()) {
			callback(capture);
		}
		break;
	}
	case ExpressionClass::BOUND_COLUMN_REF:
	case ExpressionClass::BOUND_LAMBDA_REF:
	case ExpressionClass::BOUND_CONSTANT:
	case ExpressionClass::BOUND_DEFAULT:
	case ExpressionClass::BOUND_PARAMETER:
	case ExpressionClass::BOUND_CASE_OPERAND:
	case ExpressionClass::BOUND_REF:
		// these node types have no children
		break;
	default:
		throw InternalException("ExpressionIterator used on unbound expression");
	}
}

void ExpressionIterator::EnumerateExpression(const Expression &expr,
                                             const std::function<void(const Expression &child)> &callback) {
	callback(expr);
	ExpressionIterator::EnumerateChildren(expr, [&](const Expression &child) { EnumerateExpression(child, callback); });
}

void ExpressionIterator::EnumerateExpression(ExpressionPtr &expr,
                                             const std::function<void(ExpressionPtr &child)> &callback) {
	if (!expr) {
		return;
	}
	callback(expr);
	ExpressionIterator::EnumerateChildren(expr, [&](ExpressionPtr &child) { EnumerateExpression(child, callback); });
}

void ExpressionIterator::VisitExpressionClass(const Expression &expr, ExpressionClass expr_class,
                                              const std::function<void(const Expression &child)> &callback) {
	if (expr.GetExpressionClass() == expr_class) {
		callback(expr);
		return;
	}
	ExpressionIterator::EnumerateChildren(
	    expr, [&](const Expression &child) { VisitExpressionClass(child, expr_class, callback); });
}

void ExpressionIterator::VisitExpressionClassMutable(ExpressionPtr &expr, ExpressionClass expr_class,
                                                     const std::function<void(ExpressionPtr &child)> &callback) {
	if (expr->GetExpressionClass() == expr_class) {
		callback(expr);
		return;
	}
	ExpressionIterator::EnumerateChildren(
	    expr, [&](ExpressionPtr &child) { VisitExpressionClassMutable(child, expr_class, callback); });
}

ExpressionPtr ExpressionIterator::PreorderReplace(ExpressionPtr expr, const ReplaceFunction &callback) {
	auto replacement = callback(*expr);
	if (replacement) {
		return replacement;
	}
	ExpressionIterator::EnumerateChildren(
	    expr, [&](ExpressionPtr &child) { child = PreorderReplace(std::move(child), callback); });
	return expr;
}

ExpressionPtr ExpressionIterator::PreorderReplaceClass(ExpressionPtr expr, ExpressionClass expr_class,
                                                       const ReplaceFunction &callback) {
	if (expr->GetExpressionClass() == expr_class) {
		auto replacement = callback(*expr);
		return replacement ? std::move(replacement) : std::move(expr);
	}
	ExpressionIterator::EnumerateChildren(
	    expr, [&](ExpressionPtr &child) { child = PreorderReplaceClass(std::move(child), expr_class, callback); });
	return expr;
}

static void ReplaceExpressionInPlace(ExpressionPtr &expr, const Expression &target, const Expression &replacement) {
	if (expr->Equals(target)) {
		expr = replacement.Copy();
		return;
	}
	ExpressionIterator::EnumerateChildren(
	    expr, [&](ExpressionPtr &child) { ReplaceExpressionInPlace(child, target, replacement); });
}

ExpressionPtr ExpressionIterator::ReplaceExpression(const Expression &expr, const Expression &target,
                                                    const Expression &replacement) {
	ExpressionPtr result = expr.Copy();
	ReplaceExpressionInPlace(result, target, replacement);
	return result;
}

} // namespace duckdb

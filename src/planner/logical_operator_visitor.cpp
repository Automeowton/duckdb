#include "duckdb/planner/logical_operator_visitor.hpp"

#include "duckdb/planner/expression/list.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/list.hpp"

namespace duckdb {

void LogicalOperatorVisitor::VisitOperator(unique_ptr<LogicalOperator> &op) {
	VisitOperator(*op);
}

void LogicalOperatorVisitor::VisitOperator(LogicalOperator &op) {
	VisitOperatorChildren(op);
	VisitOperatorExpressions(op);
}

void LogicalOperatorVisitor::VisitOperatorChildren(LogicalOperator &op) {
	if (op.HasProjectionMap()) {
		VisitOperatorWithProjectionMapChildren(op);
	} else {
		for (auto &child : op.children) {
			VisitOperator(child);
		}
	}
}

void LogicalOperatorVisitor::VisitOperatorWithProjectionMapChildren(LogicalOperator &op) {
	D_ASSERT(op.HasProjectionMap());
	for (idx_t child_index = 0; child_index < op.children.size(); child_index++) {
		auto projection_map = GetProjectionMap(op, child_index);
		if (!projection_map) {
			throw NotImplementedException("VisitOperatorWithProjectionMapChildren for %s", EnumUtil::ToString(op.type));
		}
		VisitChildOfOperatorWithProjectionMap(op.children[child_index], *projection_map);
	}
}

optional_ptr<vector<ProjectionIndex>> LogicalOperatorVisitor::GetProjectionMap(LogicalOperator &op, idx_t child_index) {
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_ANY_JOIN:
	case LogicalOperatorType::LOGICAL_COMPARISON_JOIN:
	case LogicalOperatorType::LOGICAL_DELIM_JOIN:
	case LogicalOperatorType::LOGICAL_ASOF_JOIN:
	case LogicalOperatorType::LOGICAL_DEPENDENT_JOIN: {
		auto &join = op.Cast<LogicalJoin>();
		return child_index == 0 ? optional_ptr<vector<ProjectionIndex>>(join.left_projection_map)
		                        : optional_ptr<vector<ProjectionIndex>>(join.right_projection_map);
	}
	case LogicalOperatorType::LOGICAL_ORDER_BY:
		return op.Cast<LogicalOrder>().projection_map;
	case LogicalOperatorType::LOGICAL_FILTER:
		return op.Cast<LogicalFilter>().projection_map;
	default:
		return nullptr;
	}
}

void LogicalOperatorVisitor::RemapProjectionMap(vector<ProjectionIndex> &projection_map,
                                                const vector<ColumnBinding> &child_bindings_before,
                                                const vector<ColumnBinding> &child_bindings_after) {
	if (projection_map.empty() || child_bindings_before == child_bindings_after) {
		return;
	}
	vector<ProjectionIndex> new_projection_map;
	new_projection_map.reserve(projection_map.size());
	for (auto projection_index : projection_map) {
		auto &desired_binding = child_bindings_before[projection_index.GetIndex()];
		auto entry = std::find(child_bindings_after.begin(), child_bindings_after.end(), desired_binding);
		if (entry == child_bindings_after.end()) {
			projection_map.clear();
			return;
		}
		new_projection_map.emplace_back(NumericCast<idx_t>(entry - child_bindings_after.begin()));
	}
	projection_map = std::move(new_projection_map);
}

void LogicalOperatorVisitor::VisitChildOfOperatorWithProjectionMap(unique_ptr<LogicalOperator> &child,
                                                                   vector<ProjectionIndex> &projection_map) {
	const auto child_bindings_before = child->GetColumnBindings();
	VisitOperator(child);
	const auto child_bindings_after = child->GetColumnBindings();
	RemapProjectionMap(projection_map, child_bindings_before, child_bindings_after);
}

template <class OPERATOR, class FUNC>
static void EnumerateOperatorExpressions(OPERATOR &op, const FUNC &callback) {
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_EXPRESSION_GET: {
		auto &get = op.template Cast<LogicalExpressionGet>();
		for (auto &expr_list : get.expressions) {
			for (auto &expr : expr_list) {
				callback(&expr);
			}
		}
		break;
	}
	case LogicalOperatorType::LOGICAL_ORDER_BY: {
		auto &order = op.template Cast<LogicalOrder>();
		for (auto &node : order.orders) {
			callback(&node.expression);
		}
		break;
	}
	case LogicalOperatorType::LOGICAL_TOP_N: {
		auto &order = op.template Cast<LogicalTopN>();
		for (auto &node : order.orders) {
			callback(&node.expression);
		}
		break;
	}
	case LogicalOperatorType::LOGICAL_TOP_KEY_FILTER: {
		auto &filter = op.template Cast<LogicalTopKeyFilter>();
		for (auto &node : filter.orders) {
			callback(&node.expression);
		}
		break;
	}
	case LogicalOperatorType::LOGICAL_DISTINCT: {
		auto &distinct = op.template Cast<LogicalDistinct>();
		for (auto &target : distinct.distinct_targets) {
			callback(&target);
		}
		if (distinct.order_by) {
			for (auto &order : distinct.order_by->orders) {
				callback(&order.expression);
			}
		}
		break;
	}
	case LogicalOperatorType::LOGICAL_RECURSIVE_CTE: {
		auto &rec = op.template Cast<LogicalRecursiveCTE>();

		for (auto &target : rec.key_targets) {
			callback(&target);
		}
		for (auto &aggregate : rec.payload_aggregates) {
			callback(&aggregate);
		}
		break;
	}
	case LogicalOperatorType::LOGICAL_INSERT: {
		auto &insert = op.template Cast<LogicalInsert>();
		if (insert.on_conflict_info.on_conflict_condition) {
			callback(&insert.on_conflict_info.on_conflict_condition);
		}
		if (insert.on_conflict_info.do_update_condition) {
			callback(&insert.on_conflict_info.do_update_condition);
		}
		break;
	}
	case LogicalOperatorType::LOGICAL_DEPENDENT_JOIN: {
		auto &join = op.template Cast<LogicalDependentJoin>();
		if (join.condition) {
			callback(&join.condition);
		}
		break;
	}
	case LogicalOperatorType::LOGICAL_ASOF_JOIN:
	case LogicalOperatorType::LOGICAL_DELIM_JOIN:
	case LogicalOperatorType::LOGICAL_COMPARISON_JOIN: {
		auto &join = op.template Cast<LogicalComparisonJoin>();
		for (auto &expr : join.duplicate_eliminated_columns) {
			callback(&expr);
		}
		for (auto &cond : join.conditions) {
			if (cond.IsComparison()) {
				callback(&cond.LeftReference());
				callback(&cond.RightReference());
			} else {
				callback(&cond.JoinExpressionReference());
			}
		}
		break;
	}
	case LogicalOperatorType::LOGICAL_ANY_JOIN: {
		auto &join = op.template Cast<LogicalAnyJoin>();
		callback(&join.condition);
		break;
	}
	case LogicalOperatorType::LOGICAL_LIMIT: {
		auto &limit = op.template Cast<LogicalLimit>();
		if (limit.limit_val.GetExpression()) {
			callback(&limit.limit_val.GetExpression());
		}
		if (limit.offset_val.GetExpression()) {
			callback(&limit.offset_val.GetExpression());
		}
		break;
	}
	case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY: {
		auto &aggr = op.template Cast<LogicalAggregate>();
		for (auto &group : aggr.groups) {
			callback(&group);
		}
		break;
	}
	case LogicalOperatorType::LOGICAL_MERGE_INTO: {
		auto &merge_into = op.template Cast<LogicalMergeInto>();
		for (auto &entry : merge_into.actions) {
			for (auto &action : entry.second) {
				if (action->condition) {
					callback(&action->condition);
				}
				for (auto &expr : action->expressions) {
					callback(&expr);
				}
			}
		}
		break;
	}
	default:
		break;
	}
	for (auto &expression : op.expressions) {
		callback(&expression);
	}
}

void LogicalOperatorVisitor::EnumerateExpressions(LogicalOperator &op,
                                                  const std::function<void(ExpressionPtr *child)> &callback) {
	EnumerateOperatorExpressions(op, callback);
}

void LogicalOperatorVisitor::EnumerateExpressions(const LogicalOperator &op,
                                                  const std::function<void(const ExpressionPtr *child)> &callback) {
	EnumerateOperatorExpressions(op, callback);
}

void LogicalOperatorVisitor::VisitOperatorExpressions(LogicalOperator &op) {
	LogicalOperatorVisitor::EnumerateExpressions(op, [&](ExpressionPtr *child) { VisitExpression(child); });
}

void LogicalOperatorVisitor::VisitExpression(ExpressionPtr *expression) {
	if (!VisitExpressionReplacement(expression)) {
		VisitExpressionChildren(expression);
	}
}

namespace {

//! The children of a shared expression, visited through copies of the pointers to them
struct SharedExpressionFrame {
	explicit SharedExpressionFrame(ExpressionPtr &expr_p) : expr(expr_p) {
		ExpressionIterator::EnumerateChildren(*expr_p, [&](const ExpressionPtr &child) { children.push_back(child); });
	}

	//! Write the children that changed back to the expression
	void Finalize() {
		bool changed = false;
		idx_t child_idx = 0;
		ExpressionIterator::EnumerateChildren(*expr.get(), [&](const ExpressionPtr &child) {
			changed = changed || !children[child_idx].shares_with(child);
			child_idx++;
		});
		if (!changed) {
			return;
		}
		child_idx = 0;
		ExpressionIterator::EnumerateChildren(expr.get().write(), [&](ExpressionPtr &child) {
			child = std::move(children[child_idx]);
			child_idx++;
		});
	}

	reference<ExpressionPtr> expr;
	vector<ExpressionPtr> children;
	idx_t next_child = 0;
};

} // namespace

void LogicalOperatorVisitor::VisitExpressionIteratively(ExpressionPtr *expression) {
	vector<reference<ExpressionPtr>> pending {*expression};
	while (!pending.empty()) {
		auto &current = pending.back().get();
		pending.pop_back();
		if (VisitExpressionReplacement(&current)) {
			continue;
		}
		if (current.is_shared()) {
			VisitSharedExpressionChildrenIteratively(current);
			continue;
		}
		auto child_start = NumericCast<vector<reference<ExpressionPtr>>::difference_type>(pending.size());
		ExpressionIterator::EnumerateChildren(current.write(), [&](ExpressionPtr &child) { pending.push_back(child); });
		std::reverse(pending.begin() + child_start, pending.end());
	}
}

void LogicalOperatorVisitor::VisitSharedExpressionChildrenIteratively(ExpressionPtr &expression) {
	vector<SharedExpressionFrame> frames;
	frames.emplace_back(expression);
	while (!frames.empty()) {
		auto &frame = frames.back();
		if (frame.next_child == frame.children.size()) {
			frame.Finalize();
			frames.pop_back();
			continue;
		}
		auto &child = frame.children[frame.next_child++];
		if (VisitExpressionReplacement(&child)) {
			continue;
		}
		frames.emplace_back(child);
	}
}

template <class T>
ExpressionPtr LogicalOperatorVisitor::VisitExpressionOfClass(const Expression &expr) {
	auto &cast_expr = expr.Cast<T>();
	auto result = VisitReplace(cast_expr);
	if (!result) {
		VisitExpression(cast_expr);
	}
	return result;
}

bool LogicalOperatorVisitor::VisitExpressionReplacement(ExpressionPtr *expression) {
	auto &expr = **expression;
	ExpressionPtr result;
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::BOUND_AGGREGATE:
		result = VisitExpressionOfClass<BoundAggregateExpression>(expr);
		break;
	case ExpressionClass::BOUND_CASE:
		result = VisitExpressionOfClass<BoundCaseExpression>(expr);
		break;
	case ExpressionClass::BOUND_COLUMN_REF:
		result = VisitExpressionOfClass<BoundColumnRefExpression>(expr);
		break;
	case ExpressionClass::BOUND_CONJUNCTION:
		result = VisitExpressionOfClass<BoundConjunctionExpression>(expr);
		break;
	case ExpressionClass::BOUND_CONSTANT:
		result = VisitExpressionOfClass<BoundConstantExpression>(expr);
		break;
	case ExpressionClass::BOUND_FUNCTION:
		result = VisitExpressionOfClass<BoundFunctionExpression>(expr);
		break;
	case ExpressionClass::BOUND_LAMBDA:
		result = VisitExpressionOfClass<BoundLambdaExpression>(expr);
		break;
	case ExpressionClass::BOUND_SUBQUERY:
		result = VisitExpressionOfClass<BoundSubqueryExpression>(expr);
		break;
	case ExpressionClass::BOUND_OPERATOR:
		result = VisitExpressionOfClass<BoundOperatorExpression>(expr);
		break;
	case ExpressionClass::BOUND_PARAMETER:
		result = VisitExpressionOfClass<BoundParameterExpression>(expr);
		break;
	case ExpressionClass::BOUND_CASE_OPERAND:
		break;
	case ExpressionClass::BOUND_REF:
		result = VisitExpressionOfClass<BoundReferenceExpression>(expr);
		break;
	case ExpressionClass::BOUND_DEFAULT:
		result = VisitExpressionOfClass<BoundDefaultExpression>(expr);
		break;
	case ExpressionClass::BOUND_WINDOW:
		result = VisitExpressionOfClass<BoundWindowExpression>(expr);
		break;
	case ExpressionClass::BOUND_UNNEST:
		result = VisitExpressionOfClass<BoundUnnestExpression>(expr);
		break;
	default:
		throw InternalException("Unrecognized expression type in logical operator visitor");
	}
	if (result) {
		*expression = std::move(result);
		return true;
	}
	return false;
}

void LogicalOperatorVisitor::VisitExpressionChildren(ExpressionPtr *expression) {
	ExpressionIterator::EnumerateChildren(*expression, [&](ExpressionPtr &child) { VisitExpression(&child); });
}

// these are all default methods that can be overridden
// we don't care about coverage here
// LCOV_EXCL_START
ExpressionPtr LogicalOperatorVisitor::VisitReplace(const BoundAggregateExpression &expr) {
	return nullptr;
}

void LogicalOperatorVisitor::VisitExpression(const BoundAggregateExpression &expr) {
}

ExpressionPtr LogicalOperatorVisitor::VisitReplace(const BoundCaseExpression &expr) {
	return nullptr;
}

void LogicalOperatorVisitor::VisitExpression(const BoundCaseExpression &expr) {
}

ExpressionPtr LogicalOperatorVisitor::VisitReplace(const BoundColumnRefExpression &expr) {
	return nullptr;
}

void LogicalOperatorVisitor::VisitExpression(const BoundColumnRefExpression &expr) {
}

ExpressionPtr LogicalOperatorVisitor::VisitReplace(const BoundConjunctionExpression &expr) {
	return nullptr;
}

void LogicalOperatorVisitor::VisitExpression(const BoundConjunctionExpression &expr) {
}

ExpressionPtr LogicalOperatorVisitor::VisitReplace(const BoundConstantExpression &expr) {
	return nullptr;
}

void LogicalOperatorVisitor::VisitExpression(const BoundConstantExpression &expr) {
}

ExpressionPtr LogicalOperatorVisitor::VisitReplace(const BoundLambdaExpression &expr) {
	return nullptr;
}

void LogicalOperatorVisitor::VisitExpression(const BoundLambdaExpression &expr) {
}

ExpressionPtr LogicalOperatorVisitor::VisitReplace(const BoundDefaultExpression &expr) {
	return nullptr;
}

void LogicalOperatorVisitor::VisitExpression(const BoundDefaultExpression &expr) {
}

ExpressionPtr LogicalOperatorVisitor::VisitReplace(const BoundFunctionExpression &expr) {
	return nullptr;
}

void LogicalOperatorVisitor::VisitExpression(const BoundFunctionExpression &expr) {
}

ExpressionPtr LogicalOperatorVisitor::VisitReplace(const BoundOperatorExpression &expr) {
	return nullptr;
}

void LogicalOperatorVisitor::VisitExpression(const BoundOperatorExpression &expr) {
}

ExpressionPtr LogicalOperatorVisitor::VisitReplace(const BoundParameterExpression &expr) {
	return nullptr;
}

void LogicalOperatorVisitor::VisitExpression(const BoundParameterExpression &expr) {
}

ExpressionPtr LogicalOperatorVisitor::VisitReplace(const BoundReferenceExpression &expr) {
	return nullptr;
}

void LogicalOperatorVisitor::VisitExpression(const BoundReferenceExpression &expr) {
}

ExpressionPtr LogicalOperatorVisitor::VisitReplace(const BoundSubqueryExpression &expr) {
	return nullptr;
}

void LogicalOperatorVisitor::VisitExpression(const BoundSubqueryExpression &expr) {
}

ExpressionPtr LogicalOperatorVisitor::VisitReplace(const BoundWindowExpression &expr) {
	return nullptr;
}

void LogicalOperatorVisitor::VisitExpression(const BoundWindowExpression &expr) {
}

ExpressionPtr LogicalOperatorVisitor::VisitReplace(const BoundUnnestExpression &expr) {
	return nullptr;
}

void LogicalOperatorVisitor::VisitExpression(const BoundUnnestExpression &expr) {
}

// LCOV_EXCL_STOP

} // namespace duckdb

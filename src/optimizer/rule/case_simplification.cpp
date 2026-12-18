#include "duckdb/optimizer/rule/case_simplification.hpp"

#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/planner/expression/bound_case_expression.hpp"

#include "duckdb/planner/expression_iterator.hpp"

namespace duckdb {

static void SubstituteOperand(ExpressionPtr &expr, const ExpressionPtr &value) {
	if (expr->GetExpressionClass() == ExpressionClass::BOUND_CASE_OPERAND) {
		expr = value;
		return;
	}
	if (expr->GetExpressionClass() == ExpressionClass::BOUND_CASE && expr->Cast<BoundCaseExpression>().Operand()) {
		SubstituteOperand(expr.write().Cast<BoundCaseExpression>().OperandMutable(), value);
		return;
	}
	ExpressionIterator::EnumerateChildren(expr.write(), [&](ExpressionPtr &child) { SubstituteOperand(child, value); });
}

CaseSimplificationRule::CaseSimplificationRule(ExpressionRewriter &rewriter) : Rule(rewriter) {
	// match on a CaseExpression that has a ConstantExpression as a check
	auto op = make_uniq<CaseExpressionMatcher>();
	root = std::move(op);
}

ExpressionPtr CaseSimplificationRule::Apply(LogicalOperator &op, const vector<reference<const ExpressionPtr>> &bindings,
                                            bool is_root) {
	auto &root = bindings[0].get()->Cast<BoundCaseExpression>();
	auto operand = root.Operand();
	// A planned scalar subquery already has one result column shared by all its uses.
	bool substitute_operand = operand && operand->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF;
	bool changed = substitute_operand;
	auto else_expr = root.ElseExpression();
	vector<BoundCaseCheck> case_checks;
	for (auto &root_check : root.CaseChecks()) {
		auto case_check = root_check;
		if (substitute_operand) {
			SubstituteOperand(case_check.when_expr, operand);
		}
		if (case_check.when_expr->IsFoldable()) {
			// the WHEN check is a foldable expression
			// use an ExpressionExecutor to execute the expression
			Value condition;
			if (ExpressionExecutor::TryEvaluateScalar(GetContext(), *case_check.when_expr, condition) &&
			    condition.TryCastAs(GetContext(), LogicalType::BOOLEAN)) {
				// fold based on the constant condition
				changed = true;
				if (condition.IsNull() || !BooleanValue::Get(condition)) {
					// the condition is always false: remove this case check
					continue;
				}
				// the condition is always true
				// move the THEN clause to the ELSE of the case
				// remove this case check and any case checks after this one
				else_expr = std::move(case_check.then_expr);
				break;
			}
			// the condition cannot be evaluated: leave it to execution
		}
		case_checks.push_back(std::move(case_check));
	}
	if (substitute_operand) {
		operand.reset();
	}
	if (case_checks.empty() && !operand) {
		// no case checks left: return the ELSE expression
		return Expression::PreserveReturnType(root.GetReturnType(), std::move(else_expr));
	}
	if (!changed) {
		return nullptr;
	}
	auto result = root.Copy();
	auto &new_case = result->Cast<BoundCaseExpression>();
	new_case.OperandMutable() = std::move(operand);
	new_case.CaseChecksMutable() = std::move(case_checks);
	new_case.ElseMutable() = std::move(else_expr);
	return std::move(result);
}

} // namespace duckdb

#include "duckdb/optimizer/rule/not_comparison_simplification.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/common/enums/expression_type.hpp"

namespace duckdb {

NotComparisonSimplificationRule::NotComparisonSimplificationRule(ExpressionRewriter &rewriter) : Rule(rewriter) {
	root = make_uniq<NotExpressionMatcher>();
}

ExpressionPtr NotComparisonSimplificationRule::Apply(LogicalOperator &op,
                                                     const vector<reference<const ExpressionPtr>> &bindings,
                                                     bool is_root) {
	auto &not_expr = bindings[0].get()->Cast<BoundOperatorExpression>();
	D_ASSERT(not_expr.GetExpressionType() == ExpressionType::OPERATOR_NOT);
	D_ASSERT(not_expr.GetChildren().size() == 1);

	auto &child = not_expr.GetChildren()[0];

	if (op.type == LogicalOperatorType::LOGICAL_FILTER && child->GetExpressionType() == ExpressionType::OPERATOR_NOT) {
		auto &column = child->Cast<BoundOperatorExpression>().GetChildren()[0];
		if (column->GetExpressionType() == ExpressionType::BOUND_COLUMN_REF &&
		    column->GetReturnType() == LogicalType::BOOLEAN) {
			// A Boolean equality lets scans check the column bounds.
			return BoundComparisonExpression::Create(ExpressionType::COMPARE_EQUAL, column,
			                                         make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
		}
	}
	if (!BoundComparisonExpression::IsComparison(*child)) {
		return nullptr;
	}

	auto result = child->Copy();
	auto &comparison = result->Cast<BoundFunctionExpression>();
	auto negated_type = NegateComparisonExpression(comparison.GetExpressionType());

	BoundComparisonExpression::SetType(comparison, negated_type);

	return std::move(result);
}

} // namespace duckdb

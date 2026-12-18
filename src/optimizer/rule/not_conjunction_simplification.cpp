#include "duckdb/optimizer/rule/not_conjunction_simplification.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/common/enums/expression_type.hpp"

namespace duckdb {

NotConjunctionSimplificationRule::NotConjunctionSimplificationRule(ExpressionRewriter &rewriter) : Rule(rewriter) {
	root = make_uniq<NotExpressionMatcher>();
}

ExpressionPtr NotConjunctionSimplificationRule::Apply(LogicalOperator &op,
                                                      const vector<reference<const ExpressionPtr>> &bindings,
                                                      bool is_root) {
	auto &not_expr = bindings[0].get()->Cast<BoundOperatorExpression>();
	D_ASSERT(not_expr.GetExpressionType() == ExpressionType::OPERATOR_NOT);
	D_ASSERT(not_expr.GetChildren().size() == 1);

	auto &child = not_expr.GetChildren()[0];
	if (child->GetExpressionClass() != ExpressionClass::BOUND_CONJUNCTION) {
		return nullptr;
	}

	auto &conjunction = child->Cast<BoundConjunctionExpression>();
	D_ASSERT(conjunction.GetExpressionType() == ExpressionType::CONJUNCTION_AND ||
	         conjunction.GetExpressionType() == ExpressionType::CONJUNCTION_OR);
	if (conjunction.IsVolatile() || conjunction.CanThrow()) {
		return nullptr;
	}
	auto negated_type = conjunction.GetExpressionType() == ExpressionType::CONJUNCTION_AND
	                        ? ExpressionType::CONJUNCTION_OR
	                        : ExpressionType::CONJUNCTION_AND;

	auto result = make_uniq<BoundConjunctionExpression>(negated_type);
	result->GetChildrenMutable().reserve(conjunction.GetChildren().size());
	for (auto &conj_child : conjunction.GetChildren()) {
		result->GetChildrenMutable().push_back(
		    make_uniq<BoundOperatorExpression>(ExpressionType::OPERATOR_NOT, LogicalType::BOOLEAN, conj_child));
	}

	return std::move(result);
}

} // namespace duckdb

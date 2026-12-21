
#include "duckdb/optimizer/rule/constant_folding.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/optimizer/expression_rewriter.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"

namespace duckdb {

//! The ConstantFoldingExpressionMatcher matches on any scalar expression (i.e. Expression::IsFoldable is true)
class ConstantFoldingExpressionMatcher : public FoldableConstantMatcher {
public:
	bool Match(const ExpressionPtr &expr, vector<reference<const ExpressionPtr>> &bindings) override {
		// we also do not match on ConstantExpressions, because we cannot fold those any further
		if (expr->GetExpressionType() == ExpressionType::VALUE_CONSTANT) {
			return false;
		}
		return FoldableConstantMatcher::Match(expr, bindings);
	}
};

ConstantFoldingRule::ConstantFoldingRule(ExpressionRewriter &rewriter) : Rule(rewriter) {
	auto op = make_uniq<ConstantFoldingExpressionMatcher>();
	root = std::move(op);
}

ExpressionPtr ConstantFoldingRule::TryFold(ClientContext &context, const ExpressionPtr &expr) {
	ConstantFoldingExpressionMatcher matcher;
	vector<reference<const ExpressionPtr>> bindings;
	if (!matcher.Match(expr, bindings)) {
		return nullptr;
	}

	// use an ExpressionExecutor to execute the expression
	Value result_value;
	if (!ExpressionExecutor::TryEvaluateScalar(context, *expr, result_value)) {
		return nullptr;
	}
	D_ASSERT(result_value.type().InternalType() == expr->GetReturnType().InternalType());
	// now get the value from the result vector and insert it back into the plan as a constant expression
	return make_uniq<BoundConstantExpression>(result_value);
}

ExpressionPtr ConstantFoldingRule::Apply(LogicalOperator &op, const vector<reference<const ExpressionPtr>> &bindings,
                                         bool is_root) {
	return TryFold(GetContext(), bindings[0].get());
}

} // namespace duckdb

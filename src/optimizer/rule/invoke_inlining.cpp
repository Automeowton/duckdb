#include "duckdb/optimizer/rule/invoke_inlining.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/scalar_function_catalog_entry.hpp"
#include "duckdb/common/optional_idx.hpp"
#include "duckdb/function/scalar/generic_functions.hpp"
#include "duckdb/planner/expression/bound_case_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_lambda_expression.hpp"
#include "duckdb/planner/expression/bound_lambdaref_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"

namespace duckdb {

namespace {

//! Whether the function is the built-in invoke, and not another function of that name
bool IsBuiltinInvoke(ClientContext &context, const BoundFunctionExpression &expr) {
	auto &definition = expr.Function().GetDefinition();
	if (!definition) {
		return false;
	}
	auto &catalog = Catalog::GetSystemCatalog(context);
	auto entry = catalog.GetEntry<ScalarFunctionCatalogEntry>(
	    context, QualifiedName(catalog.GetName(), Identifier::DefaultSchema(), Identifier(InvokeFun::Name)),
	    OnEntryNotFound::RETURN_NULL);
	if (!entry) {
		return false;
	}
	// a function that is bound from the catalog shares the overload of its entry
	for (auto &overload : entry->functions.functions) {
		if (overload == definition) {
			return true;
		}
	}
	return false;
}

//! Whether an expression costs nothing to evaluate again
bool IsFreeToRepeat(const Expression &expr) {
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::BOUND_COLUMN_REF:
	case ExpressionClass::BOUND_REF:
	case ExpressionClass::BOUND_CONSTANT:
	case ExpressionClass::BOUND_PARAMETER:
	// a parameter or a capture of the lambda around the invoke
	case ExpressionClass::BOUND_LAMBDA_REF:
		return true;
	default:
		return false;
	}
}

//! Whether an expression holds a function that returns the names of expressions, like alias: a rewrite changes them
bool ReadsExpressionNames(const Expression &expr) {
	if (expr.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION &&
	    expr.Cast<BoundFunctionExpression>().Function().GetProperties().RequiresExpressionNames()) {
		return true;
	}
	bool result = false;
	ExpressionIterator::EnumerateChildren(
	    expr, [&](const Expression &child) { result = result || ReadsExpressionNames(child); });
	return result;
}

//! Enumerates the children that an expression evaluates, in that order. A conditional child is not evaluated for
//! every row of the expression, or has its errors caught
void EnumerateEvaluatedChildren(const Expression &expr,
                                const std::function<void(const Expression &child, bool conditional)> &callback) {
	// whether all children are evaluated conditionally, or all but the first one
	bool all_conditional = false;
	bool rest_conditional = false;
	switch (expr.GetExpressionClass()) {
	case ExpressionClass::BOUND_CASE:
	case ExpressionClass::BOUND_CONJUNCTION:
		// the branches of a CASE, and the operands of a conjunction that an earlier operand does not decide
		rest_conditional = true;
		break;
	case ExpressionClass::BOUND_OPERATOR:
		switch (expr.GetExpressionType()) {
		case ExpressionType::OPERATOR_COALESCE:
			rest_conditional = true;
			break;
		case ExpressionType::OPERATOR_TRY:
		case ExpressionType::OPERATOR_HAS_ERROR:
			all_conditional = true;
			break;
		default:
			break;
		}
		break;
	case ExpressionClass::BOUND_FUNCTION:
		// the arguments after a constant NULL are not evaluated if the function returns NULL for a NULL argument
		rest_conditional = expr.Cast<BoundFunctionExpression>().Function().GetNullHandling() ==
		                   FunctionNullHandling::DEFAULT_NULL_HANDLING;
		break;
	default:
		break;
	}
	bool conditional = all_conditional;
	ExpressionIterator::EnumerateChildrenSkipLambdaBody(expr, [&](const Expression &child) {
		callback(child, conditional);
		conditional = conditional || rest_conditional;
	});
}

//! An argument or a capture of an invoke
struct InvokeInput {
	explicit InvokeInput(const Expression &expr_p) : expr(expr_p), can_throw(expr_p.CanThrow()) {
	}

	const Expression &expr;
	bool can_throw;
	//! How many times the body refers to it
	idx_t use_count = 0;
};

//! Decides whether the body of the lambda of an invoke can take the place of the invoke
class InvokeInlining {
public:
	InvokeInlining(const BoundFunctionExpression &invoke_p, const BoundLambdaExpression &lambda_p)
	    : invoke(invoke_p), lambda(lambda_p), capture_count(lambda_p.Captures().size()) {
		// in the order in which invoke evaluates them: the captures in its lambda slot, followed by the arguments
		for (auto &capture : lambda.Captures()) {
			inputs.emplace_back(*capture);
		}
		for (idx_t i = 1; i < invoke.GetChildren().size(); i++) {
			inputs.emplace_back(*invoke.GetChildren()[i]);
		}
		for (auto &input : inputs) {
			any_input_can_throw = any_input_can_throw || input.can_throw;
		}
	}

	bool CanInline() {
		auto &body = *lambda.LambdaExpr();
		if (inputs.size() != capture_count + lambda.ParameterCount() ||
		    body.GetReturnType() != invoke.GetReturnType()) {
			return false;
		}
		if (ReadsExpressionNames(invoke)) {
			return false;
		}
		for (auto &input : inputs) {
			// the body would run a volatile input once for every reference, or not at all
			if (input.expr.IsVolatile()) {
				return false;
			}
			// the operand of a CASE is only known to the branches of that CASE, and the body can have its own
			if (BoundCaseOperandExpression::HasFreeReference(input.expr)) {
				return false;
			}
		}
		ScanBody(body, false);
		if (!can_inline) {
			return false;
		}
		for (auto &input : inputs) {
			if (input.use_count > 1 && !IsFreeToRepeat(input.expr)) {
				// the body would evaluate it more than once
				return false;
			}
			if (input.use_count == 0 && input.can_throw) {
				// the body would not raise its errors
				return false;
			}
		}
		return true;
	}

	unique_ptr<Expression> Inline() const {
		vector<const_reference<Expression>> arguments;
		for (idx_t i = 1; i < invoke.GetChildren().size(); i++) {
			arguments.emplace_back(*invoke.GetChildren()[i]);
		}
		return lambda.Instantiate(arguments);
	}

private:
	//! Visits what the body evaluates, in that order, and counts the references to the inputs
	void ScanBody(const Expression &expr, const bool conditional) {
		if (!can_inline) {
			return;
		}
		if (expr.GetExpressionClass() == ExpressionClass::BOUND_LAMBDA_REF) {
			ScanReference(expr.Cast<BoundLambdaRefExpression>(), conditional);
			return;
		}
		if (expr.GetExpressionClass() == ExpressionClass::BOUND_LAMBDA) {
			// its function evaluates the captures for every row, the references in its body are its own
			ExpressionIterator::EnumerateChildrenSkipLambdaBody(
			    expr, [&](const Expression &capture) { ScanBody(capture, conditional); });
		} else {
			EnumerateEvaluatedChildren(expr, [&](const Expression &child, const bool child_conditional) {
				ScanBody(child, conditional || child_conditional);
			});
		}
		// the expression itself is evaluated after its children
		if (any_input_can_throw && !body_throws_before) {
			body_throws_before = expr.CanThrow();
		}
	}

	void ScanReference(const BoundLambdaRefExpression &lambda_ref, const bool conditional) {
		const auto count = lambda_ref.IsCapture() ? capture_count : lambda.ParameterCount();
		if (lambda_ref.Index() >= count) {
			can_inline = false;
			return;
		}
		const auto input_idx = lambda_ref.IsCapture() ? lambda_ref.Index() : capture_count + lambda_ref.Index();
		auto &input = inputs[input_idx];
		if (input.expr.GetReturnType() != lambda_ref.GetReturnType()) {
			can_inline = false;
			return;
		}
		input.use_count++;
		if (!input.can_throw) {
			return;
		}
		// invoke raises its errors for every row, before those of the body and of the inputs that follow it
		if (conditional || body_throws_before ||
		    (last_throwing_input.IsValid() && last_throwing_input.GetIndex() > input_idx)) {
			can_inline = false;
			return;
		}
		last_throwing_input = input_idx;
	}

private:
	const BoundFunctionExpression &invoke;
	const BoundLambdaExpression &lambda;
	const idx_t capture_count;
	vector<InvokeInput> inputs;
	bool any_input_can_throw = false;
	bool can_inline = true;
	//! Whether the body has evaluated an expression of its own that can throw
	bool body_throws_before = false;
	//! The last input that can throw that the body has evaluated
	optional_idx last_throwing_input;
};

} // namespace

InvokeInliningRule::InvokeInliningRule(ExpressionRewriter &rewriter) : Rule(rewriter) {
	// invoke(lambda, arguments...)
	auto invoke = make_uniq<FunctionExpressionMatcher>();
	invoke->function = make_uniq<SpecificFunctionMatcher>(Identifier(InvokeFun::Name));
	invoke->policy = SetMatcher::Policy::SOME_ORDERED;
	invoke->matchers.push_back(make_uniq<ExpressionMatcher>(ExpressionClass::BOUND_LAMBDA));
	root = std::move(invoke);
}

unique_ptr<Expression> InvokeInliningRule::Apply(LogicalOperator &, vector<reference<Expression>> &bindings, bool &,
                                                 bool) {
	auto &invoke = bindings[0].get().Cast<BoundFunctionExpression>();
	auto &lambda = bindings[1].get().Cast<BoundLambdaExpression>();
	if (!IsBuiltinInvoke(GetContext(), invoke)) {
		return nullptr;
	}
	InvokeInlining inlining(invoke, lambda);
	if (!inlining.CanInline()) {
		return nullptr;
	}
	return inlining.Inline();
}

} // namespace duckdb


#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/cast/cast_function_set.hpp"
#include "duckdb/optimizer/expression_rewriter.hpp"
#include "duckdb/optimizer/rule/in_clause_simplification.hpp"
#include "duckdb/optimizer/matcher/type_matcher_id.hpp"
#include "duckdb/planner/expression/list.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/common/string_map_set.hpp"
#include "duckdb/common/unordered_set.hpp"

namespace duckdb {

InClauseSimplificationRule::InClauseSimplificationRule(ExpressionRewriter &rewriter) : Rule(rewriter) {
	// match on InClauseExpression that has a ConstantExpression as a check
	auto op = make_uniq<InClauseExpressionMatcher>();
	op->policy = SetMatcher::Policy::SOME;
	root = std::move(op);
}

//! Rewrites CAST(x) IN (constants) for a cast that is invertible for equality: each constant c is replaced by the
//! source value CAST(c) if that value casts back to c, and dropped otherwise, as no source value can match it
static ExpressionPtr SimplifyEqualityCast(ClientContext &context, const BoundOperatorExpression &expr,
                                          const BoundFunctionExpression &cast_expression) {
	auto source_type = BoundCastExpression::SourceType(cast_expression);
	auto &children = expr.GetChildren();
	vector<ExpressionPtr> new_children;
	new_children.push_back(nullptr);
	for (idx_t i = 1; i < children.size(); i++) {
		if (children[i]->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
			return nullptr;
		}
		auto &constant_value = children[i]->Cast<BoundConstantExpression>().GetValue();
		if (constant_value.IsNull()) {
			new_children.push_back(make_uniq<BoundConstantExpression>(Value(source_type)));
			continue;
		}
		auto source_constant =
		    BoundCastExpression::TryInvertConstant(source_type, cast_expression.GetReturnType(), constant_value);
		if (source_constant) {
			new_children.push_back(make_uniq<BoundConstantExpression>(std::move(*source_constant)));
		}
	}
	auto &child = cast_expression.GetChildren()[0];
	if (new_children.size() == 1) {
		D_ASSERT(expr.GetExpressionType() == ExpressionType::COMPARE_IN);
		return ExpressionRewriter::ConstantOrNull(context, child, Value::BOOLEAN(false));
	}
	new_children[0] = child;
	auto result = expr.Copy();
	result->Cast<BoundOperatorExpression>().GetChildrenMutable() = std::move(new_children);
	return std::move(result);
}

ExpressionPtr InClauseSimplificationRule::Apply(LogicalOperator &op,
                                                const vector<reference<const ExpressionPtr>> &bindings, bool is_root) {
	auto &expr = bindings[0].get()->Cast<BoundOperatorExpression>();
	if (!BoundCastExpression::IsCast(*expr.GetChildren()[0])) {
		return nullptr;
	}
	auto &cast_expression = expr.GetChildren()[0]->Cast<BoundFunctionExpression>();
	if (BoundCastExpression::IsTryCast(cast_expression)) {
		// a TRY_CAST turns failing values into NULL, which is lost when the cast is removed
		return nullptr;
	}
	auto target_type = BoundCastExpression::SourceType(cast_expression);
	auto &casts = CastFunctionSet::Get(GetContext());
	if (BoundCastExpression::CastIsInvertibleForEquality(casts, target_type, cast_expression.GetReturnType())) {
		return SimplifyEqualityCast(GetContext(), expr, cast_expression);
	}
	if (BoundCastExpression::Child(cast_expression).GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
		return nullptr;
	}
	//! The goal here is to remove the cast from the probe expression
	//! and apply a cast to the constant expressions. We can only do this
	//! if the semantics do not change, which only happens when BOTH casts
	//! are invertible.
	if (!BoundCastExpression::CastIsInvertible(target_type, cast_expression.GetReturnType()) ||
	    casts.CanOverrideDefaultCast(target_type, cast_expression.GetReturnType())) {
		return nullptr;
	}
	vector<ExpressionPtr> new_children;
	//! The column takes the place of the cast
	new_children.push_back(cast_expression.GetChildren()[0]);
	//! First check if we can cast all children
	for (size_t i = 1; i < expr.GetChildren().size(); i++) {
		if (expr.GetChildren()[i]->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
			return nullptr;
		}
		D_ASSERT(expr.GetChildren()[i]->IsFoldable());
		auto constant_value = ExpressionExecutor::EvaluateScalar(GetContext(), *expr.GetChildren()[i]);
		if (!BoundCastExpression::CastIsInvertible(constant_value.type(), target_type)) {
			return nullptr;
		}
		auto new_constant = constant_value.TryCastAs(GetContext(), target_type);
		if (!new_constant) {
			return nullptr;
		} else {
			auto new_constant_expr = make_uniq<BoundConstantExpression>(std::move(*new_constant));
			new_children.push_back(std::move(new_constant_expr));
		}
	}
	//! We can cast the full list, so the IN works on the column and the new constants
	auto result = expr.Copy();
	result->Cast<BoundOperatorExpression>().GetChildrenMutable() = std::move(new_children);
	return std::move(result);
}

class EnumInProbeMatcher : public ExpressionMatcher {
public:
	EnumInProbeMatcher() : ExpressionMatcher() {
	}

	bool Match(const ExpressionPtr &expr, vector<reference<const ExpressionPtr>> &bindings) override {
		// Support both enum_col IN (...) and enum_col::VARCHAR IN (...).
		if (expr->GetReturnType().id() == LogicalTypeId::ENUM) {
			bindings.push_back(expr);
			return true;
		}
		if (!BoundCastExpression::IsCast(*expr) || expr->GetReturnType() != LogicalType::VARCHAR) {
			return false;
		}
		auto &cast_expr = expr->Cast<BoundFunctionExpression>();
		if (BoundCastExpression::Child(cast_expr).GetReturnType().id() != LogicalTypeId::ENUM) {
			return false;
		}
		bindings.push_back(expr);
		return true;
	}
};

class EnumInConstantMatcher : public ExpressionMatcher {
public:
	EnumInConstantMatcher() : ExpressionMatcher(ExpressionClass::BOUND_CONSTANT) {
	}

	bool Match(const ExpressionPtr &expr, vector<reference<const ExpressionPtr>> &bindings) override {
		if (!ExpressionMatcher::Match(expr, bindings)) {
			return false;
		}
		auto &constant = expr->Cast<BoundConstantExpression>().GetValue();
		if (constant.IsNull() || constant.type().id() == LogicalTypeId::VARCHAR ||
		    constant.type().id() == LogicalTypeId::ENUM) {
			return true;
		}
		bindings.pop_back();
		return false;
	}
};

InEnumSimplificationRule::InEnumSimplificationRule(ExpressionRewriter &rewriter) : Rule(rewriter) {
	// match enum IN constants and enum::VARCHAR IN constants
	auto op = make_uniq<InUniformExpressionMatcher>();

	op->probe_matcher = make_uniq<EnumInProbeMatcher>();
	op->child_matcher = make_uniq<EnumInConstantMatcher>();

	root = std::move(op);
}

static optional_ptr<const ExpressionPtr> GetEnumInProbe(const ExpressionPtr &expr) {
	if (expr->GetReturnType().id() == LogicalTypeId::ENUM) {
		return expr;
	}
	if (!BoundCastExpression::IsCast(*expr) || expr->GetReturnType() != LogicalType::VARCHAR) {
		return nullptr;
	}
	auto &cast_expr = expr->Cast<BoundFunctionExpression>();
	auto &child = cast_expr.GetChildren()[0];
	if (child->GetReturnType().id() != LogicalTypeId::ENUM) {
		return nullptr;
	}
	return child;
}

ExpressionPtr InEnumSimplificationRule::Apply(LogicalOperator &op,
                                              const vector<reference<const ExpressionPtr>> &bindings, bool is_root) {
	auto &expr = bindings[0].get()->Cast<BoundOperatorExpression>();
	auto &children = expr.GetChildren();
	auto enum_expr = GetEnumInProbe(children[0]);
	if (enum_expr == nullptr) {
		return nullptr;
	}
	auto &enum_type = (*enum_expr)->GetReturnType();
	// whether the IN list differs from the list of typed enum constants it is rewritten to
	bool changed = !enum_expr->shares_with(children[0]);

	// Look up the domain for the original ENUM
	string_map_t<uint64_t> enum_domain;
	auto strings = FlatVector::GetData<string_t>(EnumType::GetValuesInsertOrder(enum_type));
	for (uint64_t i = 0; i < EnumType::GetSize(enum_type); ++i) {
		enum_domain[strings[i]] = i;
	}

	vector<ExpressionPtr> in_children;
	in_children.emplace_back(*enum_expr);

	unordered_set<uint64_t> matched_enum_values {};
	for (idx_t i = 1; i < children.size(); ++i) {
		auto &child = *children[i];
		auto &v = child.Cast<BoundConstantExpression>().GetValue();
		changed = changed || v.type() != enum_type;
		if (v.IsNull()) {
			//	Keep NULLs
			in_children.emplace_back(make_uniq<BoundConstantExpression>(Value(enum_type)));
		} else {
			if (v.type().id() != LogicalTypeId::VARCHAR && v.type().id() != LogicalTypeId::ENUM) {
				return nullptr;
			}
			// Check values against the probe enum domain before rebuilding typed enum constants.
			auto s = v.ToString();
			auto it = enum_domain.find(s);
			if (it != enum_domain.end()) {
				//	The literal is in the ENUM domain, so translate it
				in_children.emplace_back(make_uniq<BoundConstantExpression>(Value::ENUM(it->second, enum_type)));
				matched_enum_values.insert(it->second);
			} else {
				// Not in the domain, so ignore it.
				changed = true;
			}
		}
	}

	//	If all ENUM values are present, replace with a constant for non-NULL inputs.
	//	If SOME of them are in the domain, swap out the children for the valid ENUM values.
	if (matched_enum_values.size() == EnumType::GetSize(enum_type)) {
		const bool in_clause = (expr.GetExpressionType() == ExpressionType::COMPARE_IN);
		return rewriter.ConstantOrNull(GetContext(), std::move(in_children[0]), Value::BOOLEAN(in_clause));
	} else if (in_children.size() > 1) {
		if (!changed) {
			return nullptr;
		}
		auto result = expr.Copy();
		result->Cast<BoundOperatorExpression>().GetChildrenMutable() = std::move(in_children);
		return std::move(result);
	} else {
		// constant_or_null(not_in, child[0])
		const bool not_in = (expr.GetExpressionType() == ExpressionType::COMPARE_NOT_IN);
		return rewriter.ConstantOrNull(GetContext(), std::move(in_children[0]), Value::BOOLEAN(not_in));
	}
}

EnumCompareSimplificationRule::EnumCompareSimplificationRule(ExpressionRewriter &rewriter) : Rule(rewriter) {
	// match enum::VARCHAR = string literal
	auto op = make_uniq<ComparisonExpressionMatcher>();
	vector<ExpressionType> types;
	types.emplace_back(ExpressionType::COMPARE_EQUAL);
	types.emplace_back(ExpressionType::COMPARE_NOTEQUAL);
	types.emplace_back(ExpressionType::COMPARE_DISTINCT_FROM);
	types.emplace_back(ExpressionType::COMPARE_NOT_DISTINCT_FROM);
	op->expr_type = make_uniq<ManyExpressionTypeMatcher>(types);

	//	One side must be enum::VARCHAR
	auto cast_matcher = make_uniq<CastExpressionMatcher>();
	cast_matcher->type = make_uniq<SpecificTypeMatcher>(LogicalType::VARCHAR);
	auto enum_matcher = make_uniq<ExpressionMatcher>();
	enum_matcher->type = make_uniq<TypeMatcherId>(LogicalTypeId::ENUM);
	cast_matcher->matcher = std::move(enum_matcher);
	op->matchers.emplace_back(std::move(cast_matcher));

	//	The other must must be a constant string
	auto const_matcher = make_uniq<ExpressionMatcher>(ExpressionClass::BOUND_CONSTANT);
	const_matcher->type = make_uniq<SpecificTypeMatcher>(LogicalType::VARCHAR);
	op->matchers.emplace_back(std::move(const_matcher));

	op->policy = SetMatcher::Policy::UNORDERED;

	root = std::move(op);
}

ExpressionPtr EnumCompareSimplificationRule::Apply(LogicalOperator &op,
                                                   const vector<reference<const ExpressionPtr>> &bindings,
                                                   bool is_root) {
	auto &expr = bindings[0].get()->Cast<BoundFunctionExpression>();

	optional_ptr<const BoundFunctionExpression> cast_expr;
	optional_ptr<const BoundConstantExpression> const_expr;
	idx_t cast_idx = 0;
	if (BoundComparisonExpression::Left(expr).GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
		cast_expr = BoundComparisonExpression::Right(expr).Cast<BoundFunctionExpression>();
		const_expr = BoundComparisonExpression::Left(expr).Cast<BoundConstantExpression>();
		cast_idx = 1;
	} else {
		cast_expr = BoundComparisonExpression::Left(expr).Cast<BoundFunctionExpression>();
		const_expr = BoundComparisonExpression::Right(expr).Cast<BoundConstantExpression>();
	}

	auto &enum_expr = cast_expr->GetChildren()[0];
	auto &enum_type = enum_expr->GetReturnType();

	vector<ExpressionPtr> cmp_children;
	cmp_children.emplace_back(enum_expr);

	auto &v = const_expr->GetValue();
	if (v.IsNull()) {
		//	Keep NULLs
		cmp_children.emplace_back(make_uniq<BoundConstantExpression>(Value(enum_type)));
	} else {
		// Look up the string in the domain for the original ENUM
		const auto s = v.ToString();
		auto strings = FlatVector::GetData<string_t>(EnumType::GetValuesInsertOrder(enum_type));
		for (uint64_t i = 0; i < EnumType::GetSize(enum_type); ++i) {
			if (strings[i] == s) {
				//	The literal is in the ENUM domain, so translate it
				cmp_children.emplace_back(make_uniq<BoundConstantExpression>(Value::ENUM(i, enum_type)));
				if (cast_idx) {
					// Restore the original orientation
					std::swap(cmp_children[0], cmp_children[1]);
				}
				break;
			}
		}
	}

	if (cmp_children.size() == 2) {
		//	In the domain, so rewrite as enum = constant
		auto result = expr.Copy();
		auto &comparison = result->Cast<BoundFunctionExpression>();
		BoundComparisonExpression::LeftMutable(comparison) = std::move(cmp_children[0]);
		BoundComparisonExpression::RightMutable(comparison) = std::move(cmp_children[1]);
		return std::move(result);
	} else {
		//	Not in the domain, so rewrite as ConstantOrNull(enum, ne)
		switch (expr.GetExpressionType()) {
		case ExpressionType::COMPARE_EQUAL:
			return rewriter.ConstantOrNull(GetContext(), std::move(cmp_children[0]), Value::BOOLEAN(false));
		case ExpressionType::COMPARE_NOT_DISTINCT_FROM:
			return make_uniq<BoundConstantExpression>(Value::BOOLEAN(false));
		case ExpressionType::COMPARE_NOTEQUAL:
			return rewriter.ConstantOrNull(GetContext(), std::move(cmp_children[0]), Value::BOOLEAN(true));
		case ExpressionType::COMPARE_DISTINCT_FROM:
			return make_uniq<BoundConstantExpression>(Value::BOOLEAN(true));
		default:
			break;
		}
	}

	return nullptr;
}

} // namespace duckdb

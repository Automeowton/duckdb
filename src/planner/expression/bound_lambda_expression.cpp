#include "duckdb/planner/expression/bound_lambda_expression.hpp"

#include "duckdb/common/serializer/deserializer.hpp"
#include "duckdb/common/serializer/serializer.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/lambda_functions.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_lambdaref_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"

namespace duckdb {

unique_ptr<Expression> LambdaBuilder::AddCapture(unique_ptr<Expression> expr) {
	auto alias = expr->GetAlias();
	auto return_type = expr->GetReturnType();
	auto capture_idx = BoundLambdaExpression::AddCapture(captures, std::move(expr));
	return make_uniq<BoundLambdaRefExpression>(std::move(alias), std::move(return_type), LambdaRefKind::CAPTURE,
	                                           capture_idx);
}

unique_ptr<Expression> LambdaBuilder::AddParameter(Identifier name, LogicalType type) {
	auto parameter_idx = parameter_names.size();
	parameter_names.push_back(name);
	return make_uniq<BoundLambdaRefExpression>(std::move(name), std::move(type), LambdaRefKind::PARAMETER,
	                                           parameter_idx);
}

unique_ptr<BoundLambdaExpression>
BoundLambdaExpression::Build(const std::function<unique_ptr<Expression>(LambdaBuilder &)> &build) {
	LambdaBuilder builder;
	auto body = build(builder);
	if (!body) {
		return nullptr;
	}
	auto result = make_uniq<BoundLambdaExpression>(ExpressionType::LAMBDA, LogicalType::LAMBDA, std::move(body),
	                                               builder.parameter_names.size());
	result->parameter_names = std::move(builder.parameter_names);
	result->captures = std::move(builder.captures);
	return result;
}

idx_t BoundLambdaExpression::AddCapture(vector<unique_ptr<Expression>> &captures, unique_ptr<Expression> expr) {
	if (!expr->IsVolatile()) {
		for (idx_t capture_idx = 0; capture_idx < captures.size(); capture_idx++) {
			if (Expression::Equals(*captures[capture_idx], *expr)) {
				return capture_idx;
			}
		}
	}
	captures.push_back(std::move(expr));
	return captures.size() - 1;
}

static void VerifyLambdaParameterTypes(const Expression &expr, const vector<LogicalType> &parameter_types) {
	if (expr.GetExpressionClass() == ExpressionClass::BOUND_LAMBDA_REF) {
		auto &lambda_ref = expr.Cast<BoundLambdaRefExpression>();
		if (!lambda_ref.IsParameter()) {
			return;
		}
		if (lambda_ref.Index() >= parameter_types.size()) {
			throw InternalException("Reference to parameter %llu of a lambda with %llu parameters", lambda_ref.Index(),
			                        parameter_types.size());
		}
		auto &parameter_type = parameter_types[lambda_ref.Index()];
		if (lambda_ref.GetReturnType() != parameter_type) {
			throw InternalException("The body of a lambda refers to parameter %llu as %s, but the function that "
			                        "takes the lambda provides %s",
			                        lambda_ref.Index(), lambda_ref.GetReturnType().ToString(),
			                        parameter_type.ToString());
		}
		return;
	}
	// a lambda in the body reads these parameters as captures, the parameter references in its body are its own
	ExpressionIterator::EnumerateChildrenSkipLambdaBody(
	    expr, [&](const Expression &child) { VerifyLambdaParameterTypes(child, parameter_types); });
}

void BoundLambdaExpression::VerifyParameterTypes(const vector<LogicalType> &parameter_types) const {
	if (parameter_types.size() != parameter_count) {
		throw InternalException("A lambda with %llu parameters is passed to a function that provides %llu",
		                        parameter_count, parameter_types.size());
	}
	VerifyLambdaParameterTypes(*lambda_expr, parameter_types);
}

//! Whether a function reads the names of its arguments, like struct_pack does for the names of its fields
static bool ReadsArgumentNames(const Expression &expr) {
	if (expr.GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
		return false;
	}
	auto &properties = expr.Cast<BoundFunctionExpression>().Function().GetProperties();
	return properties.GetCaptureArgumentAliases() || properties.RequiresExpressionNames();
}

static void InstantiateLambdaReferences(unique_ptr<Expression> &expr, const BoundLambdaExpression &lambda,
                                        const vector<const_reference<Expression>> &arguments, const bool keep_name) {
	if (expr->GetExpressionClass() == ExpressionClass::BOUND_LAMBDA_REF) {
		auto &lambda_ref = expr->Cast<BoundLambdaRefExpression>();
		auto &captures = lambda.Captures();
		const auto count = lambda_ref.IsParameter() ? arguments.size() : captures.size();
		if (lambda_ref.Index() >= count) {
			throw InternalException("Reference to %s %llu of a lambda with %llu of them",
			                        lambda_ref.IsParameter() ? "parameter" : "capture", lambda_ref.Index(), count);
		}
		auto &source = lambda_ref.IsParameter() ? arguments[lambda_ref.Index()].get() : *captures[lambda_ref.Index()];
		if (source.GetReturnType() != lambda_ref.GetReturnType()) {
			throw InternalException("The body of a lambda refers to %s %llu as %s, but it stands for %s",
			                        lambda_ref.IsParameter() ? "parameter" : "capture", lambda_ref.Index(),
			                        lambda_ref.GetReturnType().ToString(), source.GetReturnType().ToString());
		}
		auto replacement = source.Copy();
		if (keep_name && lambda_ref.HasAlias()) {
			// the function around the reference has read this name, e.g. as the name of a field
			replacement->SetAlias(lambda_ref.GetAlias());
		}
		// the references in the replacement are those of the scope around this lambda: they stay
		expr = std::move(replacement);
		return;
	}
	const bool reads_names = ReadsArgumentNames(*expr);
	// a lambda in the body reads the references of this lambda in its captures, those in its body are its own
	ExpressionIterator::EnumerateChildrenSkipLambdaBody(*expr, [&](unique_ptr<Expression> &child) {
		InstantiateLambdaReferences(child, lambda, arguments, reads_names);
	});
}

unique_ptr<Expression> BoundLambdaExpression::Instantiate(const vector<const_reference<Expression>> &arguments) const {
	if (arguments.size() != parameter_count) {
		throw InternalException("A lambda with %llu parameters is instantiated with %llu arguments", parameter_count,
		                        arguments.size());
	}
	auto result = lambda_expr->Copy();
	InstantiateLambdaReferences(result, *this, arguments, false);
	return result;
}

BoundLambdaExpression::BoundLambdaExpression(ExpressionType type_p, LogicalType return_type_p,
                                             unique_ptr<Expression> lambda_expr_p, idx_t parameter_count_p)
    : Expression(type_p, ExpressionClass::BOUND_LAMBDA, std::move(return_type_p)),
      lambda_expr(std::move(lambda_expr_p)), parameter_count(parameter_count_p) {
}

LogicalType BoundLambdaExpression::GetCaptureType() const {
	auto capture_types = vector<LogicalType>::WithCapacity(captures.size());
	for (auto &capture : captures) {
		capture_types.push_back(capture->GetReturnType());
	}
	return LogicalType::TUPLE(std::move(capture_types));
}

bool BoundLambdaExpression::IsScalar() const {
	for (auto &capture : captures) {
		if (!capture->IsScalar()) {
			return false;
		}
	}
	return true;
}

bool BoundLambdaExpression::IsFoldable() const {
	// a body with side effects has to run for every row
	if (lambda_expr->IsVolatile()) {
		return false;
	}
	for (auto &capture : captures) {
		if (!capture->IsFoldable()) {
			return false;
		}
	}
	return true;
}

string BoundLambdaExpression::ToString() const {
	if (parameter_names.empty()) {
		// we do not know the parameter names, e.g. for an internally synthesized lambda
		return lambda_expr->ToString();
	}
	auto parameters = StringUtil::Join(parameter_names, parameter_names.size(), ", ",
	                                   [](const Identifier &name) { return name.GetIdentifierName(); });
	return "lambda " + parameters + ": " + lambda_expr->ToString();
}

bool BoundLambdaExpression::Equals(const BaseExpression &other_p) const {
	if (!Expression::Equals(other_p)) {
		return false;
	}
	auto &other = other_p.Cast<BoundLambdaExpression>();
	if (!Expression::Equals(*lambda_expr, *other.lambda_expr)) {
		return false;
	}
	if (!Expression::ListEquals(captures, other.captures)) {
		return false;
	}
	if (parameter_count != other.parameter_count) {
		return false;
	}
	return true;
}

unique_ptr<Expression> BoundLambdaExpression::Copy() const {
	auto copy = make_uniq<BoundLambdaExpression>(type, return_type, lambda_expr->Copy(), parameter_count);
	copy->parameter_names = parameter_names;
	for (auto &capture : captures) {
		copy->captures.push_back(capture->Copy());
	}
	return std::move(copy);
}

void BoundLambdaExpression::Serialize(Serializer &serializer) const {
	Expression::Serialize(serializer);
	serializer.WriteProperty<LogicalType>(200, "return_type", return_type);
	{
		// versions before v2.1.0 read the references of the body as positions in the input chunk of this lambda
		LegacyLambdaBody body(serializer.GetSerializationData(), parameter_count);
		serializer.WritePropertyWithDefault<unique_ptr<Expression>>(201, "lambda_expr", lambda_expr);
	}
	/* [Deleted] (vector<unique_ptr<Expression>>) "deprecated_captures" */
	serializer.WritePropertyWithDefault<idx_t>(203, "parameter_count", parameter_count);
	serializer.WritePropertyWithDefault<vector<Identifier>>(204, "parameter_names", parameter_names);
	if (serializer.ShouldSerialize(StorageVersion::V2_1_0)) {
		serializer.WritePropertyWithDefault<vector<unique_ptr<Expression>>>(205, "captures", captures);
	}
}

unique_ptr<Expression> BoundLambdaExpression::Deserialize(Deserializer &deserializer) {
	auto return_type = deserializer.ReadProperty<LogicalType>(200, "return_type");
	auto lambda_expr = deserializer.ReadPropertyWithDefault<unique_ptr<Expression>>(201, "lambda_expr");
	deserializer.ReadDeletedProperty<vector<unique_ptr<Expression>>>(202, "deprecated_captures");
	auto parameter_count = deserializer.ReadPropertyWithDefault<idx_t>(203, "parameter_count");
	auto result = make_uniq<BoundLambdaExpression>(deserializer.Get<ExpressionType>(), std::move(return_type),
	                                               std::move(lambda_expr), parameter_count);
	deserializer.ReadPropertyWithDefault<vector<Identifier>>(204, "parameter_names", result->parameter_names);
	deserializer.ReadPropertyWithDefault<vector<unique_ptr<Expression>>>(205, "captures", result->captures);
	return std::move(result);
}

} // namespace duckdb

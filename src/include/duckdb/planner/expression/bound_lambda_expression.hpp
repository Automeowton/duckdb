//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/expression/bound_lambda_expression.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/planner/expression.hpp"

#include <functional>

namespace duckdb {

//! LambdaBuilder hands out the references to the parameters and captures of a lambda while its body is built, see
//! BoundLambdaExpression::Build. Parameters and captures can be added in any order
class LambdaBuilder {
	friend class BoundLambdaExpression;

public:
	LambdaBuilder(const LambdaBuilder &) = delete;
	LambdaBuilder &operator=(const LambdaBuilder &) = delete;

public:
	//! Adds an outer-scope expression to the captures, unless an equal one is there, and returns the reference to it.
	//! The expression is evaluated in the scope of the function that takes the lambda: it must not refer to the
	//! parameters or captures of the lambda that is being built. It can refer to those of an enclosing lambda
	unique_ptr<Expression> AddCapture(unique_ptr<Expression> expr);
	//! Declares the next parameter and returns the reference to it. The parameters are numbered in the order of these
	//! calls, which has to be the order in which the function that takes the lambda provides them, with the types
	//! that it provides. A parameter that the body does not use is declared as well. Copy the reference to use the
	//! parameter more than once
	unique_ptr<Expression> AddParameter(Identifier name, LogicalType type);

private:
	LambdaBuilder() = default;

private:
	vector<unique_ptr<Expression>> captures;
	vector<Identifier> parameter_names;
};

class BoundLambdaExpression : public Expression {
public:
	static constexpr const ExpressionClass TYPE = ExpressionClass::BOUND_LAMBDA;

public:
	BoundLambdaExpression(ExpressionType type_p, LogicalType return_type_p, unique_ptr<Expression> lambda_expr_p,
	                      idx_t parameter_count_p);

public:
	//! Builds a lambda: the callback declares the parameters and captures through the builder, and returns the body
	//! that refers to them. Returns nullptr if the callback returns nullptr, which abandons the build: the
	//! expressions that it moved into LambdaBuilder::AddCapture are gone
	static unique_ptr<BoundLambdaExpression> Build(const std::function<unique_ptr<Expression>(LambdaBuilder &)> &build);

	//! Returns the index among the captures of the capture that stands for an outer-scope expression. That is a
	//! capture that equals the expression, otherwise the expression is added. A volatile expression is always
	//! added, because every capture of it is a separate evaluation
	static idx_t AddCapture(vector<unique_ptr<Expression>> &captures, unique_ptr<Expression> expr);

	//! Verifies that the body refers to the parameters with the types of the vectors that the function executing
	//! the body provides for them, in the order of the parameters
	void VerifyParameterTypes(const vector<LogicalType> &parameter_types) const;

	//! Returns a copy of the body with the arguments in place of the parameters and the captured expressions in place
	//! of the captures, also in the captures of the lambdas in the body. The result does not refer to this lambda.
	//! An argument is evaluated where its parameter is referred to: the caller decides whether that is the same
	unique_ptr<Expression> Instantiate(const vector<const_reference<Expression>> &arguments) const;

	const unique_ptr<Expression> &LambdaExpr() const {
		return lambda_expr;
	}
	unique_ptr<Expression> &LambdaExprMutable() {
		return lambda_expr;
	}
	const vector<unique_ptr<Expression>> &Captures() const {
		return captures;
	}
	vector<unique_ptr<Expression>> &CapturesMutable() {
		return captures;
	}
	idx_t ParameterCount() const {
		return parameter_count;
	}
	idx_t &ParameterCountMutable() {
		return parameter_count;
	}
	const vector<Identifier> &ParameterNames() const {
		return parameter_names;
	}
	void SetParameterNames(vector<Identifier> names) {
		parameter_names = std::move(names);
	}

	//! The type of the vector that holds the captures in the argument slot of the lambda: a TUPLE of the captures
	LogicalType GetCaptureType() const;

	//! Whether the function that takes the lambda can be evaluated without an input: that depends on the captures,
	//! the parameters are not an input of that function. A lambda with a volatile body is not foldable
	bool IsScalar() const override;
	bool IsFoldable() const override;

	string ToString() const override;
	bool Equals(const BaseExpression &other) const override;
	unique_ptr<Expression> Copy() const override;

	void Serialize(Serializer &serializer) const override;
	static unique_ptr<Expression> Deserialize(Deserializer &deserializer);

private:
	//! The lambda expression that we'll use in the expression executor during execution
	unique_ptr<Expression> lambda_expr;
	//! The column references, parameters and outer lambda parameters that the lambda expression refers to. They
	//! are evaluated in the scope of the function the lambda is passed to, which finds them as a TUPLE in the
	//! argument slot of the lambda
	vector<unique_ptr<Expression>> captures;
	//! The number of lhs parameters of the lambda function
	idx_t parameter_count;
	//! The names of the lhs parameters, purely for display - they do not take part in Equals, because two
	//! lambdas that differ only in their parameter names are the same expression. Can be empty, in which case
	//! ToString falls back to printing only the body
	vector<Identifier> parameter_names;
};
} // namespace duckdb

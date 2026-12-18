//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/expression/bound_lambda_expression.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/planner/expression.hpp"

namespace duckdb {

class BoundLambdaExpression : public Expression {
public:
	static constexpr const ExpressionClass TYPE = ExpressionClass::BOUND_LAMBDA;

public:
	BoundLambdaExpression(ExpressionType type_p, LogicalType return_type_p, ExpressionPtr lambda_expr_p,
	                      idx_t parameter_count_p);

public:
	const ExpressionPtr &LambdaExpr() const {
		return lambda_expr;
	}
	ExpressionPtr &LambdaExprMutable() {
		return lambda_expr;
	}
	const vector<ExpressionPtr> &Captures() const {
		return captures;
	}
	vector<ExpressionPtr> &CapturesMutable() {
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

	string ToString() const override;
	bool Equals(const BaseExpression &other) const override;
	unique_ptr<Expression> Copy() const override;

	void Serialize(Serializer &serializer) const override;
	static ExpressionPtr Deserialize(Deserializer &deserializer);

private:
	//! The lambda expression that we'll use in the expression executor during execution
	ExpressionPtr lambda_expr;
	//! The column references, parameters and outer lambda parameters that the lambda expression refers to. They
	//! are evaluated in the scope of the function the lambda is passed to, which finds them as a TUPLE in the
	//! argument slot of the lambda
	vector<ExpressionPtr> captures;
	//! The number of lhs parameters of the lambda function
	idx_t parameter_count;
	//! The names of the lhs parameters, purely for display - they do not take part in Equals, because two
	//! lambdas that differ only in their parameter names are the same expression. Can be empty, in which case
	//! ToString falls back to printing only the body
	vector<Identifier> parameter_names;
};
} // namespace duckdb

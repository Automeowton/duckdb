//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/expression/bound_function_expression.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/function/scalar_function.hpp"
#include "duckdb/planner/expression.hpp"

namespace duckdb {
class ScalarFunctionCatalogEntry;

//! Represents a function call that has been bound to a base function
class BoundFunctionExpression : public Expression {
public:
	static constexpr const ExpressionClass TYPE = ExpressionClass::BOUND_FUNCTION;

public:
	BoundFunctionExpression(BoundScalarFunction bound_function, vector<ExpressionPtr> arguments,
	                        cow_ptr<FunctionData> bind_info, bool is_operator = false, Identifier alias = Identifier(),
	                        QueryLocation location = QueryLocation());

public:
	const BoundScalarFunction &Function() const {
		return function;
	}
	BoundScalarFunction &FunctionMutable() {
		return function;
	}
	const vector<ExpressionPtr> &GetChildren() const {
		return children;
	}
	vector<ExpressionPtr> &GetChildrenMutable() {
		return children;
	}
	const cow_ptr<FunctionData> &BindInfo() const {
		return bind_info;
	}
	cow_ptr<FunctionData> &BindInfoMutable() {
		return bind_info;
	}
	bool IsOperator() const {
		return is_operator;
	}
	bool &IsOperatorMutable() {
		return is_operator;
	}
	bool RequiresOrderedExecution() const;

	bool IsVolatile() const override;
	bool IsConsistent() const override;
	bool IsFoldable() const override;
	bool CanThrow() const override;
	bool RequiresRebind() const override;
	string ToString() const override;
	bool PropagatesNullValues() const override;
	hash_t Hash() const override;
	bool Equals(const BaseExpression &other) const override;

	unique_ptr<Expression> Copy() const override;
	//! Creates this expression with another function and bind data, the children are moved out of this expression
	ExpressionPtr ReplaceFunction(BoundScalarFunction new_function, cow_ptr<FunctionData> new_bind_info);
	//! Creates this expression with another function, the children are moved out of this expression
	ExpressionPtr ReplaceFunction(BoundScalarFunction new_function);
	void Verify() const override;

	void Serialize(Serializer &serializer) const override;
	static ExpressionPtr Deserialize(Deserializer &deserializer);

private:
	static ExpressionType GetFunctionExpressionType(const BoundScalarFunction &bound_function,
	                                                const vector<ExpressionPtr> &arguments,
	                                                optional_ptr<const FunctionData> bind_info);

private:
	//! The bound function expression
	BoundScalarFunction function;
	//! List of child-expressions of the function
	vector<ExpressionPtr> children;
	//! The bound function data (if any)
	cow_ptr<FunctionData> bind_info;
	//! Whether or not the function is an operator, only used for rendering
	bool is_operator;
};

} // namespace duckdb

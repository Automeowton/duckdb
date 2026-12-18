//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/expression/bound_operator_expression.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/planner/expression.hpp"

namespace duckdb {

class BoundOperatorExpression : public Expression {
public:
	static constexpr const ExpressionClass TYPE = ExpressionClass::BOUND_OPERATOR;

public:
	BoundOperatorExpression(ExpressionType type, LogicalType return_type);
	BoundOperatorExpression(ExpressionType type, LogicalType return_type, ExpressionPtr child);
	BoundOperatorExpression(ExpressionType type, LogicalType return_type, ExpressionPtr left, ExpressionPtr right);
	BoundOperatorExpression(ExpressionType type, LogicalType return_type, vector<ExpressionPtr> children);

public:
	const vector<ExpressionPtr> &GetChildren() const {
		return children;
	}
	vector<ExpressionPtr> &GetChildrenMutable() {
		return children;
	}
	string ToString() const override;

	bool Equals(const BaseExpression &other) const override;

	unique_ptr<Expression> Copy() const override;

	void Serialize(Serializer &serializer) const override;
	static ExpressionPtr Deserialize(Deserializer &deserializer);

private:
	vector<ExpressionPtr> children;
};
} // namespace duckdb

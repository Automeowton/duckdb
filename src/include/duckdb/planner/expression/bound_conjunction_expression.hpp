//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/expression/bound_conjunction_expression.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/planner/expression.hpp"

namespace duckdb {

class BoundConjunctionExpression : public Expression {
public:
	static constexpr const ExpressionClass TYPE = ExpressionClass::BOUND_CONJUNCTION;

public:
	explicit BoundConjunctionExpression(ExpressionType type);
	BoundConjunctionExpression(ExpressionType type, ExpressionPtr left, ExpressionPtr right);

	//! Returns a lone child as is
	static ExpressionPtr Create(ExpressionType type, vector<ExpressionPtr> children);

public:
	const vector<ExpressionPtr> &GetChildren() const {
		return children;
	}
	vector<ExpressionPtr> &GetChildrenMutable() {
		return children;
	}
	string ToString() const override;

	bool Equals(const BaseExpression &other) const override;

	bool PropagatesNullValues() const override;

	unique_ptr<Expression> Copy() const override;

	void Serialize(Serializer &serializer) const override;
	static ExpressionPtr Deserialize(Deserializer &deserializer);

private:
	vector<ExpressionPtr> children;
};
} // namespace duckdb

//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/expression/bound_comparison_expression.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/planner/expression.hpp"

namespace duckdb {

class LegacyBoundComparisonExpression : public Expression {
public:
	static constexpr const ExpressionClass TYPE = ExpressionClass::LEGACY_BOUND_COMPARISON;

public:
	LegacyBoundComparisonExpression(ExpressionType type, ExpressionPtr left, ExpressionPtr right);

	ExpressionPtr left;
	ExpressionPtr right;

public:
	string ToString() const override;

	bool Equals(const BaseExpression &other) const override;
	unique_ptr<Expression> Copy() const override;

	void Serialize(Serializer &serializer) const override;
	static ExpressionPtr Deserialize(Deserializer &deserializer);

	static ExpressionPtr DeserializeLegacyExpression(ExpressionType type, ExpressionPtr left, ExpressionPtr right);
};
} // namespace duckdb

//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/expression/bound_case_expression.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/planner/expression.hpp"

namespace duckdb {

//! Reads the innermost active CASE operand. Its value is scoped to that CASE's body:
//! optimizers moving a subtree out of the body must keep any free operand references in scope.
//! A nested CASE evaluates its own operand in the enclosing scope before entering its body.
class BoundCaseOperandExpression : public Expression {
public:
	static constexpr const ExpressionClass TYPE = ExpressionClass::BOUND_CASE_OPERAND;

	static bool HasFreeReference(const Expression &expr);

	explicit BoundCaseOperandExpression(LogicalType type)
	    : Expression(ExpressionType::CASE_OPERAND, TYPE, std::move(type)) {
	}
	bool IsFoldable() const override {
		return false;
	}
	bool IsScalar() const override {
		return false;
	}
	string ToString() const override {
		return "<case operand>";
	}
	unique_ptr<Expression> Copy() const override {
		auto result = make_uniq<BoundCaseOperandExpression>(return_type);
		result->CopyProperties(*this);
		return std::move(result);
	}
	void Serialize(Serializer &serializer) const override;
	static ExpressionPtr Deserialize(Deserializer &deserializer);
};

struct BoundCaseCheck {
	ExpressionPtr when_expr;
	ExpressionPtr then_expr;

	void Serialize(Serializer &serializer) const;
	static BoundCaseCheck Deserialize(Deserializer &deserializer);
};

class BoundCaseExpression : public Expression {
public:
	static constexpr const ExpressionClass TYPE = ExpressionClass::BOUND_CASE;

public:
	explicit BoundCaseExpression(LogicalType type);
	BoundCaseExpression(ExpressionPtr when_expr, ExpressionPtr then_expr, ExpressionPtr else_expr);

public:
	bool UseLegacySerialization() const {
		return operand != nullptr;
	}
	void LegacySerialize(Serializer &serializer) const;
	const ExpressionPtr &Operand() const {
		return operand;
	}
	ExpressionPtr &OperandMutable() {
		return operand;
	}
	const vector<BoundCaseCheck> &CaseChecks() const {
		return case_checks;
	}
	vector<BoundCaseCheck> &CaseChecksMutable() {
		return case_checks;
	}
	const Expression &Else() const {
		return *else_expr;
	}
	const ExpressionPtr &ElseExpression() const {
		return else_expr;
	}
	ExpressionPtr &ElseMutable() {
		return else_expr;
	}

public:
	string ToString() const override;

	bool Equals(const BaseExpression &other) const override;

	unique_ptr<Expression> Copy() const override;

	void Serialize(Serializer &serializer) const override;
	static ExpressionPtr Deserialize(Deserializer &deserializer);

private:
	ExpressionPtr operand;
	vector<BoundCaseCheck> case_checks;
	ExpressionPtr else_expr;
};
} // namespace duckdb

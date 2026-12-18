//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/expression.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/atomic.hpp"
#include "duckdb/parser/base_expression.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/planner/expression_ptr.hpp"

namespace duckdb {
class BaseStatistics;
class ClientContext;

//!  The Expression class represents a bound Expression with a return type
class Expression : public BaseExpression {
public:
	Expression(ExpressionType type, ExpressionClass expression_class, LogicalType return_type);
	~Expression() override;

protected:
	//! The return type of the expression
	LogicalType return_type;

protected:
	//! Expression statistics (if any) - ONLY USED FOR VERIFICATION
	unique_ptr<BaseStatistics> verification_stats;

private:
	//! The number of expressions that hold verification statistics: without any, a copy shares all its children
	static atomic<idx_t> verification_stats_count;

public:
	const LogicalType &GetReturnType() const {
		return return_type;
	}
	virtual void SetReturnType(LogicalType type) {
		return_type = std::move(type);
	}

	//! Preserve the SQL result type when replacing an expression with an equivalent value.
	static ExpressionPtr PreserveReturnType(const LogicalType &type, ExpressionPtr replacement);

	const unique_ptr<BaseStatistics> &GetVerificationStats() const {
		return verification_stats;
	}
	void SetVerificationStats(unique_ptr<BaseStatistics> stats);
	//! Returns the expression as a child of a copy: it is shared, unless it holds verification statistics, which only
	//! hold where they were set and are not kept by a copy
	static ExpressionPtr CopyShared(const ExpressionPtr &expr);
	static vector<ExpressionPtr> CopyShared(const vector<ExpressionPtr> &expressions);

	bool IsAggregate() const override;
	bool IsWindow() const override;
	bool HasSubquery() const override;
	bool IsScalar() const override;
	bool HasParameter() const override;

	virtual bool IsVolatile() const;
	//! Whether the expression returns the same result for the same input within a query
	virtual bool IsConsistent() const;
	virtual bool PropagatesNullValues() const;
	virtual bool IsFoldable() const;
	virtual bool CanThrow() const;
	//! Whether a function or a cast of the expression can return another result in another query, so a statement that
	//! contains it must be bound again
	virtual bool RequiresRebind() const;

	hash_t Hash() const override;

	bool Equals(const BaseExpression &other) const override {
		if (!BaseExpression::Equals(other)) {
			return false;
		}
		return return_type == reinterpret_cast<const Expression &>(other).return_type;
	}
	static bool Equals(const Expression &left, const Expression &right) {
		return left.Equals(right);
	}
	static bool Equals(const ExpressionPtr &left, const ExpressionPtr &right);
	static bool ListEquals(const vector<ExpressionPtr> &left, const vector<ExpressionPtr> &right);
	//! Create a copy of this expression node - the copy shares the child expressions and holds no verification
	//! statistics
	virtual unique_ptr<Expression> Copy() const = 0;

	virtual void Serialize(Serializer &serializer) const;
	static ExpressionPtr Deserialize(Deserializer &deserializer);

protected:
	//! Copy base Expression properties from another expression to this one,
	//! used in Copy method
	void CopyProperties(const Expression &other);
};

} // namespace duckdb

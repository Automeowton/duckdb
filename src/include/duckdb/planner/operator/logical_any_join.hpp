//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/operator/logical_any_join.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/parser/parsed_expression.hpp"
#include "duckdb/planner/operator/logical_join.hpp"
#include "duckdb/planner/logical_operator_ptr.hpp"

namespace duckdb {

//! LogicalAnyJoin represents a join with an arbitrary expression as JoinCondition
class LogicalAnyJoin : public LogicalJoin {
public:
	static constexpr const LogicalOperatorType TYPE = LogicalOperatorType::LOGICAL_ANY_JOIN;

public:
	explicit LogicalAnyJoin(JoinType type);
	//! Convert a stable, non-volatile ANY join into a comparison join when possible.
	static void TrySpecialize(LogicalOperatorPtr &op);

	//! The JoinCondition on which this join is performed
	ExpressionPtr condition;

public:
	InsertionOrderPreservingMap<string> ParamsToString() const override;

	unique_ptr<LogicalOperator> Copy() const override {
		return make_uniq<LogicalAnyJoin>(*this);
	}
	void Serialize(Serializer &serializer) const override;
	static LogicalOperatorPtr Deserialize(Deserializer &deserializer);
};

} // namespace duckdb

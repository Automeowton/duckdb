//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/operator/logical_cross_product.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/planner/operator/logical_unconditional_join.hpp"
#include "duckdb/planner/logical_operator_ptr.hpp"

namespace duckdb {

//! LogicalCrossProduct represents a cross product between two relations
class LogicalCrossProduct : public LogicalUnconditionalJoin {
	LogicalCrossProduct() : LogicalUnconditionalJoin(LogicalOperatorType::LOGICAL_CROSS_PRODUCT) {};

public:
	static constexpr const LogicalOperatorType TYPE = LogicalOperatorType::LOGICAL_CROSS_PRODUCT;

public:
	LogicalCrossProduct(LogicalOperatorPtr left, LogicalOperatorPtr right);

public:
	static LogicalOperatorPtr Create(LogicalOperatorPtr left, LogicalOperatorPtr right);

	unique_ptr<LogicalOperator> Copy() const override {
		return make_uniq<LogicalCrossProduct>(*this);
	}
	void Serialize(Serializer &serializer) const override;
	static LogicalOperatorPtr Deserialize(Deserializer &deserializer);
};
} // namespace duckdb

//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/operator/logical_filter.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/planner/logical_operator.hpp"

namespace duckdb {

//! LogicalFilter represents a filter operation (e.g. WHERE or HAVING clause)
class LogicalFilter : public LogicalOperator {
public:
	LogicalPlanSQLExportResult ToSQL(LogicalPlanSQLExportContext &context,
	                                 const LogicalPlanVerificationPath &path) override;

	static constexpr const LogicalOperatorType TYPE = LogicalOperatorType::LOGICAL_FILTER;

public:
	explicit LogicalFilter(ExpressionPtr expression);
	LogicalFilter();

	vector<ProjectionIndex> projection_map;

public:
	vector<ColumnBinding> GetColumnBindings() const override;

	bool HasProjectionMap() const override {
		return !projection_map.empty();
	}

	unique_ptr<LogicalOperator> Copy() const override {
		return make_uniq<LogicalFilter>(*this);
	}
	void Serialize(Serializer &serializer) const override;
	static LogicalOperatorPtr Deserialize(Deserializer &deserializer);

	bool SplitPredicates() {
		return SplitPredicates(expressions);
	}
	//! Splits up the predicates of the LogicalFilter into a set of predicates
	//! separated by AND Returns whether or not any splits were made
	static bool SplitPredicates(vector<ExpressionPtr> &expressions);

protected:
	void ResolveTypes() override;
};

} // namespace duckdb

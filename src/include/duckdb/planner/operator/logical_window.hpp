//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/operator/logical_window.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/planner/logical_operator.hpp"
#include "duckdb/planner/bound_result_modifier.hpp"

namespace duckdb {
class Binder;

//! LogicalAggregate represents an aggregate operation with (optional) GROUP BY
//! operator.
class LogicalWindow : public LogicalOperator {
public:
	LogicalPlanSQLExportResult ToSQL(LogicalPlanSQLExportContext &context,
	                                 const LogicalPlanVerificationPath &path) override;

	static constexpr const LogicalOperatorType TYPE = LogicalOperatorType::LOGICAL_WINDOW;

public:
	LogicalWindow(TableIndex window_index, optional_idx partition_limit)
	    : LogicalOperator(LogicalOperatorType::LOGICAL_WINDOW), window_index(window_index),
	      partition_limit(partition_limit) {
	}

	TableIndex window_index;

	//! The maximum number of rows to return per partition
	optional_idx partition_limit;

public:
	vector<ColumnBinding> GetColumnBindings() const override;

	unique_ptr<LogicalOperator> Copy() const override {
		return make_uniq<LogicalWindow>(*this);
	}
	void Serialize(Serializer &serializer) const override;
	static LogicalOperatorPtr Deserialize(Deserializer &deserializer);
	vector<TableIndex> GetTableIndex() const override;
	string GetName() const override;
	InsertionOrderPreservingMap<string> ParamsToString() const override;

	//! Creates a window that numbers the rows of the child
	static unique_ptr<LogicalWindow> CreateRowNumberWindow(Binder &binder, LogicalOperatorPtr child,
	                                                       TableIndex table_index,
	                                                       vector<ExpressionPtr> partitions = {},
	                                                       vector<BoundOrderByNode> orders = {});

protected:
	void ResolveTypes() override;
};
} // namespace duckdb

//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/operator/logical_recursive_cte.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/planner/operator/logical_cte.hpp"
#include "duckdb/planner/logical_operator.hpp"
#include "duckdb/planner/binder.hpp"

namespace duckdb {

class LogicalRecursiveCTE : public LogicalCTE {
	LogicalRecursiveCTE();

public:
	LogicalPlanSQLExportResult ToSQL(LogicalPlanSQLExportContext &context,
	                                 const LogicalPlanVerificationPath &path) override;

	static constexpr const LogicalOperatorType TYPE = LogicalOperatorType::LOGICAL_RECURSIVE_CTE;

public:
	LogicalRecursiveCTE(Identifier ctename_p, TableIndex table_index, idx_t column_count, bool union_all,
	                    vector<ExpressionPtr> key_targets, LogicalOperatorPtr top, LogicalOperatorPtr bottom);

	bool union_all;
	// Flag if recurring table is referenced, if not we do not copy ht into ColumnDataCollection
	bool ref_recurring;
	vector<ExpressionPtr> key_targets;
	vector<ExpressionPtr> payload_aggregates;
	vector<LogicalType> internal_types;

public:
	InsertionOrderPreservingMap<string> ParamsToString() const override;

	vector<ColumnBinding> GetColumnBindings() const override {
		return GenerateColumnBindings(table_index, column_count);
	}

	unique_ptr<LogicalOperator> Copy() const override {
		return make_uniq<LogicalRecursiveCTE>(*this);
	}
	void Serialize(Serializer &serializer) const override;
	static LogicalOperatorPtr Deserialize(Deserializer &deserializer);

	vector<TableIndex> GetTableIndex() const override;
	string GetName() const override;

private:
	friend class LogicalPlanSQLExportContext;
	LogicalPlanVerificationResult<LogicalPlanSQLExportRelation>
	ExportSQLDefinition(LogicalPlanSQLExportContext &context, const LogicalPlanVerificationPath &path,
	                    const Identifier &name);

protected:
	void ResolveTypes() override;
};
} // namespace duckdb

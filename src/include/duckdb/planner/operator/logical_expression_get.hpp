//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/operator/logical_expression_get.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/planner/logical_operator.hpp"

namespace duckdb {

struct LogicalPlanSQLExportField;

//! LogicalExpressionGet represents a scan operation over a set of to-be-executed expressions
class LogicalExpressionGet : public LogicalOperator {
public:
	LogicalPlanSQLExportResult ToSQL(LogicalPlanSQLExportContext &context,
	                                 const LogicalPlanVerificationPath &path) override;

	static constexpr const LogicalOperatorType TYPE = LogicalOperatorType::LOGICAL_EXPRESSION_GET;

public:
	LogicalExpressionGet(TableIndex table_index, vector<LogicalType> types, vector<vector<ExpressionPtr>> expressions)
	    : LogicalOperator(LogicalOperatorType::LOGICAL_EXPRESSION_GET), table_index(table_index),
	      expr_types(std::move(types)), expressions(std::move(expressions)) {
	}

	//! The table index in the current bind context
	TableIndex table_index;
	//! The types of the expressions
	vector<LogicalType> expr_types;
	//! The set of expressions
	vector<vector<ExpressionPtr>> expressions;

public:
	vector<ColumnBinding> GetColumnBindings() const override {
		return GenerateColumnBindings(table_index, expr_types.size());
	}

	unique_ptr<LogicalOperator> Copy() const override {
		return make_uniq<LogicalExpressionGet>(*this);
	}
	void Serialize(Serializer &serializer) const override;
	static LogicalOperatorPtr Deserialize(Deserializer &deserializer);
	idx_t EstimateCardinality(ClientContext &context) override {
		return expressions.size();
	}
	vector<TableIndex> GetTableIndex() const override;
	string GetName() const override;

private:
	LogicalPlanVerificationResult<LogicalPlanSQLExportRelation>
	ExportSQLInput(LogicalPlanSQLExportContext &context, const LogicalPlanVerificationPath &path,
	               vector<LogicalPlanSQLExportField> fields);

protected:
	void ResolveTypes() override {
		// types are resolved in the constructor
		this->types = expr_types;
	}
};
} // namespace duckdb

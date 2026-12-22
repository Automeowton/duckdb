//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/operator/logical_explain.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/parser/statement/explain_statement.hpp"
#include "duckdb/planner/logical_operator.hpp"

namespace duckdb {

class LogicalExplain : public LogicalOperator {
	explicit LogicalExplain(ExplainType explain_type)
	    : LogicalOperator(LogicalOperatorType::LOGICAL_EXPLAIN), explain_type(explain_type) {};

public:
	static constexpr const LogicalOperatorType TYPE = LogicalOperatorType::LOGICAL_EXPLAIN;

public:
	LogicalExplain(LogicalOperatorPtr plan, ExplainType explain_type, const ProfilerPrintFormat &format);

	ExplainType explain_type;
	ProfilerPrintFormat format;
	string physical_plan;
	string logical_plan_unopt;
	string logical_plan_opt;
	vector<Identifier> sql_output_names;
	bool allow_unsupported_sql = false;

public:
	unique_ptr<LogicalOperator> Copy() const override {
		return make_uniq<LogicalExplain>(*this);
	}
	void Serialize(Serializer &serializer) const override;
	static LogicalOperatorPtr Deserialize(Deserializer &deserializer);

	LogicalOperatorPtr CreateSQLResult(ClientContext &context, TableIndex table_index);

	idx_t EstimateCardinality(ClientContext &context) override;
	bool SupportSerialization() const override;

protected:
	void ResolveTypes() override;
	vector<ColumnBinding> GetColumnBindings() const override;
};
} // namespace duckdb

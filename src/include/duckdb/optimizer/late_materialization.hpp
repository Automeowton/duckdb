//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/late_materialization.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/constants.hpp"
#include "duckdb/optimizer/remove_unused_columns.hpp"
#include "duckdb/common/table_column.hpp"
#include "duckdb/planner/logical_operator_ptr.hpp"

namespace duckdb {
class LogicalOperator;
class LogicalGet;
class LogicalLimit;
class Optimizer;

//! Transform
class LateMaterialization : public BaseColumnPruner {
public:
	explicit LateMaterialization(Optimizer &optimizer);

	LogicalOperatorPtr Optimize(LogicalOperatorPtr op);

private:
	bool TryLateMaterialization(LogicalOperatorPtr &op);

	unique_ptr<LogicalGet> ConstructLHS(const LogicalGet &get);
	vector<ColumnBinding> ConstructRHS(LogicalOperatorPtr &op);
	vector<idx_t> GetOrInsertRowIds(const LogicalGet &get);

	void ReplaceTopLevelTableIndex(LogicalOperator &op, TableIndex new_index);
	void ReplaceTableReferences(ExpressionPtr &expr, TableIndex new_table_index);
	ExpressionPtr GetExpression(const LogicalOperator &op, ProjectionIndex column_index);
	void ReplaceExpressionReferences(const LogicalOperator &next_op, ExpressionPtr &expr);
	bool OptimizeLargeLimit(LogicalLimit &limit, idx_t limit_val, bool has_offset);

private:
	Optimizer &optimizer;
	//! The max row count for which we will consider late materialization
	idx_t max_row_count;
	//! The row-id column ids
	vector<column_t> row_id_column_ids;
	//! The row-id columns
	vector<TableColumn> row_id_columns;
};

} // namespace duckdb

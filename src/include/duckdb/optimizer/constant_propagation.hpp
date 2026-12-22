//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/constant_propagation.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/types/value.hpp"
#include "duckdb/planner/column_binding_map.hpp"
#include "duckdb/planner/expression_ptr.hpp"

namespace duckdb {
class ClientContext;
class LogicalOperator;

//! Propagates exact constant outputs without changing the operators that produce them.
class ConstantPropagation {
public:
	explicit ConstantPropagation(ClientContext &context);

	void Optimize(LogicalOperator &op);

private:
	using ConstantMap = column_binding_map_t<Value>;

	ConstantMap Propagate(LogicalOperator &op);
	void RewriteExpressions(LogicalOperator &op, const ConstantMap &constants);
	bool RewriteExpression(ExpressionPtr &expr, const ConstantMap &constants);
	static ConstantMap ExtractConstants(TableIndex table_index, const vector<ExpressionPtr> &expressions);
	static ConstantMap GetOutputConstants(const LogicalOperator &op, const ConstantMap &constants);

private:
	ClientContext &context;
};

} // namespace duckdb

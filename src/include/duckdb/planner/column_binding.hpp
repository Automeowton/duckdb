//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/column_binding.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/common.hpp"
#include "duckdb/common/to_string.hpp"
#include "duckdb/common/table_index.hpp"
#include "duckdb/common/projection_index.hpp"
#include "duckdb/planner/expression_ptr.hpp"

#include <functional>

namespace duckdb {
class Serializer;
class Deserializer;

struct ColumnBinding {
	ColumnBinding();
	ColumnBinding(TableIndex table, ProjectionIndex column);

	TableIndex table_index;
	ProjectionIndex column_index;

public:
	string ToString() const;

	bool operator==(const ColumnBinding &rhs) const;
	bool operator!=(const ColumnBinding &rhs) const;
	static ProjectionIndex PushExpression(vector<ExpressionPtr> &expressions, ExpressionPtr new_expr);

	void Serialize(Serializer &serializer) const;
	static ColumnBinding Deserialize(Deserializer &deserializer);
};

} // namespace duckdb

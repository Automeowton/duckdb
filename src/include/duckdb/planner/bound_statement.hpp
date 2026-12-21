//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/bound_statement.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/string.hpp"
#include "duckdb/common/unique_ptr.hpp"
#include "duckdb/common/vector.hpp"
#include "duckdb/common/enums/set_operation_type.hpp"
#include "duckdb/common/shared_ptr.hpp"
#include "duckdb/planner/logical_operator_ptr.hpp"

namespace duckdb {

class LogicalOperator;
struct LogicalType;
struct BoundStatement;
class ParsedExpression;
class Binder;

struct ExtraBoundInfo {
	SetOperationType setop_type = SetOperationType::NONE;
	vector<shared_ptr<Binder>> child_binders;
	vector<BoundStatement> bound_children;
	vector<unique_ptr<ParsedExpression>> original_expressions;
	//! The first result column of every original expression: an UNNEST of a struct expands to several columns
	vector<idx_t> original_expression_columns;
};

struct BoundStatement {
	LogicalOperatorPtr plan;
	vector<LogicalType> types;
	vector<Identifier> names;
	ExtraBoundInfo extra_info;
};

} // namespace duckdb

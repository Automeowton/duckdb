//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/logical_operator_ptr.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/unique_ptr.hpp"

namespace duckdb {
class LogicalOperator;

//! The owning pointer of a logical operator
using LogicalOperatorPtr = unique_ptr<LogicalOperator>;

} // namespace duckdb

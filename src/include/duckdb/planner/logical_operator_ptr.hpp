//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/logical_operator_ptr.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/cow_ptr.hpp"

namespace duckdb {
class LogicalOperator;

//! The owning pointer of a logical operator: operators are shared between owners and copied on write
using LogicalOperatorPtr = cow_ptr<LogicalOperator>;

} // namespace duckdb

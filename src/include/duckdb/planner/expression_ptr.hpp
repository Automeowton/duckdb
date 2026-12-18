//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/expression_ptr.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/cow_ptr.hpp"

namespace duckdb {
class Expression;

//! The owning pointer of a bound expression: expressions are shared between owners and copied on write
using ExpressionPtr = cow_ptr<Expression>;

} // namespace duckdb

//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/planner/expression_ptr.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/unique_ptr.hpp"

namespace duckdb {
class Expression;

//! The owning pointer of a bound expression
using ExpressionPtr = unique_ptr<Expression>;

} // namespace duckdb

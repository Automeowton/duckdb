//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/regex_range_filter.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/optimizer/rule.hpp"
#include "duckdb/planner/logical_operator_ptr.hpp"

namespace duckdb {

class Optimizer;

class RegexRangeFilter {
public:
	explicit RegexRangeFilter(ClientContext &context) : context(context) {
	}
	//! Perform filter pushdown
	LogicalOperatorPtr Rewrite(LogicalOperatorPtr op);

private:
	ClientContext &context;
};

} // namespace duckdb

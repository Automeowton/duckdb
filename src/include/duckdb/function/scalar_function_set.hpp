//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/function/scalar_function_set.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/function/function_set_base.hpp"
#include "duckdb/function/scalar_function_decl.hpp"

namespace duckdb {

class ScalarFunctionSet : public FunctionSet<ScalarFunction> {
public:
	DUCKDB_API explicit ScalarFunctionSet();
	DUCKDB_API explicit ScalarFunctionSet(Identifier name);
	DUCKDB_API explicit ScalarFunctionSet(ScalarFunction fun);

	DUCKDB_API shared_ptr<const ScalarFunction> GetFunctionByArguments(ClientContext &context,
	                                                                   const vector<LogicalType> &arguments);

	//! Mark every overload in the set as fallible (can throw runtime errors)
	void SetFallible() {
		ApplyToFunctions([](ScalarFunction &fun) { fun.SetFallible(); });
	}
	//! Set the stability of every overload in the set
	void SetStability(FunctionStability stability) {
		ApplyToFunctions([&](ScalarFunction &fun) { fun.SetStability(stability); });
	}

	//! Apply the same per-arg property to every overload in the set.
	void SetArgProperties(idx_t arg_idx, ArgProperties props) {
		ApplyToFunctions([&](ScalarFunction &fun) { fun.SetArgProperties(arg_idx, props); });
	}
	void SetArgProperties(const vector<ArgProperties> &props) {
		ApplyToFunctions([&](ScalarFunction &fun) { fun.SetArgProperties(props); });
	}
	void SetUnaryArgProperties(ArgProperties props) {
		ApplyToFunctions([&](ScalarFunction &fun) { fun.SetUnaryArgProperties(props); });
	}
	void SetStatsPropagateCallback(function_stats_propagate_t callback) {
		ApplyToFunctions([&](ScalarFunction &fun) { fun.SetStatsPropagateCallback(callback); });
	}
	void SetStatsOptimizeCallback(function_stats_optimize_t callback) {
		ApplyToFunctions([&](ScalarFunction &fun) { fun.SetStatsOptimizeCallback(callback); });
	}
};

} // namespace duckdb

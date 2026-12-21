#include "core_functions/scalar/string_functions.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/function/scalar/string_common.hpp"

namespace duckdb {

struct InstrOperator {
	template <class TA, class TB, class TR>
	static inline TR Operation(TA haystack, TB needle) {
		int64_t string_position = 0;

		auto location = FindStrInStr(haystack, needle);
		if (location != DConstants::INVALID_INDEX) {
			auto str = haystack.GetData();
			D_ASSERT(location <= haystack.GetSize());
			for (idx_t pos = 0; pos < location; ++string_position) {
				int32_t codepoint;
				pos += DecodeCodepoint(str + pos, location - pos, codepoint);
			}
			++string_position;
		}
		return string_position;
	}
};

struct InstrAsciiOperator {
	template <class TA, class TB, class TR>
	static inline TR Operation(TA haystack, TB needle) {
		auto location = FindStrInStr(haystack, needle);
		return UnsafeNumericCast<TR>(location == DConstants::INVALID_INDEX ? 0U : location + 1U);
	}
};

ScalarFunction InstrFun::GetFunction() {
	auto function = ScalarFunction({}, LogicalType::BIGINT,
	                               ScalarFunction::BinaryFunction<string_t, string_t, int64_t, InstrOperator>);
	// for strpos, we only care if the FIRST string has unicode or not
	function.SetStatsOptimizeCallback(
	    OptimizeASCIIFunction<ScalarFunction::BinaryFunction<string_t, string_t, int64_t, InstrAsciiOperator>>);
	function.GetSignature()
	    .AddParameter("string", LogicalType::VARCHAR)
	    .AddParameter("search_string", LogicalType::VARCHAR);
	function.SetCollationHandling(FunctionCollationHandling::PUSH_COMBINABLE_COLLATIONS);
	return function;
}

} // namespace duckdb

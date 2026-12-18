#include "core_functions/scalar/generic_functions.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"

namespace duckdb {

namespace {
struct StatsBindData : public FunctionData {
	explicit StatsBindData(Value stats_p = Value(LogicalType::VARIANT())) : stats(std::move(stats_p)) {
	}

	Value stats;

public:
	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<StatsBindData>(stats);
	}

	bool Equals(const FunctionData &other_p) const override {
		auto &other = other_p.Cast<StatsBindData>();
		return Value::NotDistinctFrom(stats, other.stats);
	}
};

void StatsFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &func_expr = state.expr.Cast<BoundFunctionExpression>();
	auto &info = func_expr.BindInfo()->Cast<StatsBindData>();
	result.Reference(info.stats, count_t(args.size()));
}

unique_ptr<FunctionData> StatsBind(BindScalarFunctionInput &input) {
	return make_uniq<StatsBindData>();
}

//! Records the statistics of the argument in the bind data
unique_ptr<Expression> StatsOptimize(ClientContext &context, FunctionStatsOptimizeInput &input) {
	auto stats = input.child_stats[0].ToStruct().CastAs(context, LogicalType::VARIANT());
	auto &info = input.expr.BindInfo()->Cast<StatsBindData>();
	if (Value::NotDistinctFrom(info.stats, stats)) {
		return nullptr;
	}
	unique_ptr<FunctionData> bind_data = make_uniq<StatsBindData>(std::move(stats));
	return input.expr.ReplaceFunction(input.expr.Function(), std::move(bind_data));
}

} // namespace

ScalarFunction StatsFun::GetFunction() {
	ScalarFunction stats({}, LogicalType::VARIANT(), StatsFunction, StatsBind);
	stats.SetStatsOptimizeCallback(StatsOptimize);
	stats.GetSignature().AddParameter("expression", LogicalType::ANY);
	stats.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	stats.SetStability(FunctionStability::VOLATILE);
	return stats;
}

} // namespace duckdb

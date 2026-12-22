#include "catch.hpp"
#include "test_helpers.hpp"

#include "duckdb/function/aggregate_state.hpp"
#include "duckdb/function/scalar_function_input.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/storage/statistics/base_statistics.hpp"
#include "duckdb/storage/statistics/node_statistics.hpp"

using namespace duckdb;

static BaseStatistics SmallPositiveRange() {
	auto range = BaseStatistics::FromConstant(Value::INTEGER(1));
	range.Merge(BaseStatistics::FromConstant(Value::INTEGER(10)));
	return range;
}

TEST_CASE("Scalar statistics are propagated without changing the expression", "[optimizer][statistics]") {
	DuckDB db;
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE callback_inputs(i INTEGER)"));
	con.BeginTransaction();
	for (const auto &sql : {"i + 1", "i - 1", "i * 2", "abs(i)"}) {
		INFO(sql);
		Parser parser(*con.context);
		parser.ParseQuery("SELECT " + string(sql) + " FROM callback_inputs");
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		auto &expression = planner.plan->Cast<LogicalProjection>().expressions[0];
		auto &function = expression->Cast<BoundFunctionExpression>();
		vector<BaseStatistics> child_stats;
		for (auto &child : function.GetChildren()) {
			if (child->GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
				child_stats.push_back(BaseStatistics::FromConstant(child->Cast<BoundConstantExpression>().GetValue()));
			} else {
				child_stats.push_back(SmallPositiveRange());
			}
		}
		const auto original = function.Copy();
		REQUIRE(function.CanThrow());

		// the statistics prove that the function cannot overflow, the expression stays as it is
		REQUIRE(function.Function().HasStatsPropagateCallback());
		FunctionStatisticsInput input(function, child_stats);
		auto stats = function.Function().GetStatsPropagateCallback()(*con.context, input);
		REQUIRE(stats);
		REQUIRE(function.Equals(*original));
		REQUIRE(function.CanThrow());

		// the rewrite is left to the optimize callback, which returns a replacement
		REQUIRE(function.Function().HasStatsOptimizeCallback());
		FunctionStatsOptimizeInput optimize_input(expression, child_stats);
		auto replacement = function.Function().GetStatsOptimizeCallback()(*con.context, optimize_input);
		REQUIRE(replacement);
		REQUIRE_FALSE(replacement->CanThrow());
		REQUIRE(replacement->GetReturnType() == original->GetReturnType());

		// a replacement is not replaced again
		if (replacement->GetExpressionClass() == ExpressionClass::BOUND_FUNCTION) {
			auto &replaced = replacement->Cast<BoundFunctionExpression>();
			REQUIRE(replaced.GetChildren().size() == child_stats.size());
			if (replaced.Function().HasStatsOptimizeCallback()) {
				FunctionStatsOptimizeInput replaced_input(replacement, child_stats);
				REQUIRE_FALSE(replaced.Function().GetStatsOptimizeCallback()(*con.context, replaced_input));
			}
		}
	}
	con.Rollback();
}

TEST_CASE("Aggregate statistics are propagated without changing the aggregate", "[optimizer][statistics]") {
	DuckDB db;
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE callback_inputs(i INTEGER)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT sum(i) FROM callback_inputs");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	optional_ptr<LogicalOperator> node = planner.plan.write();
	while (node->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		REQUIRE(node->children.size() == 1);
		node = node->children[0].write();
	}
	auto &aggregate_ptr = node->Cast<LogicalAggregate>().expressions[0];
	auto &aggregate = aggregate_ptr->Cast<BoundAggregateExpression>();
	vector<BaseStatistics> child_stats;
	child_stats.push_back(SmallPositiveRange());
	NodeStatistics rows(2U, 2U);
	const auto original = aggregate.Copy();

	REQUIRE(aggregate.Function().HasStatsPropagateCallback());
	AggregateStatisticsInput input(aggregate, child_stats, &rows);
	auto stats = aggregate.Function().GetStatsPropagateCallback()(*con.context, input);
	REQUIRE(stats);
	REQUIRE(aggregate.Equals(*original));

	// the sum fits in an int64: the optimize callback returns the aggregate with the implementation for that
	REQUIRE(aggregate.Function().HasStatsOptimizeCallback());
	AggregateStatsOptimizeInput optimize_input(aggregate_ptr, child_stats, &rows);
	auto replacement = aggregate.Function().GetStatsOptimizeCallback()(*con.context, optimize_input);
	REQUIRE(replacement);
	REQUIRE(replacement->Function().GetName() != original->Cast<BoundAggregateExpression>().Function().GetName());
	REQUIRE(replacement->GetChildren().size() == 1);
	REQUIRE(replacement->GetReturnType() == original->GetReturnType());
	REQUIRE_FALSE(replacement->Function().HasStatsOptimizeCallback());
	con.Rollback();
}

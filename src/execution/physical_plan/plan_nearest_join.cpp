#include "duckdb/execution/operator/join/physical_nearest_join.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/planner/operator/logical_nearest_join.hpp"

namespace duckdb {

PhysicalOperator &PhysicalPlanGenerator::CreatePlan(LogicalNearestJoin &op) {
	D_ASSERT(op.children.size() == 2);
	D_ASSERT(op.join_type == JoinType::INNER || op.join_type == JoinType::LEFT);

	auto &ranking_type = op.GetRanking().GetReturnType();
	if (!PhysicalNearestJoin::SupportsRankingType(ranking_type)) {
		throw NotImplementedException("NEAREST BY joins cannot rank by values of type %s yet", ranking_type.ToString());
	}
	auto &left = CreatePlanRecursive(*op.children[0]);
	auto &right = CreatePlanRecursive(*op.children[1]);
	return Make<PhysicalNearestJoin>(op, left, right, std::move(op.GetRankingMutable()), op.join_type, op.nearest_count,
	                                 op.order_type, op.include_null_rankings, op.OutputsRanking(), op.approx,
	                                 op.estimated_cardinality);
}

} // namespace duckdb

#include "duckdb/execution/operator/join/physical_nearest_join.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/planner/operator/logical_nearest_join.hpp"
#include "duckdb/storage/storage_info.hpp"

namespace duckdb {

PhysicalOperator &PhysicalPlanGenerator::CreatePlan(LogicalNearestJoin &op) {
	D_ASSERT(op.children.size() == 2);
	D_ASSERT(op.join_type == JoinType::INNER || op.join_type == JoinType::LEFT);

	auto &left = CreatePlanRecursive(*op.children[0]);
	auto &right = CreatePlanRecursive(*op.children[1]);
	// The join is as parallel as the side that it streams: that is the right side, unless the left side has the rows
	// to be scanned on all threads
	const auto thread_count = NumericCast<idx_t>(TaskScheduler::GetScheduler(context).NumberOfThreads());
	const bool materialize_left = left.estimated_cardinality < thread_count * 2 * DEFAULT_ROW_GROUP_SIZE;
	return Make<PhysicalNearestJoin>(op, left, right, std::move(op.GetRankingMutable()), op.join_type, op.nearest_count,
	                                 op.order_type, op.include_null_rankings, op.OutputsRanking(), op.approx,
	                                 materialize_left, op.estimated_cardinality);
}

} // namespace duckdb

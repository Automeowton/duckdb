#include "duckdb/execution/operator/join/physical_nearest_join.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_binder.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/logical_nearest_join.hpp"
#include "duckdb/storage/storage_info.hpp"

namespace duckdb {

PhysicalOperator &PhysicalPlanGenerator::CreatePlan(LogicalNearestJoin &op) {
	D_ASSERT(op.children.size() == 2);
	D_ASSERT(op.join_type == JoinType::INNER || op.join_type == JoinType::LEFT);

	auto &left = CreatePlanRecursive(*op.children[0]);
	auto &right = CreatePlanRecursive(*op.children[1]);

	// the keys of a side refer to the columns of that side
	const auto left_count = left.GetTypes().size();
	vector<unique_ptr<Expression>> left_keys;
	vector<unique_ptr<Expression>> right_keys;
	for (idx_t i = 0; i < op.KeyCount(); i++) {
		left_keys.push_back(op.GetLeftKey(i).Copy());
		right_keys.push_back(ExpressionIterator::PreorderReplace<BoundReferenceExpression>(
		    op.GetRightKey(i).Copy(),
		    [&](const BoundReferenceExpression &ref) { return ref.WithIndex(ref.Index() - left_count); }));
		D_ASSERT(left_keys.back()->GetReturnType() == right_keys.back()->GetReturnType());
	}

	// rank by the collation of the ranking, the operator compares times with a time zone and intervals itself
	auto ranking = std::move(op.GetRankingMutable());
	const auto ranking_type = ranking->GetReturnType();
	unique_ptr<Expression> ranking_key;
	if (ranking_type.id() != LogicalTypeId::TIME_TZ && ranking_type.id() != LogicalTypeId::INTERVAL) {
		ranking_key = make_uniq<BoundReferenceExpression>(ranking_type, 0ULL);
		ExpressionBinder::PushCollation(context, ranking_key, ranking_type);
		if (ranking_key->GetExpressionClass() == ExpressionClass::BOUND_REF) {
			// the order of the ranking is that of its values
			ranking_key = nullptr;
		} else if (!op.OutputsRanking()) {
			// only the key is needed
			ranking_key = nullptr;
			ExpressionBinder::PushCollation(context, ranking, ranking_type);
		}
	}

	// The join is as parallel as the side that it streams: that is the right side, unless the left side has the rows
	// to be scanned on all threads
	const auto thread_count = NumericCast<idx_t>(TaskScheduler::GetScheduler(context).NumberOfThreads());
	const bool materialize_left = left.estimated_cardinality < thread_count * 2 * DEFAULT_ROW_GROUP_SIZE;
	return Make<PhysicalNearestJoin>(op, left, right, std::move(ranking), std::move(ranking_key), std::move(left_keys),
	                                 std::move(right_keys), op.join_type, op.nearest_count, op.order_type,
	                                 op.include_null_rankings, op.OutputsRanking(), op.approx, materialize_left,
	                                 op.estimated_cardinality);
}

} // namespace duckdb

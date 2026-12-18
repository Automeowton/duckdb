#include "duckdb/common/sorting/topn_heap.hpp"
#include "duckdb/execution/operator/filter/physical_filter.hpp"
#include "duckdb/execution/operator/join/physical_cross_product.hpp"
#include "duckdb/execution/operator/join/physical_nearest_join.hpp"
#include "duckdb/execution/operator/order/physical_top_n.hpp"
#include "duckdb/execution/operator/projection/physical_projection.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/optimizer/topn_optimizer.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_binder.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/logical_nearest_join.hpp"
#include "duckdb/storage/storage_info.hpp"

namespace duckdb {

static unique_ptr<Expression> CreateIsNotNull(unique_ptr<Expression> child) {
	auto result = make_uniq<BoundOperatorExpression>(ExpressionType::OPERATOR_IS_NOT_NULL, LogicalType::BOOLEAN);
	result->GetChildrenMutable().push_back(std::move(child));
	return std::move(result);
}

//! Ranks the right side once, for a left side of a single row that the ranking does not reference
//!
//!	∏ left, right(, ranking)
//!	|
//!	× ── L
//!	|
//!	TOP N ranking NULLS LAST, k
//!	|
//!	σ ranking IS NOT NULL
//!	|
//!	∏ right, ranking ── R
// a single left row that the ranking does not reference only needs the top-k rows of the right side
static bool IsSingleRowNearestJoin(LogicalNearestJoin &op) {
	if (op.children[0]->type != LogicalOperatorType::LOGICAL_DUMMY_SCAN || op.join_type != JoinType::INNER ||
	    op.HasKeys()) {
		return false;
	}
	const auto left_count = op.children[0]->types.size();
	bool references_left = false;
	ExpressionIterator::VisitExpression<BoundReferenceExpression>(
	    op.GetRanking(), [&](const BoundReferenceExpression &ref) { references_left |= ref.Index() < left_count; });
	return !references_left && TopNHeap::CanOptimize(op.nearest_count, op.children[1]->estimated_cardinality);
}

// lets the scans of the target skip rows that cannot be among the top-k, if the ranking is a column of the target
static shared_ptr<DynamicFilterData> PushNearestDynamicFilter(ClientContext &context, LogicalNearestJoin &op) {
	auto &ranking = op.GetRanking();
	auto &type = ranking.GetReturnType();
	if (ranking.GetExpressionClass() != ExpressionClass::BOUND_REF) {
		return nullptr;
	}
	if (!TypeIsNumeric(type.InternalType()) && type.id() != LogicalTypeId::VARCHAR) {
		return nullptr;
	}
	auto sort_key = ranking.Copy();
	ExpressionBinder::PushCollation(context, sort_key, type);
	if (sort_key->GetExpressionClass() != ExpressionClass::BOUND_REF) {
		// the sort order is not the order of the column
		return nullptr;
	}
	const auto left_count = op.children[0]->types.size();
	const auto bindings = op.children[1]->GetColumnBindings();
	const auto &binding = bindings[ranking.Cast<BoundReferenceExpression>().Index() - left_count];
	const auto comparison_type =
	    op.order_type == OrderType::ASCENDING ? ExpressionType::COMPARE_LESSTHAN : ExpressionType::COMPARE_GREATERTHAN;
	return TopN::PushDynamicFilterIntoScans(context, *op.children[1], binding, type, false, comparison_type);
}

static PhysicalOperator &PlanSingleRowNearestJoin(PhysicalPlanGenerator &planner, ClientContext &context,
                                                  LogicalNearestJoin &op, PhysicalOperator &left,
                                                  PhysicalOperator &right,
                                                  shared_ptr<DynamicFilterData> dynamic_filter) {
	const auto left_types = left.GetTypes();
	const auto right_types = right.GetTypes();
	const auto left_count = left_types.size();
	const auto right_count = right_types.size();
	const auto cardinality = op.estimated_cardinality;

	auto ranking = ExpressionIterator::PreorderReplace<BoundReferenceExpression>(
	    op.GetRanking().Copy(),
	    [&](const BoundReferenceExpression &ref) { return ref.WithIndex(ref.Index() - left_count); });
	const auto ranking_type = ranking->GetReturnType();
	auto ranked_types = right_types;
	ranked_types.push_back(ranking_type);
	vector<unique_ptr<Expression>> ranked_list;
	for (idx_t i = 0; i < right_count; i++) {
		ranked_list.push_back(make_uniq<BoundReferenceExpression>(right_types[i], i));
	}
	ranked_list.push_back(std::move(ranking));
	reference<PhysicalOperator> ranked =
	    planner.Make<PhysicalProjection>(ranked_types, std::move(ranked_list), right.estimated_cardinality);
	ranked.get().children.push_back(right);

	if (!op.include_null_rankings) {
		vector<unique_ptr<Expression>> filters;
		filters.push_back(CreateIsNotNull(make_uniq<BoundReferenceExpression>(ranking_type, right_count)));
		auto &filter = planner.Make<PhysicalFilter>(ranked_types, std::move(filters), right.estimated_cardinality);
		filter.children.push_back(ranked);
		ranked = filter;
	}

	// sort by the collation of the ranking
	unique_ptr<Expression> sort_key = make_uniq<BoundReferenceExpression>(ranking_type, right_count);
	ExpressionBinder::PushCollation(context, sort_key, ranking_type);
	vector<BoundOrderByNode> orders;
	orders.emplace_back(op.order_type, OrderByNullType::NULLS_LAST, std::move(sort_key));
	auto &top_n = planner.Make<PhysicalTopN>(context, ranked_types, std::move(orders), op.nearest_count, 0ULL,
	                                         std::move(dynamic_filter), cardinality);
	top_n.children.push_back(ranked);

	auto product_types = left_types;
	product_types.insert(product_types.end(), ranked_types.begin(), ranked_types.end());
	auto &product = planner.Make<PhysicalCrossProduct>(product_types, left, top_n, cardinality);

	const auto result_count = left_count + right_count + (op.OutputsRanking() ? 1 : 0);
	vector<LogicalType> result_types;
	vector<unique_ptr<Expression>> result_list;
	for (idx_t i = 0; i < result_count; i++) {
		result_types.push_back(product_types[i]);
		result_list.push_back(make_uniq<BoundReferenceExpression>(product_types[i], i));
	}
	auto &result = planner.Make<PhysicalProjection>(std::move(result_types), std::move(result_list), cardinality);
	result.children.push_back(product);
	return result;
}

PhysicalOperator &PhysicalPlanGenerator::CreatePlan(LogicalNearestJoin &op) {
	D_ASSERT(op.children.size() == 2);
	D_ASSERT(op.join_type == JoinType::INNER || op.join_type == JoinType::LEFT);

	// the dynamic filter has to be pushed into the target before it is planned
	const auto single_row = IsSingleRowNearestJoin(op);
	auto dynamic_filter = single_row ? PushNearestDynamicFilter(context, op) : nullptr;

	auto &left = CreatePlanRecursive(*op.children[0]);
	auto &right = CreatePlanRecursive(*op.children[1]);
	if (single_row) {
		return PlanSingleRowNearestJoin(*this, context, op, left, right, std::move(dynamic_filter));
	}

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

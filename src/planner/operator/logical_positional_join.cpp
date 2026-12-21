#include "duckdb/planner/operator/logical_positional_join.hpp"

namespace duckdb {

LogicalPositionalJoin::LogicalPositionalJoin(LogicalOperatorPtr left, LogicalOperatorPtr right)
    : LogicalUnconditionalJoin(LogicalOperatorType::LOGICAL_POSITIONAL_JOIN, std::move(left), std::move(right)) {
	SetEstimatedCardinality(MaxValue(children[0]->estimated_cardinality, children[1]->estimated_cardinality));
}

LogicalOperatorPtr LogicalPositionalJoin::Create(LogicalOperatorPtr left, LogicalOperatorPtr right) {
	if (left->type == LogicalOperatorType::LOGICAL_DUMMY_SCAN) {
		return right;
	}
	if (right->type == LogicalOperatorType::LOGICAL_DUMMY_SCAN) {
		return left;
	}
	return make_uniq<LogicalPositionalJoin>(std::move(left), std::move(right));
}

} // namespace duckdb

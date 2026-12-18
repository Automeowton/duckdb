//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/execution/operator/join/physical_nearest_join.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/enums/order_type.hpp"
#include "duckdb/execution/operator/join/physical_join.hpp"

namespace duckdb {

//! PhysicalNearestJoin joins every row of the left child with the `nearest_count` rows of the right child that rank
//! first according to the ranking expression. The ranking is evaluated once for every pair of rows, while a top-k heap
//! per left row keeps the best right rows seen so far. One side is materialized, and the other side is streamed:
//! - the left side is streamed: every batch of left rows is joined with a scan of the right rows
//! - the right side is streamed: the join returns its rows as a source, after the last right row. The right rows are
//!   ranked as they are streamed, or once they are materialized as well if the left rows are too many for that
//! With keys, a left row is only ranked against the right rows that are not distinct from it in every key: the rows of
//! the materialized side are grouped by their keys, and the rows of the other side look up the group of their keys
class PhysicalNearestJoin : public PhysicalJoin {
public:
	static constexpr const PhysicalOperatorType TYPE = PhysicalOperatorType::NEAREST_JOIN;

public:
	//! The ranking references the columns of the left child followed by the columns of the right child
	PhysicalNearestJoin(PhysicalPlan &physical_plan, LogicalOperator &op, PhysicalOperator &left,
	                    PhysicalOperator &right, unique_ptr<Expression> ranking, unique_ptr<Expression> ranking_key,
	                    vector<unique_ptr<Expression>> left_keys, vector<unique_ptr<Expression>> right_keys,
	                    JoinType join_type, idx_t nearest_count, OrderType order_type, bool include_null_rankings,
	                    bool output_ranking, bool approx, bool materialize_left, idx_t estimated_cardinality);

	//! The ranking expression, referencing the columns of [ranking_left_columns, ranking_right_columns]
	unique_ptr<Expression> ranking;
	//! The columns of the left and of the right child that the ranking references
	vector<idx_t> ranking_left_columns;
	vector<column_t> ranking_right_columns;
	//! If set, the rows are ranked by this expression on the ranking (e.g. its collation), instead of by the ranking
	unique_ptr<Expression> ranking_key;
	//! The keys, as expressions on the left child and on the right child
	vector<unique_ptr<Expression>> left_keys;
	vector<unique_ptr<Expression>> right_keys;
	//! How many rows of the right child to return per left row
	idx_t nearest_count;
	//! ASCENDING returns the lowest ranking rows, DESCENDING the highest ones
	OrderType order_type;
	//! Whether right rows with a NULL ranking can match, ranked after all other rows
	bool include_null_rankings;
	//! Whether the ranking is returned as the last column, after the right columns
	bool output_ranking;
	//! Whether approximate results are acceptable (unused, the results are always exact)
	bool approx;
	//! Whether the left side is the materialized one (children[1]), and the right side the streamed one (children[0])
	bool materialize_left;

public:
	const PhysicalOperator &LeftChild() const;
	const PhysicalOperator &RightChild() const;
	bool HasKeys() const {
		return !left_keys.empty();
	}

public:
	// Operator Interface
	unique_ptr<OperatorState> GetOperatorState(ExecutionContext &context) const override;

	bool ParallelOperator() const override {
		return true;
	}

protected:
	// CachingOperatorState Interface
	OperatorResultType ExecuteInternal(ExecutionContext &context, DataChunk &input, DataChunk &chunk,
	                                   GlobalOperatorState &gstate, OperatorState &state) const override;

public:
	// Sink interface
	unique_ptr<GlobalSinkState> GetGlobalSinkState(ClientContext &context) const override;
	unique_ptr<LocalSinkState> GetLocalSinkState(ExecutionContext &context) const override;
	SinkResultType Sink(ExecutionContext &context, DataChunk &chunk, OperatorSinkInput &input) const override;
	SinkFinalizeType Finalize(Pipeline &pipeline, Event &event, ClientContext &context,
	                          OperatorSinkFinalizeInput &input) const override;

	bool IsSink() const override {
		return true;
	}
	bool ParallelSink() const override {
		return true;
	}

public:
	// Source interface
	unique_ptr<GlobalSourceState> GetGlobalSourceState(ClientContext &context) const override;
	unique_ptr<LocalSourceState> GetLocalSourceState(ExecutionContext &context,
	                                                 GlobalSourceState &gstate) const override;
	SourceResultType GetDataInternal(ExecutionContext &context, DataChunk &chunk,
	                                 OperatorSourceInput &input) const override;
	ProgressData GetProgress(ClientContext &context, GlobalSourceState &gstate) const override;

	bool IsSource() const override {
		return materialize_left;
	}
	bool ParallelSource() const override {
		return true;
	}

public:
	InsertionOrderPreservingMap<string> ParamsToString() const override;
};

} // namespace duckdb

#include "duckdb/execution/operator/join/physical_nearest_join.hpp"

#include "duckdb/common/algorithm.hpp"
#include "duckdb/common/enum_util.hpp"
#include "duckdb/common/operator/comparison_operators.hpp"
#include "duckdb/common/set.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/common/types/datetime.hpp"
#include "duckdb/common/types/hugeint.hpp"
#include "duckdb/common/types/interval.hpp"
#include "duckdb/common/types/uhugeint.hpp"
#include "duckdb/common/vector/constant_vector.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/execution/operator/join/physical_comparison_join.hpp"
#include "duckdb/function/create_sort_key.hpp"
#include "duckdb/logging/log_manager.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/storage/arena_allocator.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/storage/temporary_memory_manager.hpp"

namespace duckdb {

PhysicalNearestJoin::PhysicalNearestJoin(PhysicalPlan &physical_plan, LogicalOperator &op, PhysicalOperator &left,
                                         PhysicalOperator &right, unique_ptr<Expression> ranking_p, JoinType join_type,
                                         idx_t nearest_count, OrderType order_type, bool include_null_rankings,
                                         bool output_ranking, bool approx, idx_t estimated_cardinality)
    : PhysicalJoin(physical_plan, op, PhysicalOperatorType::NEAREST_JOIN, join_type, estimated_cardinality),
      nearest_count(nearest_count), order_type(order_type), include_null_rankings(include_null_rankings),
      output_ranking(output_ranking), approx(approx) {
	D_ASSERT(join_type == JoinType::INNER || join_type == JoinType::LEFT);
	children.push_back(left);
	children.push_back(right);

	// planning can change the types of the children
	auto &left_types = left.GetTypes();
	auto &right_types = right.GetTypes();
	types = left_types;
	types.insert(types.end(), right_types.begin(), right_types.end());
	if (output_ranking) {
		types.push_back(ranking_p->GetReturnType());
	}

	// the ranking is evaluated on the columns that it references only
	const auto left_width = left_types.size();
	set<idx_t> left_columns, right_columns;
	ExpressionIterator::VisitExpression<BoundReferenceExpression>(*ranking_p, [&](const BoundReferenceExpression &ref) {
		if (ref.Index() < left_width) {
			left_columns.insert(ref.Index());
		} else {
			right_columns.insert(ref.Index() - left_width);
		}
	});
	ranking_left_columns.assign(left_columns.begin(), left_columns.end());
	ranking_right_columns.assign(right_columns.begin(), right_columns.end());
	ranking = ExpressionIterator::PreorderReplace<BoundReferenceExpression>(
	    std::move(ranking_p), [&](const BoundReferenceExpression &ref) {
		    if (ref.Index() < left_width) {
			    auto entry = std::lower_bound(ranking_left_columns.begin(), ranking_left_columns.end(), ref.Index());
			    return ref.WithIndex(NumericCast<idx_t>(entry - ranking_left_columns.begin()));
		    }
		    auto entry =
		        std::lower_bound(ranking_right_columns.begin(), ranking_right_columns.end(), ref.Index() - left_width);
		    return ref.WithIndex(ranking_left_columns.size() +
		                         NumericCast<idx_t>(entry - ranking_right_columns.begin()));
	    });
}

//===--------------------------------------------------------------------===//
// Top-K Heaps
//===--------------------------------------------------------------------===//
//! A right row and its ranking for a left row
template <class T>
struct NearestJoinEntry {
	T value;
	//! The chunk of the right row and its offset in that chunk, with NULL_RANKING set if the ranking is NULL
	idx_t row_id;

	void Initialize() {
	}
	void SetValue(ArenaAllocator &, const T &new_value) {
		value = new_value;
	}
};

//! A ranking that is not inlined is copied into a buffer that the entry owns, and reuses for its later rankings
template <>
struct NearestJoinEntry<string_t> {
	string_t value;
	idx_t row_id;
	data_ptr_t buffer;
	idx_t buffer_size;

	void Initialize() {
		buffer = nullptr;
		buffer_size = 0;
	}
	void SetValue(ArenaAllocator &arena, const string_t &new_value) {
		if (new_value.IsInlined()) {
			value = new_value;
			return;
		}
		const auto size = new_value.GetSize();
		if (size > buffer_size) {
			// grow in steps, so that a buffer is not replaced for every ranking that is a bit longer
			buffer_size = NextPowerOfTwo(size);
			buffer = arena.Allocate(buffer_size);
		}
		memcpy(buffer, new_value.GetData(), size);
		value = string_t(const_char_ptr_cast(buffer), UnsafeNumericCast<uint32_t>(size));
	}
};

//! One heap per left row of a batch, each keeping the best right rows seen so far.
//! The root of a heap is the worst row it keeps, which is the one that a better row replaces.
class NearestJoinHeaps {
public:
	static constexpr idx_t NULL_RANKING = idx_t(1) << 63;

public:
	NearestJoinHeaps(Allocator &allocator, idx_t batch_size, idx_t capacity, idx_t entry_size)
	    : capacity(capacity), counts(batch_size, 0), entries(allocator.Allocate(batch_size * capacity * entry_size)),
	      arena(allocator) {
	}
	virtual ~NearestJoinHeaps() = default;

public:
	void Reset(idx_t batch_count) {
		std::fill_n(counts.begin(), batch_count, idx_t(0));
		arena.Reset();
	}
	idx_t MatchCount(idx_t left_row) const {
		return counts[left_row];
	}
	//! The position of a match of a left row, once the matches are sorted
	idx_t MatchIndex(idx_t left_row, idx_t match) const {
		return left_row * capacity + match;
	}

	//! Offers the right rows starting at `first_row_id` to a left row, given their rankings for that row
	virtual void InsertRightRows(idx_t left_row, const Vector &rankings, idx_t first_row_id) = 0;
	//! Offers a right row to all left rows, given its ranking for each of them
	virtual void InsertLeftRows(const Vector &rankings, idx_t row_id) = 0;
	//! Sorts the matches of every left row, best first
	virtual void Sort(idx_t batch_count) = 0;
	//! Returns the right rows of the matches
	virtual void GetRowIds(const unsafe_vector<idx_t> &matches, idx_t count, unsafe_vector<idx_t> &row_ids) const = 0;
	//! Writes the rankings of the matches
	virtual void WriteRankings(const unsafe_vector<idx_t> &matches, idx_t count, Vector &result) const = 0;

protected:
	//! The number of right rows that are kept per left row
	const idx_t capacity;
	//! The number of right rows that are kept so far, per left row
	unsafe_vector<idx_t> counts;
	//! The heaps, `capacity` entries per left row
	AllocatedData entries;
	//! The buffers of the rankings that do not fit in an entry
	ArenaAllocator arena;
};

//! OP is LessThan to keep the lowest rankings, and GreaterThan to keep the highest ones
template <class T, class OP>
class TypedNearestJoinHeaps final : public NearestJoinHeaps {
	using Entry = NearestJoinEntry<T>;

public:
	TypedNearestJoinHeaps(Allocator &allocator, idx_t batch_size, idx_t capacity, bool include_null_rankings)
	    : NearestJoinHeaps(allocator, batch_size, capacity, sizeof(Entry)),
	      include_null_rankings(include_null_rankings) {
	}

public:
	void InsertRightRows(idx_t left_row, const Vector &rankings, idx_t first_row_id) override {
		auto heap = Entries() + left_row * capacity;
		auto &count = counts[left_row];
		auto values = rankings.Values<T>();
		for (auto entry : values) {
			Insert(heap, count, entry.IsValid(), entry.GetValueUnsafe(), first_row_id + entry.GetIndex());
		}
	}

	void InsertLeftRows(const Vector &rankings, idx_t row_id) override {
		auto heap = Entries();
		auto values = rankings.Values<T>();
		for (auto entry : values) {
			Insert(heap + entry.GetIndex() * capacity, counts[entry.GetIndex()], entry.IsValid(),
			       entry.GetValueUnsafe(), row_id);
		}
	}

	void Sort(idx_t batch_count) override {
		auto heap = Entries();
		for (idx_t left_row = 0; left_row < batch_count; left_row++) {
			std::sort_heap(heap, heap + counts[left_row], RanksBefore);
			heap += capacity;
		}
	}

	void GetRowIds(const unsafe_vector<idx_t> &matches, idx_t count, unsafe_vector<idx_t> &row_ids) const override {
		auto match_entries = Entries();
		for (idx_t i = 0; i < count; i++) {
			row_ids[i] = match_entries[matches[i]].row_id & ~NULL_RANKING;
		}
	}

	void WriteRankings(const unsafe_vector<idx_t> &matches, idx_t count, Vector &result) const override {
		auto match_entries = Entries();
		auto writer = FlatVector::Writer<T>(result, count);
		for (idx_t i = 0; i < count; i++) {
			auto &entry = match_entries[matches[i]];
			if (IsNull(entry)) {
				writer.WriteNull();
			} else {
				writer.WriteValue(entry.value);
			}
		}
	}

private:
	Entry *Entries() {
		return reinterpret_cast<Entry *>(entries.get());
	}
	const Entry *Entries() const {
		return reinterpret_cast<const Entry *>(entries.get());
	}

	static bool IsNull(const Entry &entry) {
		return (entry.row_id & NULL_RANKING) != 0;
	}

	//! Whether `left` ranks before `right`: NULL rankings are last, and the row that was offered first wins a tie
	static bool RanksBefore(const Entry &left, const Entry &right) {
		if (IsNull(left) || IsNull(right)) {
			return left.row_id < right.row_id;
		}
		if (OP::Operation(left.value, right.value)) {
			return true;
		}
		if (OP::Operation(right.value, left.value)) {
			return false;
		}
		return left.row_id < right.row_id;
	}

	//! Rows are offered in the order of their row ids, so a row that ties with the root never replaces it
	void Insert(Entry *heap, idx_t &count, bool is_valid, const T &value, idx_t row_id) {
		if (count < capacity) {
			if (!is_valid && !include_null_rankings) {
				return;
			}
			auto &entry = heap[count];
			entry.Initialize();
			if (is_valid) {
				entry.SetValue(arena, value);
				entry.row_id = row_id;
			} else {
				entry.value = T();
				entry.row_id = row_id | NULL_RANKING;
			}
			count++;
			std::push_heap(heap, heap + count, RanksBefore);
			return;
		}
		if (!is_valid) {
			return;
		}
		auto &root = heap[0];
		if (!IsNull(root) && !OP::Operation(value, root.value)) {
			return;
		}
		// the row takes the place of the root, and its buffer
		auto entry = root;
		entry.SetValue(arena, value);
		entry.row_id = row_id;
		ReplaceRoot(heap, count, entry);
	}

	static void ReplaceRoot(Entry *heap, idx_t count, const Entry &entry) {
		idx_t position = 0;
		while (true) {
			auto child = 2 * position + 1;
			if (child >= count) {
				break;
			}
			if (child + 1 < count && RanksBefore(heap[child], heap[child + 1])) {
				child++;
			}
			if (!RanksBefore(entry, heap[child])) {
				break;
			}
			heap[position] = heap[child];
			position = child;
		}
		heap[position] = entry;
	}

private:
	const bool include_null_rankings;
};

//! Whether rankings of the type are compared as sort keys: all types but the fixed-width ones, strings and blobs
static bool RanksBySortKey(const LogicalType &type) {
	switch (type.InternalType()) {
	case PhysicalType::VARCHAR:
		return type.id() != LogicalTypeId::VARCHAR && type.id() != LogicalTypeId::BLOB;
	case PhysicalType::BOOL:
	case PhysicalType::INT8:
	case PhysicalType::INT16:
	case PhysicalType::INT32:
	case PhysicalType::INT64:
	case PhysicalType::UINT8:
	case PhysicalType::UINT16:
	case PhysicalType::UINT32:
	case PhysicalType::UINT64:
	case PhysicalType::INT128:
	case PhysicalType::UINT128:
	case PhysicalType::FLOAT:
	case PhysicalType::DOUBLE:
	case PhysicalType::INTERVAL:
		return false;
	default:
		return true;
	}
}

//! The size of a heap entry for rankings of the given type
static idx_t NearestJoinEntrySize(const LogicalType &type) {
	if (type.id() == LogicalTypeId::TIME_TZ) {
		return sizeof(NearestJoinEntry<dtime_tz_t>);
	}
	switch (type.InternalType()) {
	case PhysicalType::BOOL:
		return sizeof(NearestJoinEntry<bool>);
	case PhysicalType::INT8:
		return sizeof(NearestJoinEntry<int8_t>);
	case PhysicalType::INT16:
		return sizeof(NearestJoinEntry<int16_t>);
	case PhysicalType::INT32:
		return sizeof(NearestJoinEntry<int32_t>);
	case PhysicalType::INT64:
		return sizeof(NearestJoinEntry<int64_t>);
	case PhysicalType::UINT8:
		return sizeof(NearestJoinEntry<uint8_t>);
	case PhysicalType::UINT16:
		return sizeof(NearestJoinEntry<uint16_t>);
	case PhysicalType::UINT32:
		return sizeof(NearestJoinEntry<uint32_t>);
	case PhysicalType::UINT64:
		return sizeof(NearestJoinEntry<uint64_t>);
	case PhysicalType::INT128:
		return sizeof(NearestJoinEntry<hugeint_t>);
	case PhysicalType::UINT128:
		return sizeof(NearestJoinEntry<uhugeint_t>);
	case PhysicalType::FLOAT:
		return sizeof(NearestJoinEntry<float>);
	case PhysicalType::DOUBLE:
		return sizeof(NearestJoinEntry<double>);
	case PhysicalType::INTERVAL:
		return sizeof(NearestJoinEntry<interval_t>);
	default:
		return sizeof(NearestJoinEntry<string_t>);
	}
}

template <class T>
static unique_ptr<NearestJoinHeaps> CreateTypedHeaps(Allocator &allocator, const PhysicalNearestJoin &op,
                                                     idx_t batch_size, idx_t capacity) {
	if (op.order_type == OrderType::DESCENDING) {
		return make_uniq<TypedNearestJoinHeaps<T, GreaterThan>>(allocator, batch_size, capacity,
		                                                        op.include_null_rankings);
	}
	return make_uniq<TypedNearestJoinHeaps<T, LessThan>>(allocator, batch_size, capacity, op.include_null_rankings);
}

static unique_ptr<NearestJoinHeaps> CreateHeaps(Allocator &allocator, const PhysicalNearestJoin &op, idx_t batch_size,
                                                idx_t capacity) {
	auto &type = op.ranking->GetReturnType();
	if (type.id() == LogicalTypeId::TIME_TZ) {
		// compares the times in UTC instead of their bits
		return CreateTypedHeaps<dtime_tz_t>(allocator, op, batch_size, capacity);
	}
	if (RanksBySortKey(type)) {
		// the sort keys are created for the order of the join, the lowest ones rank first
		return make_uniq<TypedNearestJoinHeaps<string_t, LessThan>>(allocator, batch_size, capacity,
		                                                            op.include_null_rankings);
	}
	switch (type.InternalType()) {
	case PhysicalType::BOOL:
		return CreateTypedHeaps<bool>(allocator, op, batch_size, capacity);
	case PhysicalType::INT8:
		return CreateTypedHeaps<int8_t>(allocator, op, batch_size, capacity);
	case PhysicalType::INT16:
		return CreateTypedHeaps<int16_t>(allocator, op, batch_size, capacity);
	case PhysicalType::INT32:
		return CreateTypedHeaps<int32_t>(allocator, op, batch_size, capacity);
	case PhysicalType::INT64:
		return CreateTypedHeaps<int64_t>(allocator, op, batch_size, capacity);
	case PhysicalType::UINT8:
		return CreateTypedHeaps<uint8_t>(allocator, op, batch_size, capacity);
	case PhysicalType::UINT16:
		return CreateTypedHeaps<uint16_t>(allocator, op, batch_size, capacity);
	case PhysicalType::UINT32:
		return CreateTypedHeaps<uint32_t>(allocator, op, batch_size, capacity);
	case PhysicalType::UINT64:
		return CreateTypedHeaps<uint64_t>(allocator, op, batch_size, capacity);
	case PhysicalType::INT128:
		return CreateTypedHeaps<hugeint_t>(allocator, op, batch_size, capacity);
	case PhysicalType::UINT128:
		return CreateTypedHeaps<uhugeint_t>(allocator, op, batch_size, capacity);
	case PhysicalType::FLOAT:
		return CreateTypedHeaps<float>(allocator, op, batch_size, capacity);
	case PhysicalType::DOUBLE:
		return CreateTypedHeaps<double>(allocator, op, batch_size, capacity);
	case PhysicalType::INTERVAL:
		return CreateTypedHeaps<interval_t>(allocator, op, batch_size, capacity);
	default:
		return CreateTypedHeaps<string_t>(allocator, op, batch_size, capacity);
	}
}

//===--------------------------------------------------------------------===//
// Sink
//===--------------------------------------------------------------------===//
class NearestJoinGlobalSinkState : public GlobalSinkState {
public:
	NearestJoinGlobalSinkState(ClientContext &context, const PhysicalNearestJoin &op)
	    : right_data(context, op.children[1].get().GetTypes()) {
	}

	mutex lock;
	//! The rows of the right side
	ColumnDataCollection right_data;
	//! The number of right rows that are kept per left row
	idx_t capacity = 0;
	//! The number of left rows that are joined per scan of the right side
	idx_t batch_size = 0;
	//! Reserves the memory of the heaps of all threads
	unique_ptr<TemporaryMemoryState> temporary_memory_state;
};

unique_ptr<GlobalSinkState> PhysicalNearestJoin::GetGlobalSinkState(ClientContext &context) const {
	return make_uniq<NearestJoinGlobalSinkState>(context, *this);
}

SinkResultType PhysicalNearestJoin::Sink(ExecutionContext &context, DataChunk &chunk, OperatorSinkInput &input) const {
	auto &gstate = input.global_state.Cast<NearestJoinGlobalSinkState>();
	lock_guard<mutex> guard(gstate.lock);
	gstate.right_data.Append(chunk);
	return SinkResultType::NEED_MORE_INPUT;
}

//===--------------------------------------------------------------------===//
// Finalize
//===--------------------------------------------------------------------===//
SinkFinalizeType PhysicalNearestJoin::Finalize(Pipeline &pipeline, Event &event, ClientContext &context,
                                               OperatorSinkFinalizeInput &input) const {
	auto &gstate = input.global_state.Cast<NearestJoinGlobalSinkState>();
	gstate.capacity = MinValue<idx_t>(nearest_count, gstate.right_data.Count());
	if (gstate.capacity == 0) {
		return EmptyResultIfRHSIsEmpty() ? SinkFinalizeType::NO_OUTPUT_POSSIBLE : SinkFinalizeType::READY;
	}

	// size the batches of left rows so that the heaps of all threads fit in the reservation
	const auto thread_count = NumericCast<idx_t>(TaskScheduler::GetScheduler(context).NumberOfThreads());
	const auto row_size = gstate.capacity * NearestJoinEntrySize(ranking->GetReturnType());
	auto &memory_context = context.GetContext();
	gstate.temporary_memory_state = TemporaryMemoryManager::Get(memory_context).Register(memory_context);
	gstate.temporary_memory_state->SetRemainingSizeAndUpdateReservation(memory_context,
	                                                                    thread_count * STANDARD_VECTOR_SIZE * row_size);
	const auto reservation = gstate.temporary_memory_state->GetReservation();
	gstate.batch_size =
	    MaxValue<idx_t>(MinValue<idx_t>(reservation / thread_count / row_size, STANDARD_VECTOR_SIZE), 1);
	DUCKDB_LOG(context, PhysicalOperatorLogType, *this, "PhysicalNearestJoin", "Finalize",
	           {{"capacity", to_string(gstate.capacity)},
	            {"batch_size", to_string(gstate.batch_size)},
	            {"reservation", to_string(reservation)}});
	return SinkFinalizeType::READY;
}

//===--------------------------------------------------------------------===//
// Operator
//===--------------------------------------------------------------------===//
enum class NearestJoinStage : uint8_t {
	//! Rank the right rows for the next batch of left rows
	RANK,
	//! Return the matches of the batch
	MATCHES,
	//! Return the left rows of the batch that have no match
	UNMATCHED
};

class NearestJoinOperatorState : public CachingOperatorState {
public:
	NearestJoinOperatorState(ExecutionContext &context, const PhysicalNearestJoin &op, NearestJoinGlobalSinkState &sink)
	    : executor(context.client, *op.ranking), ranks_by_sort_key(RanksBySortKey(op.ranking->GetReturnType())),
	      sort_key_modifiers(op.order_type, OrderByNullType::NULLS_LAST), left_sel(STANDARD_VECTOR_SIZE),
	      fetch_sel(STANDARD_VECTOR_SIZE), gather_sel(STANDARD_VECTOR_SIZE), matches(STANDARD_VECTOR_SIZE),
	      row_ids(STANDARD_VECTOR_SIZE), gather_order(STANDARD_VECTOR_SIZE) {
		auto &allocator = Allocator::Get(context.client);
		auto &left_types = op.children[0].get().GetTypes();
		auto &right_types = op.children[1].get().GetTypes();

		vector<LogicalType> ranking_input_types;
		for (auto &column : op.ranking_left_columns) {
			ranking_input_types.push_back(left_types[column]);
		}
		for (auto &column : op.ranking_right_columns) {
			ranking_input_types.push_back(right_types[column]);
		}
		ranking_input.InitializeEmpty(ranking_input_types);
		rankings.Initialize(allocator, {op.ranking->GetReturnType()});
		if (ranks_by_sort_key) {
			sort_keys.Initialize(allocator, {LogicalType::BLOB});
		}

		sink.right_data.InitializeScan(scan_state, op.ranking_right_columns);
		sink.right_data.InitializeScanChunk(scan_state, right_scan);
		if (!right_types.empty()) {
			fetch_chunk.Initialize(allocator, right_types);
			gather_chunk.Initialize(allocator, right_types);
		}
	}

	//! Evaluates the ranking on [referenced left columns, referenced right columns]
	ExpressionExecutor executor;
	DataChunk ranking_input;
	DataChunk rankings;
	//! Whether the rankings are compared as sort keys, which are created for the order of the join
	const bool ranks_by_sort_key;
	const OrderModifiers sort_key_modifiers;
	DataChunk sort_keys;
	//! Scans the right columns that the ranking references
	ColumnDataScanState scan_state;
	DataChunk right_scan;
	unique_ptr<NearestJoinHeaps> heaps;

	NearestJoinStage stage = NearestJoinStage::RANK;
	//! The left rows of the input that are in the current batch
	idx_t batch_offset = 0;
	idx_t batch_count = 0;
	//! The number of left rows in the batch without a match (LEFT joins only)
	idx_t unmatched_count = 0;
	//! The next match to return: a left row of the batch, and one of its matches
	idx_t output_row = 0;
	idx_t output_match = 0;

	//! The left rows of an output chunk
	SelectionVector left_sel;
	//! The right rows of an output chunk, gathered chunk by chunk
	DataChunk fetch_chunk;
	DataChunk gather_chunk;
	SelectionVector fetch_sel;
	SelectionVector gather_sel;
	//! The matches of an output chunk, their right rows, and the order to gather these in
	unsafe_vector<idx_t> matches;
	unsafe_vector<idx_t> row_ids;
	unsafe_vector<idx_t> gather_order;
};

//! Evaluates the ranking on the ranking input, and returns the values that the heaps compare
static const Vector &ComputeRankings(NearestJoinOperatorState &state) {
	state.rankings.Reset();
	state.executor.Execute(state.ranking_input, state.rankings);
	if (!state.ranks_by_sort_key) {
		return state.rankings.data[0];
	}
	state.sort_keys.Reset();
	CreateSortKeyHelpers::CreateSortKeyWithValidity(state.rankings.data[0], state.sort_keys.data[0],
	                                                state.sort_key_modifiers, state.ranking_input.size());
	return state.sort_keys.data[0];
}

unique_ptr<OperatorState> PhysicalNearestJoin::GetOperatorState(ExecutionContext &context) const {
	auto &sink = sink_state->Cast<NearestJoinGlobalSinkState>();
	return make_uniq<NearestJoinOperatorState>(context, *this, sink);
}

//! Ranks all right rows for the left rows of the batch, evaluating the ranking once per pair of rows
static void RankBatch(ExecutionContext &context, const PhysicalNearestJoin &op, NearestJoinGlobalSinkState &sink,
                      NearestJoinOperatorState &state, DataChunk &input) {
	if (!state.heaps) {
		state.heaps = CreateHeaps(BufferAllocator::Get(context.client), op, sink.batch_size, sink.capacity);
	}
	auto &heaps = *state.heaps;
	const auto batch_offset = state.batch_offset;
	const auto batch_count = state.batch_count;
	heaps.Reset(batch_count);

	auto &ranking_input = state.ranking_input;
	auto &right_scan = state.right_scan;
	const auto left_width = op.ranking_left_columns.size();
	const auto right_width = op.ranking_right_columns.size();

	sink.right_data.InitializeScan(state.scan_state, op.ranking_right_columns);
	idx_t chunk_index = 0;
	while (sink.right_data.Scan(state.scan_state, right_scan)) {
		context.client.InterruptCheck();
		const auto right_count = right_scan.size();
		const auto first_row_id = chunk_index * STANDARD_VECTOR_SIZE;
		chunk_index++;
		if (right_count == 0) {
			continue;
		}
		// as in a cross product, the smaller side is the one that is repeated as constants
		if (right_count >= batch_count) {
			for (idx_t i = 0; i < right_width; i++) {
				ranking_input.data[left_width + i].Reference(right_scan.data[i]);
			}
			ranking_input.SetCardinalityUnsafe(right_count);
			for (idx_t left_row = 0; left_row < batch_count; left_row++) {
				for (idx_t i = 0; i < left_width; i++) {
					ConstantVector::Reference(ranking_input.data[i], count_t(right_count),
					                          input.data[op.ranking_left_columns[i]], batch_offset + left_row,
					                          input.size());
				}
				heaps.InsertRightRows(left_row, ComputeRankings(state), first_row_id);
			}
		} else {
			for (idx_t i = 0; i < left_width; i++) {
				ranking_input.data[i].Slice(input.data[op.ranking_left_columns[i]], batch_offset,
				                            batch_offset + batch_count);
			}
			ranking_input.SetCardinalityUnsafe(batch_count);
			for (idx_t right_row = 0; right_row < right_count; right_row++) {
				for (idx_t i = 0; i < right_width; i++) {
					ConstantVector::Reference(ranking_input.data[left_width + i], count_t(batch_count),
					                          right_scan.data[i], right_row, right_count);
				}
				heaps.InsertLeftRows(ComputeRankings(state), first_row_id + right_row);
			}
		}
	}
	heaps.Sort(batch_count);

	state.unmatched_count = 0;
	if (op.join_type == JoinType::LEFT) {
		for (idx_t left_row = 0; left_row < batch_count; left_row++) {
			if (heaps.MatchCount(left_row) == 0) {
				state.unmatched_count++;
			}
		}
	}
	state.output_row = 0;
	state.output_match = 0;
}

//! Gathers the right rows of `count` matches into the right columns of the result, fetching every chunk once
static void GatherRightRows(NearestJoinGlobalSinkState &sink, NearestJoinOperatorState &state, idx_t count,
                            DataChunk &result, idx_t result_offset) {
	auto &row_ids = state.row_ids;
	auto &gather_order = state.gather_order;
	state.heaps->GetRowIds(state.matches, count, row_ids);
	for (idx_t i = 0; i < count; i++) {
		gather_order[i] = i;
	}
	std::sort(gather_order.begin(), gather_order.begin() + NumericCast<int64_t>(count),
	          [&](idx_t left, idx_t right) { return row_ids[left] < row_ids[right]; });

	state.gather_chunk.Reset();
	idx_t position = 0;
	while (position < count) {
		const auto chunk_index = row_ids[gather_order[position]] / STANDARD_VECTOR_SIZE;
		idx_t fetch_count = 0;
		for (; position < count; position++) {
			const auto match = gather_order[position];
			if (row_ids[match] / STANDARD_VECTOR_SIZE != chunk_index) {
				break;
			}
			state.fetch_sel.set_index(fetch_count++, row_ids[match] % STANDARD_VECTOR_SIZE);
			state.gather_sel.set_index(match, position);
		}
		sink.right_data.FetchChunk(chunk_index, state.fetch_chunk);
		state.gather_chunk.Append(state.fetch_chunk, state.fetch_sel, fetch_count);
	}
	// return the gathered rows in the order of the matches
	for (idx_t i = 0; i < state.gather_chunk.ColumnCount(); i++) {
		result.data[result_offset + i].Slice(state.gather_chunk.data[i], state.gather_sel, count);
	}
}

//! Returns the next matches of the batch: the left rows in order, each with its matches from best to worst
static void EmitMatches(const PhysicalNearestJoin &op, NearestJoinGlobalSinkState &sink,
                        NearestJoinOperatorState &state, DataChunk &input, DataChunk &result) {
	auto &heaps = *state.heaps;
	idx_t count = 0;
	while (state.output_row < state.batch_count) {
		if (state.output_match == heaps.MatchCount(state.output_row)) {
			state.output_row++;
			state.output_match = 0;
			continue;
		}
		if (count == STANDARD_VECTOR_SIZE) {
			break;
		}
		state.left_sel.set_index(count, state.batch_offset + state.output_row);
		state.matches[count] = heaps.MatchIndex(state.output_row, state.output_match);
		state.output_match++;
		count++;
	}
	if (count == 0) {
		return;
	}
	result.Slice(input, state.left_sel, count);
	if (sink.right_data.ColumnCount() > 0) {
		GatherRightRows(sink, state, count, result, input.ColumnCount());
	}
	if (!op.output_ranking) {
		return;
	}
	if (!state.ranks_by_sort_key) {
		heaps.WriteRankings(state.matches, count, result.data.back());
		return;
	}
	// a sort key does not decode to the exact ranking: evaluate the ranking of the matches again
	auto &ranking_input = state.ranking_input;
	const auto left_width = op.ranking_left_columns.size();
	for (idx_t i = 0; i < left_width; i++) {
		ranking_input.data[i].Reference(result.data[op.ranking_left_columns[i]]);
	}
	for (idx_t i = 0; i < op.ranking_right_columns.size(); i++) {
		ranking_input.data[left_width + i].Reference(result.data[input.ColumnCount() + op.ranking_right_columns[i]]);
	}
	ranking_input.SetCardinalityUnsafe(count);
	state.executor.ExecuteExpression(ranking_input, result.data.back());
}

//! Returns the left rows of the batch that have no match, with NULLs for the other columns
static void EmitUnmatched(NearestJoinOperatorState &state, DataChunk &input, DataChunk &result) {
	idx_t count = 0;
	for (idx_t left_row = 0; left_row < state.batch_count; left_row++) {
		if (state.heaps->MatchCount(left_row) == 0) {
			state.left_sel.set_index(count++, state.batch_offset + left_row);
		}
	}
	D_ASSERT(count == state.unmatched_count);
	result.Slice(input, state.left_sel, count);
	for (idx_t i = input.ColumnCount(); i < result.ColumnCount(); i++) {
		ConstantVector::SetNull(result.data[i], count_t(count));
	}
}

OperatorResultType PhysicalNearestJoin::ExecuteInternal(ExecutionContext &context, DataChunk &input, DataChunk &chunk,
                                                        GlobalOperatorState &gstate, OperatorState &state_p) const {
	D_ASSERT(input.size() > 0);
	auto &state = state_p.Cast<NearestJoinOperatorState>();
	auto &sink = sink_state->Cast<NearestJoinGlobalSinkState>();

	if (sink.capacity == 0) {
		// there are no right rows to match
		if (EmptyResultIfRHSIsEmpty()) {
			return OperatorResultType::FINISHED;
		}
		PhysicalComparisonJoin::ConstructEmptyJoinResult(join_type, false, input, chunk);
		return OperatorResultType::NEED_MORE_INPUT;
	}

	if (state.stage == NearestJoinStage::RANK) {
		state.batch_count = MinValue<idx_t>(sink.batch_size, input.size() - state.batch_offset);
		RankBatch(context, *this, sink, state, input);
		state.stage = NearestJoinStage::MATCHES;
	}
	if (state.stage == NearestJoinStage::MATCHES) {
		EmitMatches(*this, sink, state, input, chunk);
		if (state.output_row < state.batch_count) {
			return OperatorResultType::HAVE_MORE_OUTPUT;
		}
		if (state.unmatched_count > 0 && chunk.size() > 0) {
			// the unmatched rows are returned as a separate chunk
			state.stage = NearestJoinStage::UNMATCHED;
			return OperatorResultType::HAVE_MORE_OUTPUT;
		}
	}
	if (state.unmatched_count > 0) {
		EmitUnmatched(state, input, chunk);
	}

	// move on to the next batch of the input
	state.stage = NearestJoinStage::RANK;
	state.batch_offset += state.batch_count;
	if (state.batch_offset < input.size()) {
		return OperatorResultType::HAVE_MORE_OUTPUT;
	}
	state.batch_offset = 0;
	return OperatorResultType::NEED_MORE_INPUT;
}

InsertionOrderPreservingMap<string> PhysicalNearestJoin::ParamsToString() const {
	InsertionOrderPreservingMap<string> result;
	result["Join Type"] = EnumUtil::ToString(join_type);
	result["Ranking"] = StringUtil::Format(
	    "%s %s", order_type == OrderType::DESCENDING ? "BY SIMILARITY" : "BY DISTANCE", ranking->ToString());
	result["Count"] = to_string(nearest_count);
	SetEstimatedCardinality(result, estimated_cardinality);
	return result;
}

} // namespace duckdb

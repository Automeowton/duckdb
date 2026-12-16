#include "duckdb/execution/operator/join/physical_nearest_join.hpp"

#include "duckdb/common/algorithm.hpp"
#include "duckdb/common/atomic.hpp"
#include "duckdb/common/enum_util.hpp"
#include "duckdb/common/operator/comparison_operators.hpp"
#include "duckdb/common/operator/multiply.hpp"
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
                                         bool output_ranking, bool approx, bool materialize_left,
                                         idx_t estimated_cardinality)
    : PhysicalJoin(physical_plan, op, PhysicalOperatorType::NEAREST_JOIN, join_type, estimated_cardinality),
      nearest_count(nearest_count), order_type(order_type), include_null_rankings(include_null_rankings),
      output_ranking(output_ranking), approx(approx), materialize_left(materialize_left) {
	D_ASSERT(join_type == JoinType::INNER || join_type == JoinType::LEFT);
	// the materialized side is the second child, as the build side of any join
	children.push_back(materialize_left ? right : left);
	children.push_back(materialize_left ? left : right);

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

const PhysicalOperator &PhysicalNearestJoin::LeftChild() const {
	return children[materialize_left ? 1 : 0].get();
}

const PhysicalOperator &PhysicalNearestJoin::RightChild() const {
	return children[materialize_left ? 0 : 1].get();
}

//===--------------------------------------------------------------------===//
// Top-K Heaps
//===--------------------------------------------------------------------===//
//! A right row and its ranking for a left row
template <class T>
struct NearestJoinEntry {
	T value;
	//! The collection of the right row and its position in it, with NULL_RANKING set if the ranking is NULL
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

//! One heap per left row, each keeping the best right rows seen so far.
//! The root of a heap is the worst row it keeps, which is the one that a better row replaces.
class NearestJoinHeaps {
public:
	static constexpr idx_t NULL_RANKING = idx_t(1) << 63;
	//! A row id is the position of a right row in a collection, below the index of that collection
	static constexpr idx_t COLLECTION_SHIFT = 48;
	static constexpr idx_t POSITION_MASK = (idx_t(1) << COLLECTION_SHIFT) - 1;

public:
	NearestJoinHeaps(Allocator &allocator, idx_t left_count, idx_t capacity, idx_t entry_size)
	    : capacity(capacity), counts(left_count, 0), entries(allocator.Allocate(left_count * capacity * entry_size)),
	      arena(allocator) {
	}
	virtual ~NearestJoinHeaps() = default;

public:
	void Reset(idx_t left_count) {
		std::fill_n(counts.begin(), left_count, idx_t(0));
		arena.Reset();
	}
	idx_t MatchCount(idx_t left_row) const {
		return counts[left_row];
	}
	//! The position of a match of a left row, once the matches are sorted
	idx_t MatchIndex(idx_t left_row, idx_t match) const {
		return left_row * capacity + match;
	}

	//! Offers the right rows starting at `first_row_id` to a left row, given their rankings for that row.
	//! Sets `kept` for the right rows that the left row keeps
	virtual void InsertRightRows(idx_t left_row, const Vector &rankings, idx_t first_row_id, bool kept[]) = 0;
	//! Offers a right row to the left rows starting at `first_left_row`, given its ranking for each of them.
	//! Returns whether a left row keeps the right row
	virtual bool InsertLeftRows(idx_t first_left_row, const Vector &rankings, idx_t row_id) = 0;
	//! Offers the rows that other heaps keep for the same left rows
	virtual void Merge(const NearestJoinHeaps &other, idx_t left_count) = 0;
	//! Sorts the matches of every left row, best first
	virtual void Sort(idx_t left_count) = 0;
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
	TypedNearestJoinHeaps(Allocator &allocator, idx_t left_count, idx_t capacity, bool include_null_rankings)
	    : NearestJoinHeaps(allocator, left_count, capacity, sizeof(Entry)),
	      include_null_rankings(include_null_rankings) {
	}

public:
	void InsertRightRows(idx_t left_row, const Vector &rankings, idx_t first_row_id, bool kept[]) override {
		auto heap = Entries() + left_row * capacity;
		auto &count = counts[left_row];
		auto values = rankings.Values<T>();
		for (auto entry : values) {
			if (entry.IsValid() && Rejects(heap, count, entry.GetValueUnsafe())) {
				continue;
			}
			if (Insert(heap, count, entry.IsValid(), entry.GetValueUnsafe(), first_row_id + entry.GetIndex())) {
				kept[entry.GetIndex()] = true;
			}
		}
	}

	bool InsertLeftRows(idx_t first_left_row, const Vector &rankings, idx_t row_id) override {
		auto heap = Entries() + first_left_row * capacity;
		bool kept = false;
		auto values = rankings.Values<T>();
		for (auto entry : values) {
			auto left_heap = heap + entry.GetIndex() * capacity;
			auto &count = counts[first_left_row + entry.GetIndex()];
			if (entry.IsValid() && Rejects(left_heap, count, entry.GetValueUnsafe())) {
				continue;
			}
			kept |= Insert(left_heap, count, entry.IsValid(), entry.GetValueUnsafe(), row_id);
		}
		return kept;
	}

	void Merge(const NearestJoinHeaps &other_p, idx_t left_count) override {
		auto &other = static_cast<const TypedNearestJoinHeaps &>(other_p);
		auto heap = Entries();
		auto other_heap = other.Entries();
		for (idx_t left_row = 0; left_row < left_count; left_row++) {
			for (idx_t i = 0; i < other.counts[left_row]; i++) {
				auto &entry = other_heap[i];
				Insert(heap, counts[left_row], !IsNull(entry), entry.value, entry.row_id & ~NULL_RANKING);
			}
			heap += capacity;
			other_heap += capacity;
		}
	}

	void Sort(idx_t left_count) override {
		auto heap = Entries();
		for (idx_t left_row = 0; left_row < left_count; left_row++) {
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

	//! Whether a full heap keeps its rows over a row with the ranking, which is what happens to most rows
	bool Rejects(const Entry *heap, idx_t count, const T &value) const {
		return count == capacity && !IsNull(heap[0]) && !OP::Operation(value, heap[0].value);
	}

	//! Returns whether the row is kept. A row that ties with the root does not replace it
	bool Insert(Entry *heap, idx_t &count, bool is_valid, const T &value, idx_t row_id) {
		if (count < capacity) {
			if (!is_valid && !include_null_rankings) {
				return false;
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
			return true;
		}
		if (!is_valid) {
			return false;
		}
		auto &root = heap[0];
		if (!IsNull(root) && !OP::Operation(value, root.value)) {
			return false;
		}
		// the row takes the place of the root, and its buffer
		auto entry = root;
		entry.SetValue(arena, value);
		entry.row_id = row_id;
		ReplaceRoot(heap, count, entry);
		return true;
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
                                                     idx_t left_count, idx_t capacity) {
	if (op.order_type == OrderType::DESCENDING) {
		return make_uniq<TypedNearestJoinHeaps<T, GreaterThan>>(allocator, left_count, capacity,
		                                                        op.include_null_rankings);
	}
	return make_uniq<TypedNearestJoinHeaps<T, LessThan>>(allocator, left_count, capacity, op.include_null_rankings);
}

static unique_ptr<NearestJoinHeaps> CreateHeaps(Allocator &allocator, const PhysicalNearestJoin &op, idx_t left_count,
                                                idx_t capacity) {
	auto &type = op.ranking->GetReturnType();
	if (type.id() == LogicalTypeId::TIME_TZ) {
		// compares the times in UTC instead of their bits
		return CreateTypedHeaps<dtime_tz_t>(allocator, op, left_count, capacity);
	}
	if (RanksBySortKey(type)) {
		// the sort keys are created for the order of the join, the lowest ones rank first
		return make_uniq<TypedNearestJoinHeaps<string_t, LessThan>>(allocator, left_count, capacity,
		                                                            op.include_null_rankings);
	}
	switch (type.InternalType()) {
	case PhysicalType::BOOL:
		return CreateTypedHeaps<bool>(allocator, op, left_count, capacity);
	case PhysicalType::INT8:
		return CreateTypedHeaps<int8_t>(allocator, op, left_count, capacity);
	case PhysicalType::INT16:
		return CreateTypedHeaps<int16_t>(allocator, op, left_count, capacity);
	case PhysicalType::INT32:
		return CreateTypedHeaps<int32_t>(allocator, op, left_count, capacity);
	case PhysicalType::INT64:
		return CreateTypedHeaps<int64_t>(allocator, op, left_count, capacity);
	case PhysicalType::UINT8:
		return CreateTypedHeaps<uint8_t>(allocator, op, left_count, capacity);
	case PhysicalType::UINT16:
		return CreateTypedHeaps<uint16_t>(allocator, op, left_count, capacity);
	case PhysicalType::UINT32:
		return CreateTypedHeaps<uint32_t>(allocator, op, left_count, capacity);
	case PhysicalType::UINT64:
		return CreateTypedHeaps<uint64_t>(allocator, op, left_count, capacity);
	case PhysicalType::INT128:
		return CreateTypedHeaps<hugeint_t>(allocator, op, left_count, capacity);
	case PhysicalType::UINT128:
		return CreateTypedHeaps<uhugeint_t>(allocator, op, left_count, capacity);
	case PhysicalType::FLOAT:
		return CreateTypedHeaps<float>(allocator, op, left_count, capacity);
	case PhysicalType::DOUBLE:
		return CreateTypedHeaps<double>(allocator, op, left_count, capacity);
	case PhysicalType::INTERVAL:
		return CreateTypedHeaps<interval_t>(allocator, op, left_count, capacity);
	default:
		return CreateTypedHeaps<string_t>(allocator, op, left_count, capacity);
	}
}

//===--------------------------------------------------------------------===//
// Sink
//===--------------------------------------------------------------------===//
//! Rows of the right side that matches are gathered from
struct NearestJoinRightRows {
	NearestJoinRightRows(ClientContext &context, const vector<LogicalType> &types, idx_t collection_index,
	                     bool keeps_all_rows)
	    : rows(context, types), first_row_id(collection_index << NearestJoinHeaps::COLLECTION_SHIFT),
	      keeps_all_rows(keeps_all_rows) {
		rows.InitializeAppend(append_state);
	}

	ColumnDataCollection rows;
	ColumnDataAppendState append_state;
	//! The row id of the first right row
	const idx_t first_row_id;
	//! Whether `rows` has all right rows. Otherwise it has the rows at `kept_positions`, in that order
	const bool keeps_all_rows;
	//! The number of right rows that were ranked as they were streamed
	idx_t position_count = 0;
	unsafe_vector<idx_t> kept_positions;
	//! The heaps of the thread that ranked the rows as they were streamed
	unique_ptr<NearestJoinHeaps> heaps;
};

class NearestJoinGlobalSinkState : public GlobalSinkState {
public:
	NearestJoinGlobalSinkState(ClientContext &context, const PhysicalNearestJoin &op)
	    : left_data(context, op.LeftChild().GetTypes()) {
		left_data.InitializeAppend(left_append_state);
		auto &memory_context = context.GetContext();
		temporary_memory_state = TemporaryMemoryManager::Get(memory_context).Register(memory_context);
	}

	NearestJoinRightRows &AddRightRows(ClientContext &context, const PhysicalNearestJoin &op, bool keeps_all_rows) {
		right_rows.push_back(
		    make_uniq<NearestJoinRightRows>(context, op.RightChild().GetTypes(), right_rows.size(), keeps_all_rows));
		return *right_rows.back();
	}

	//! The collection that all right rows are materialized in
	NearestJoinRightRows &AllRightRows() {
		D_ASSERT(right_rows.size() == 1 && right_rows[0]->keeps_all_rows);
		return *right_rows[0];
	}

	//! Returns the row id of a match as the position of the right row in the rows of its collection
	idx_t GetRowPosition(idx_t row_id) const {
		auto &collection = *right_rows[row_id >> NearestJoinHeaps::COLLECTION_SHIFT];
		if (collection.keeps_all_rows) {
			return row_id;
		}
		auto &kept_positions = collection.kept_positions;
		const auto position = row_id & NearestJoinHeaps::POSITION_MASK;
		auto entry = std::lower_bound(kept_positions.begin(), kept_positions.end(), position);
		D_ASSERT(entry != kept_positions.end() && *entry == position);
		return collection.first_row_id + NumericCast<idx_t>(entry - kept_positions.begin());
	}

	mutex lock;
	//! The rows of the left side, if that is the materialized side
	ColumnDataCollection left_data;
	ColumnDataAppendState left_append_state;
	//! The rows of the right side: all of them, or per thread the ones that it kept while it ranked the rows as they
	//! were streamed
	vector<unique_ptr<NearestJoinRightRows>> right_rows;
	//! Whether the right rows are ranked as they are streamed, with heaps for all left rows per thread.
	//! Otherwise they are ranked once all of them are materialized, for a batch of left rows at a time
	bool ranks_stream = false;
	//! The number of right rows that are kept per left row
	idx_t capacity = 0;
	//! The number of left rows that are joined per scan of the right side
	idx_t batch_size = 0;
	//! Reserves the memory of the heaps of all threads
	unique_ptr<TemporaryMemoryState> temporary_memory_state;
};

unique_ptr<GlobalSinkState> PhysicalNearestJoin::GetGlobalSinkState(ClientContext &context) const {
	auto result = make_uniq<NearestJoinGlobalSinkState>(context, *this);
	if (!materialize_left) {
		result->AddRightRows(context, *this, true);
	}
	return std::move(result);
}

SinkResultType PhysicalNearestJoin::Sink(ExecutionContext &context, DataChunk &chunk, OperatorSinkInput &input) const {
	auto &gstate = input.global_state.Cast<NearestJoinGlobalSinkState>();
	lock_guard<mutex> guard(gstate.lock);
	if (materialize_left) {
		gstate.left_data.Append(gstate.left_append_state, chunk);
	} else {
		auto &right_rows = gstate.AllRightRows();
		right_rows.rows.Append(right_rows.append_state, chunk);
	}
	return SinkResultType::NEED_MORE_INPUT;
}

//===--------------------------------------------------------------------===//
// Finalize
//===--------------------------------------------------------------------===//
static idx_t SaturatingMultiply(idx_t left, idx_t right) {
	idx_t result;
	return TryMultiplyOperator::Operation(left, right, result) ? result : NumericLimits<idx_t>::Maximum();
}

static idx_t GetThreadCount(ClientContext &context) {
	return NumericCast<idx_t>(TaskScheduler::GetScheduler(context).NumberOfThreads());
}

//! Whether to rank the right rows as they are streamed, which takes heaps for all left rows per thread
static bool RanksStream(ClientContext &context, const PhysicalNearestJoin &op, NearestJoinGlobalSinkState &gstate) {
	const auto thread_count = GetThreadCount(context);
	const auto left_count = gstate.left_data.Count();
	// the stream has to be about as parallel as ranking the batches of left rows would be
	const auto stream_threads = MinValue<idx_t>(op.RightChild().EstimatedThreadCount(), thread_count);
	if (2 * stream_threads < MinValue<idx_t>(left_count, thread_count)) {
		return false;
	}
	// and the heaps have to fit in memory
	auto heap_size = SaturatingMultiply(left_count, op.nearest_count);
	heap_size = SaturatingMultiply(heap_size, NearestJoinEntrySize(op.ranking->GetReturnType()));
	const auto total_size = SaturatingMultiply(heap_size, thread_count);
	if (total_size > BufferManager::GetBufferManager(context).GetMaxMemory()) {
		return false;
	}
	auto &memory_state = *gstate.temporary_memory_state;
	memory_state.SetRemainingSizeAndUpdateReservation(context.GetContext(), total_size);
	return memory_state.GetReservation() >= total_size;
}

//! Sizes the batches of left rows so that the heaps of all threads fit in the reservation
static void SetBatchSize(ClientContext &context, const PhysicalNearestJoin &op, NearestJoinGlobalSinkState &gstate,
                         idx_t max_batch_size) {
	const auto thread_count = GetThreadCount(context);
	const auto row_size = gstate.capacity * NearestJoinEntrySize(op.ranking->GetReturnType());
	auto &memory_state = *gstate.temporary_memory_state;
	memory_state.SetRemainingSizeAndUpdateReservation(context.GetContext(), thread_count * max_batch_size * row_size);
	const auto batch_size = memory_state.GetReservation() / thread_count / row_size;
	gstate.batch_size = MaxValue<idx_t>(MinValue<idx_t>(batch_size, max_batch_size), 1);
}

static void LogFinalize(ClientContext &context, const PhysicalNearestJoin &op, NearestJoinGlobalSinkState &gstate,
                        const char *mode) {
	DUCKDB_LOG(context, PhysicalOperatorLogType, op, "PhysicalNearestJoin", "Finalize",
	           {{"mode", mode},
	            {"capacity", to_string(gstate.capacity)},
	            {"batch_size", to_string(gstate.batch_size)},
	            {"reservation", to_string(gstate.temporary_memory_state->GetReservation())}});
}

SinkFinalizeType PhysicalNearestJoin::Finalize(Pipeline &pipeline, Event &event, ClientContext &context,
                                               OperatorSinkFinalizeInput &input) const {
	auto &gstate = input.global_state.Cast<NearestJoinGlobalSinkState>();
	if (materialize_left) {
		gstate.ranks_stream = gstate.left_data.Count() > 0 && RanksStream(context, *this, gstate);
		if (gstate.ranks_stream) {
			gstate.capacity = nearest_count;
			gstate.batch_size = gstate.left_data.Count();
			LogFinalize(context, *this, gstate, "STREAM_RIGHT");
		} else {
			gstate.AddRightRows(context, *this, true);
		}
		return gstate.left_data.Count() == 0 ? SinkFinalizeType::NO_OUTPUT_POSSIBLE : SinkFinalizeType::READY;
	}

	gstate.capacity = MinValue<idx_t>(nearest_count, gstate.AllRightRows().rows.Count());
	if (gstate.capacity == 0) {
		return EmptyResultIfRHSIsEmpty() ? SinkFinalizeType::NO_OUTPUT_POSSIBLE : SinkFinalizeType::READY;
	}
	SetBatchSize(context, *this, gstate, STANDARD_VECTOR_SIZE);
	LogFinalize(context, *this, gstate, "STREAM_LEFT");
	return SinkFinalizeType::READY;
}

//===--------------------------------------------------------------------===//
// Ranking
//===--------------------------------------------------------------------===//
enum class NearestJoinStage : uint8_t {
	//! Rank the right rows for the next batch of left rows
	RANK,
	//! Return the matches of the batch
	MATCHES,
	//! Return the left rows of the batch that have no match
	UNMATCHED
};

//! What a thread needs to rank pairs of rows, and to return the rows of a batch of left rows
struct NearestJoinLocalState {
	NearestJoinLocalState(ClientContext &context, const PhysicalNearestJoin &op)
	    : executor(context, *op.ranking), ranks_by_sort_key(RanksBySortKey(op.ranking->GetReturnType())),
	      sort_key_modifiers(op.order_type, OrderByNullType::NULLS_LAST),
	      kept(make_unsafe_uniq_array<bool>(STANDARD_VECTOR_SIZE)), left_sel(STANDARD_VECTOR_SIZE),
	      fetch_sel(STANDARD_VECTOR_SIZE), gather_sel(STANDARD_VECTOR_SIZE), matches(STANDARD_VECTOR_SIZE),
	      row_ids(STANDARD_VECTOR_SIZE), gather_order(STANDARD_VECTOR_SIZE) {
		auto &allocator = Allocator::Get(context);
		auto &left_types = op.LeftChild().GetTypes();
		auto &right_types = op.RightChild().GetTypes();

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
		if (!right_types.empty()) {
			fetch_chunk.Initialize(allocator, right_types);
			gather_chunk.Initialize(allocator, right_types);
		}
	}

	//! Prepares to rank the rows of the materialized side, which are scanned, with chunks of the other side
	void InitializeRanking(const PhysicalNearestJoin &op, const ColumnDataCollection &materialized, bool scans_left) {
		auto &scan_columns = scans_left ? op.ranking_left_columns : op.ranking_right_columns;
		auto &other_columns = scans_left ? op.ranking_right_columns : op.ranking_left_columns;
		auto &other_types = scans_left ? op.RightChild().GetTypes() : op.LeftChild().GetTypes();
		vector<LogicalType> types;
		for (auto &column : other_columns) {
			types.push_back(other_types[column]);
		}
		other_chunk.InitializeEmpty(types);
		materialized.InitializeScan(scan_state, scan_columns);
		materialized.InitializeScanChunk(scan_state, scan_chunk);
	}

	//! Evaluates the ranking on [referenced left columns, referenced right columns]
	ExpressionExecutor executor;
	DataChunk ranking_input;
	DataChunk rankings;
	//! Whether the rankings are compared as sort keys, which are created for the order of the join
	const bool ranks_by_sort_key;
	const OrderModifiers sort_key_modifiers;
	DataChunk sort_keys;
	//! The columns that the ranking references: scanned from the materialized side, and of a chunk of the other side
	ColumnDataScanState scan_state;
	DataChunk scan_chunk;
	DataChunk other_chunk;
	//! Which rows of a right chunk are kept by a left row
	unsafe_unique_array<bool> kept;
	//! The heaps of a batch of left rows
	unique_ptr<NearestJoinHeaps> heaps;

	NearestJoinStage stage = NearestJoinStage::RANK;
	//! The left rows of the chunk that are in the current batch
	idx_t batch_offset = 0;
	idx_t batch_count = 0;
	//! The heap of the first left row of the batch
	idx_t first_heap = 0;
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
static const Vector &ComputeRankings(NearestJoinLocalState &state) {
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

//! Ranks the rows of a right chunk for `left_count` rows of a left chunk, evaluating the ranking once per pair of
//! rows. The chunks have the columns that the ranking references
static void RankChunks(NearestJoinLocalState &state, NearestJoinHeaps &heaps, DataChunk &left, idx_t left_offset,
                       idx_t left_count, idx_t first_heap, DataChunk &right, idx_t first_row_id) {
	auto &ranking_input = state.ranking_input;
	const auto left_width = left.ColumnCount();
	const auto right_width = right.ColumnCount();
	const auto right_count = right.size();
	// as in a cross product, the smaller side is the one that is repeated as constants
	if (right_count >= left_count) {
		for (idx_t i = 0; i < right_width; i++) {
			ranking_input.data[left_width + i].Reference(right.data[i]);
		}
		ranking_input.SetCardinalityUnsafe(right_count);
		for (idx_t left_row = 0; left_row < left_count; left_row++) {
			for (idx_t i = 0; i < left_width; i++) {
				ConstantVector::Reference(ranking_input.data[i], count_t(right_count), left.data[i],
				                          left_offset + left_row, left.size());
			}
			heaps.InsertRightRows(first_heap + left_row, ComputeRankings(state), first_row_id, state.kept.get());
		}
		return;
	}
	for (idx_t i = 0; i < left_width; i++) {
		ranking_input.data[i].Slice(left.data[i], left_offset, left_offset + left_count);
	}
	ranking_input.SetCardinalityUnsafe(left_count);
	for (idx_t right_row = 0; right_row < right_count; right_row++) {
		for (idx_t i = 0; i < right_width; i++) {
			ConstantVector::Reference(ranking_input.data[left_width + i], count_t(left_count), right.data[i], right_row,
			                          right_count);
		}
		if (heaps.InsertLeftRows(first_heap, ComputeRankings(state), first_row_id + right_row)) {
			state.kept[right_row] = true;
		}
	}
}

//! Starts to return the rows of the batch, given the heap of its first left row
static void StartOutput(const PhysicalNearestJoin &op, NearestJoinLocalState &state, const NearestJoinHeaps &heaps,
                        idx_t first_heap) {
	state.first_heap = first_heap;
	state.unmatched_count = 0;
	if (op.join_type == JoinType::LEFT) {
		for (idx_t left_row = 0; left_row < state.batch_count; left_row++) {
			if (heaps.MatchCount(first_heap + left_row) == 0) {
				state.unmatched_count++;
			}
		}
	}
	state.output_row = 0;
	state.output_match = 0;
	state.stage = NearestJoinStage::MATCHES;
}

//! Ranks all right rows, which are materialized, for the left rows of the batch
static void RankBatch(ExecutionContext &context, const PhysicalNearestJoin &op, NearestJoinGlobalSinkState &sink,
                      NearestJoinLocalState &state, DataChunk &input) {
	if (!state.heaps) {
		state.heaps = CreateHeaps(BufferAllocator::Get(context.client), op, sink.batch_size, sink.capacity);
	}
	auto &heaps = *state.heaps;
	heaps.Reset(state.batch_count);
	state.other_chunk.ReferenceColumns(input, op.ranking_left_columns);

	auto &right_data = sink.AllRightRows().rows;
	right_data.InitializeScan(state.scan_state, op.ranking_right_columns);
	idx_t chunk_index = 0;
	while (right_data.Scan(state.scan_state, state.scan_chunk)) {
		context.client.InterruptCheck();
		const auto first_row_id = chunk_index * STANDARD_VECTOR_SIZE;
		chunk_index++;
		if (state.scan_chunk.size() == 0) {
			continue;
		}
		RankChunks(state, heaps, state.other_chunk, state.batch_offset, state.batch_count, 0, state.scan_chunk,
		           first_row_id);
	}
	heaps.Sort(state.batch_count);
	StartOutput(op, state, heaps, 0);
}

//! Ranks a chunk of right rows for all left rows, which are materialized, and keeps the right rows that a left row
//! keeps
static void RankStream(ExecutionContext &context, const PhysicalNearestJoin &op, NearestJoinGlobalSinkState &sink,
                       NearestJoinLocalState &state, NearestJoinRightRows &kept_rows, DataChunk &input) {
	if (!kept_rows.heaps) {
		kept_rows.heaps = CreateHeaps(BufferAllocator::Get(context.client), op, sink.left_data.Count(), sink.capacity);
	}
	const auto right_count = input.size();
	const auto first_row_id = kept_rows.first_row_id + kept_rows.position_count;
	std::fill_n(state.kept.get(), right_count, false);
	state.other_chunk.ReferenceColumns(input, op.ranking_right_columns);

	sink.left_data.InitializeScan(state.scan_state, op.ranking_left_columns);
	idx_t left_row = 0;
	while (sink.left_data.Scan(state.scan_state, state.scan_chunk)) {
		const auto left_count = state.scan_chunk.size();
		RankChunks(state, *kept_rows.heaps, state.scan_chunk, 0, left_count, left_row, state.other_chunk, first_row_id);
		left_row += left_count;
	}

	idx_t kept_count = 0;
	for (idx_t i = 0; i < right_count; i++) {
		if (state.kept[i]) {
			state.fetch_sel.set_index(kept_count++, i);
			kept_rows.kept_positions.push_back(kept_rows.position_count + i);
		}
	}
	if (kept_count > 0 && kept_rows.rows.ColumnCount() > 0) {
		kept_rows.rows.Append(kept_rows.append_state, input, state.fetch_sel, kept_count);
	}
	kept_rows.position_count += right_count;
}

//===--------------------------------------------------------------------===//
// Output
//===--------------------------------------------------------------------===//
//! Gathers the right rows of `count` matches into the right columns of the result, fetching every chunk once
static void GatherRightRows(NearestJoinGlobalSinkState &sink, NearestJoinLocalState &state,
                            const NearestJoinHeaps &heaps, idx_t count, DataChunk &result, idx_t result_offset) {
	auto &row_ids = state.row_ids;
	auto &gather_order = state.gather_order;
	heaps.GetRowIds(state.matches, count, row_ids);
	for (idx_t i = 0; i < count; i++) {
		row_ids[i] = sink.GetRowPosition(row_ids[i]);
		gather_order[i] = i;
	}
	std::sort(gather_order.begin(), gather_order.begin() + NumericCast<int64_t>(count),
	          [&](idx_t left, idx_t right) { return row_ids[left] < row_ids[right]; });

	state.gather_chunk.Reset();
	idx_t position = 0;
	while (position < count) {
		// the row ids of the rows of a chunk differ in their offset in the chunk
		const auto chunk_id = row_ids[gather_order[position]] / STANDARD_VECTOR_SIZE;
		idx_t fetch_count = 0;
		for (; position < count; position++) {
			const auto match = gather_order[position];
			if (row_ids[match] / STANDARD_VECTOR_SIZE != chunk_id) {
				break;
			}
			state.fetch_sel.set_index(fetch_count++, row_ids[match] % STANDARD_VECTOR_SIZE);
			state.gather_sel.set_index(match, position);
		}
		const auto row_id = chunk_id * STANDARD_VECTOR_SIZE;
		auto &collection = sink.right_rows[row_id >> NearestJoinHeaps::COLLECTION_SHIFT]->rows;
		collection.FetchChunk((row_id & NearestJoinHeaps::POSITION_MASK) / STANDARD_VECTOR_SIZE, state.fetch_chunk);
		state.gather_chunk.Append(state.fetch_chunk, state.fetch_sel, fetch_count);
	}
	// return the gathered rows in the order of the matches
	for (idx_t i = 0; i < state.gather_chunk.ColumnCount(); i++) {
		result.data[result_offset + i].Slice(state.gather_chunk.data[i], state.gather_sel, count);
	}
}

//! Returns the next matches of the batch: the left rows in order, each with its matches from best to worst
static void EmitMatches(const PhysicalNearestJoin &op, NearestJoinGlobalSinkState &sink, NearestJoinLocalState &state,
                        const NearestJoinHeaps &heaps, DataChunk &input, DataChunk &result) {
	idx_t count = 0;
	while (state.output_row < state.batch_count) {
		const auto heap = state.first_heap + state.output_row;
		if (state.output_match == heaps.MatchCount(heap)) {
			state.output_row++;
			state.output_match = 0;
			continue;
		}
		if (count == STANDARD_VECTOR_SIZE) {
			break;
		}
		state.left_sel.set_index(count, state.batch_offset + state.output_row);
		state.matches[count] = heaps.MatchIndex(heap, state.output_match);
		state.output_match++;
		count++;
	}
	if (count == 0) {
		return;
	}
	result.Slice(input, state.left_sel, count);
	if (state.gather_chunk.ColumnCount() > 0) {
		GatherRightRows(sink, state, heaps, count, result, input.ColumnCount());
	}
	if (!op.output_ranking) {
		return;
	}
	auto &ranking_vector = result.data.back();
	if (!state.ranks_by_sort_key) {
		heaps.WriteRankings(state.matches, count, ranking_vector);
		return;
	}
	// the heaps keep the sort keys of the rankings
	state.sort_keys.Reset();
	auto &sort_keys = state.sort_keys.data[0];
	heaps.WriteRankings(state.matches, count, sort_keys);
	for (auto entry : sort_keys.Values<string_t>()) {
		if (entry.IsValid()) {
			CreateSortKeyHelpers::DecodeSortKey(entry.GetValue(), ranking_vector, entry.GetIndex(),
			                                    state.sort_key_modifiers);
		} else {
			FlatVector::SetNull(ranking_vector, entry.GetIndex(), true);
		}
	}
	FlatVector::SetSize(ranking_vector, count);
}

//! Returns the left rows of the batch that have no match, with NULLs for the other columns
static void EmitUnmatched(NearestJoinLocalState &state, const NearestJoinHeaps &heaps, DataChunk &input,
                          DataChunk &result) {
	idx_t count = 0;
	for (idx_t left_row = 0; left_row < state.batch_count; left_row++) {
		if (heaps.MatchCount(state.first_heap + left_row) == 0) {
			state.left_sel.set_index(count++, state.batch_offset + left_row);
		}
	}
	D_ASSERT(count == state.unmatched_count);
	result.Slice(input, state.left_sel, count);
	for (idx_t i = input.ColumnCount(); i < result.ColumnCount(); i++) {
		ConstantVector::SetNull(result.data[i], count_t(count));
	}
}

//! Returns the next rows of the batch, and whether these are its last ones
static bool EmitBatch(const PhysicalNearestJoin &op, NearestJoinGlobalSinkState &sink, NearestJoinLocalState &state,
                      const NearestJoinHeaps &heaps, DataChunk &input, DataChunk &result) {
	if (state.stage == NearestJoinStage::MATCHES) {
		EmitMatches(op, sink, state, heaps, input, result);
		if (state.output_row < state.batch_count) {
			return false;
		}
		if (state.unmatched_count > 0 && result.size() > 0) {
			// the unmatched rows are returned as a separate chunk
			state.stage = NearestJoinStage::UNMATCHED;
			return false;
		}
	}
	if (state.unmatched_count > 0) {
		EmitUnmatched(state, heaps, input, result);
	}
	state.stage = NearestJoinStage::RANK;
	return true;
}

//===--------------------------------------------------------------------===//
// Operator
//===--------------------------------------------------------------------===//
class NearestJoinOperatorState : public CachingOperatorState {
public:
	//! Not set if the right rows are streamed, and materialized instead of ranked
	unique_ptr<NearestJoinLocalState> local;
	//! The right rows that the thread keeps, if it ranks the right rows as they are streamed
	optional_ptr<NearestJoinRightRows> kept_rows;
};

unique_ptr<OperatorState> PhysicalNearestJoin::GetOperatorState(ExecutionContext &context) const {
	auto &sink = sink_state->Cast<NearestJoinGlobalSinkState>();
	auto result = make_uniq<NearestJoinOperatorState>();
	if (!materialize_left) {
		result->local = make_uniq<NearestJoinLocalState>(context.client, *this);
		result->local->InitializeRanking(*this, sink.AllRightRows().rows, false);
	} else if (sink.ranks_stream) {
		result->local = make_uniq<NearestJoinLocalState>(context.client, *this);
		result->local->InitializeRanking(*this, sink.left_data, true);
		lock_guard<mutex> guard(sink.lock);
		result->kept_rows = sink.AddRightRows(context.client, *this, false);
	}
	return std::move(result);
}

OperatorResultType PhysicalNearestJoin::ExecuteInternal(ExecutionContext &context, DataChunk &input, DataChunk &chunk,
                                                        GlobalOperatorState &gstate, OperatorState &state_p) const {
	D_ASSERT(input.size() > 0);
	auto &state = state_p.Cast<NearestJoinOperatorState>();
	auto &sink = sink_state->Cast<NearestJoinGlobalSinkState>();

	if (materialize_left) {
		// the right rows are streamed: the join returns its rows as a source, after the last right row
		if (sink.ranks_stream) {
			RankStream(context, *this, sink, *state.local, *state.kept_rows, input);
		} else {
			lock_guard<mutex> guard(sink.lock);
			auto &right_rows = sink.AllRightRows();
			right_rows.rows.Append(right_rows.append_state, input);
		}
		return OperatorResultType::NEED_MORE_INPUT;
	}

	if (sink.capacity == 0) {
		// there are no right rows to match
		if (EmptyResultIfRHSIsEmpty()) {
			return OperatorResultType::FINISHED;
		}
		PhysicalComparisonJoin::ConstructEmptyJoinResult(join_type, false, input, chunk);
		return OperatorResultType::NEED_MORE_INPUT;
	}

	auto &local = *state.local;
	if (local.stage == NearestJoinStage::RANK) {
		local.batch_count = MinValue<idx_t>(sink.batch_size, input.size() - local.batch_offset);
		RankBatch(context, *this, sink, local, input);
	}
	if (!EmitBatch(*this, sink, local, *local.heaps, input, chunk)) {
		return OperatorResultType::HAVE_MORE_OUTPUT;
	}
	// move on to the next batch of the input
	local.batch_offset += local.batch_count;
	if (local.batch_offset < input.size()) {
		return OperatorResultType::HAVE_MORE_OUTPUT;
	}
	local.batch_offset = 0;
	return OperatorResultType::NEED_MORE_INPUT;
}

//===--------------------------------------------------------------------===//
// Source
//===--------------------------------------------------------------------===//
class NearestJoinGlobalSourceState : public GlobalSourceState {
public:
	idx_t MaxThreads() override {
		return MaxValue<idx_t>((left_count + batch_size - 1) / batch_size, 1);
	}

	//! Claims the next batch of left rows, which are rows of one chunk of the left side
	bool ClaimBatch(idx_t &chunk_index, idx_t &offset, idx_t &count) {
		lock_guard<mutex> guard(batch_lock);
		if (next_row >= left_count) {
			return false;
		}
		chunk_index = next_row / STANDARD_VECTOR_SIZE;
		offset = next_row % STANDARD_VECTOR_SIZE;
		count = MinValue<idx_t>(MinValue<idx_t>(batch_size, STANDARD_VECTOR_SIZE - offset), left_count - next_row);
		next_row += count;
		return true;
	}

	mutex batch_lock;
	idx_t left_count = 0;
	idx_t batch_size = STANDARD_VECTOR_SIZE;
	idx_t next_row = 0;
	//! Whether there are right rows to match
	bool has_right_rows = false;
	//! The progress is counted in matches: a left row is finished when it has returned this many
	idx_t matches_per_row = 1;
	atomic<idx_t> finished_matches {0};
	//! The heaps of all left rows, if the right rows were ranked as they were streamed
	unique_ptr<NearestJoinHeaps> heaps;
};

class NearestJoinLocalSourceState : public LocalSourceState {
public:
	NearestJoinLocalSourceState(ClientContext &context, const PhysicalNearestJoin &op, NearestJoinGlobalSinkState &sink)
	    : local(context, op) {
		left_chunk.Initialize(Allocator::Get(context), op.LeftChild().GetTypes());
		if (!sink.ranks_stream) {
			local.InitializeRanking(op, sink.AllRightRows().rows, false);
		}
	}

	NearestJoinLocalState local;
	//! The chunk of the left side that the batch is in
	DataChunk left_chunk;
	optional_idx left_chunk_index;
	//! The matches of the batch that are counted as finished
	idx_t finished_matches = 0;
};

unique_ptr<GlobalSourceState> PhysicalNearestJoin::GetGlobalSourceState(ClientContext &context) const {
	auto &sink = sink_state->Cast<NearestJoinGlobalSinkState>();
	auto result = make_uniq<NearestJoinGlobalSourceState>();
	const auto left_count = sink.left_data.Count();
	result->left_count = left_count;
	if (sink.ranks_stream) {
		// merge the heaps of the threads
		for (auto &right_rows : sink.right_rows) {
			if (!right_rows->heaps) {
				continue;
			}
			if (!result->heaps) {
				result->heaps = std::move(right_rows->heaps);
			} else {
				result->heaps->Merge(*right_rows->heaps, left_count);
				right_rows->heaps.reset();
			}
		}
		if (result->heaps) {
			result->heaps->Sort(left_count);
			result->has_right_rows = true;
			result->matches_per_row = sink.capacity;
		}
		return std::move(result);
	}
	sink.capacity = MinValue<idx_t>(nearest_count, sink.AllRightRows().rows.Count());
	if (sink.capacity > 0) {
		// a batch per thread joins fewer left rows than there are threads times a chunk on all threads
		const auto thread_count = GetThreadCount(context);
		const auto max_batch_size =
		    MinValue<idx_t>((left_count + thread_count - 1) / thread_count, STANDARD_VECTOR_SIZE);
		SetBatchSize(context, *this, sink, MaxValue<idx_t>(max_batch_size, 1));
		LogFinalize(context, *this, sink, "MATERIALIZE");
		result->batch_size = sink.batch_size;
		result->has_right_rows = true;
		result->matches_per_row = sink.capacity;
	}
	return std::move(result);
}

unique_ptr<LocalSourceState> PhysicalNearestJoin::GetLocalSourceState(ExecutionContext &context,
                                                                      GlobalSourceState &gstate) const {
	auto &sink = sink_state->Cast<NearestJoinGlobalSinkState>();
	return make_uniq<NearestJoinLocalSourceState>(context.client, *this, sink);
}

SourceResultType PhysicalNearestJoin::GetDataInternal(ExecutionContext &context, DataChunk &chunk,
                                                      OperatorSourceInput &input) const {
	auto &sink = sink_state->Cast<NearestJoinGlobalSinkState>();
	auto &gstate = input.global_state.Cast<NearestJoinGlobalSourceState>();
	auto &lstate = input.local_state.Cast<NearestJoinLocalSourceState>();
	auto &state = lstate.local;
	auto &left_chunk = lstate.left_chunk;
	if (!gstate.has_right_rows && EmptyResultIfRHSIsEmpty()) {
		return SourceResultType::FINISHED;
	}

	while (chunk.size() == 0) {
		if (state.stage == NearestJoinStage::RANK) {
			idx_t chunk_index;
			if (!gstate.ClaimBatch(chunk_index, state.batch_offset, state.batch_count)) {
				return SourceResultType::FINISHED;
			}
			if (!lstate.left_chunk_index.IsValid() || lstate.left_chunk_index.GetIndex() != chunk_index) {
				sink.left_data.FetchChunk(chunk_index, left_chunk);
				lstate.left_chunk_index = chunk_index;
			}
			D_ASSERT(state.batch_offset + state.batch_count <= left_chunk.size());
			if (!gstate.has_right_rows) {
				// there are no right rows to match
				D_ASSERT(state.batch_count == left_chunk.size());
				PhysicalComparisonJoin::ConstructEmptyJoinResult(join_type, false, left_chunk, chunk);
				gstate.finished_matches += state.batch_count;
				continue;
			}
			if (sink.ranks_stream) {
				StartOutput(*this, state, *gstate.heaps, chunk_index * STANDARD_VECTOR_SIZE + state.batch_offset);
			} else {
				RankBatch(context, *this, sink, state, left_chunk);
			}
		}
		auto &heaps = sink.ranks_stream ? *gstate.heaps : *state.heaps;
		const bool finished = EmitBatch(*this, sink, state, heaps, left_chunk, chunk);
		const auto finished_rows = finished ? state.batch_count : state.output_row;
		const auto finished_matches = finished_rows * gstate.matches_per_row + (finished ? 0 : state.output_match);
		gstate.finished_matches += finished_matches - lstate.finished_matches;
		lstate.finished_matches = finished ? 0 : finished_matches;
	}
	return SourceResultType::HAVE_MORE_OUTPUT;
}

ProgressData PhysicalNearestJoin::GetProgress(ClientContext &context, GlobalSourceState &gstate_p) const {
	auto &gstate = gstate_p.Cast<NearestJoinGlobalSourceState>();
	ProgressData result;
	result.total = static_cast<double>(gstate.left_count) * static_cast<double>(gstate.matches_per_row);
	result.done = static_cast<double>(gstate.finished_matches.load());
	if (gstate.left_count == 0 || (!gstate.has_right_rows && EmptyResultIfRHSIsEmpty())) {
		// there are no rows to return
		result.done = result.total = 1;
	}
	return result;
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

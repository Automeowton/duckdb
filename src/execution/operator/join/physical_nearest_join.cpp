#include "duckdb/execution/operator/join/physical_nearest_join.hpp"

#include "duckdb/common/algorithm.hpp"
#include "duckdb/common/atomic.hpp"
#include "duckdb/common/bitset.hpp"
#include "duckdb/common/enum_util.hpp"
#include "duckdb/common/operator/comparison_operators.hpp"
#include "duckdb/common/operator/multiply.hpp"
#include "duckdb/common/set.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/common/types/datetime.hpp"
#include "duckdb/common/types/hugeint.hpp"
#include "duckdb/common/types/interval.hpp"
#include "duckdb/common/types/row/tuple_data_collection.hpp"
#include "duckdb/common/types/uhugeint.hpp"
#include "duckdb/common/vector/constant_vector.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/execution/aggregate_hashtable.hpp"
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

PhysicalNearestJoin::PhysicalNearestJoin(
    PhysicalPlan &physical_plan, LogicalOperator &op, PhysicalOperator &left, PhysicalOperator &right,
    unique_ptr<Expression> ranking_p, unique_ptr<Expression> ranking_key_p, vector<unique_ptr<Expression>> left_keys_p,
    vector<unique_ptr<Expression>> right_keys_p, JoinType join_type, idx_t nearest_count, OrderType order_type,
    bool include_null_rankings, bool output_ranking, bool approx, bool materialize_left, idx_t estimated_cardinality)
    : PhysicalJoin(physical_plan, op, PhysicalOperatorType::NEAREST_JOIN, join_type, estimated_cardinality),
      ranking_key(std::move(ranking_key_p)), left_keys(std::move(left_keys_p)), right_keys(std::move(right_keys_p)),
      nearest_count(nearest_count), order_type(order_type), include_null_rankings(include_null_rankings),
      output_ranking(output_ranking), approx(approx), materialize_left(materialize_left) {
	D_ASSERT(join_type == JoinType::INNER || join_type == JoinType::LEFT);
	D_ASSERT(left_keys.size() == right_keys.size());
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
	//! Offers a right row to a left row, for every pair of them. Sets `kept` for the pairs whose right row is kept
	virtual void InsertPairs(const idx_t left_rows[], const Vector &rankings, const idx_t row_ids[], bool kept[]) = 0;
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

	void InsertPairs(const idx_t left_rows[], const Vector &rankings, const idx_t row_ids[], bool kept[]) override {
		auto heaps = Entries();
		auto values = rankings.Values<T>();
		for (auto entry : values) {
			const auto pair = entry.GetIndex();
			const auto left_row = left_rows[pair];
			auto heap = heaps + left_row * capacity;
			auto &count = counts[left_row];
			if (entry.IsValid() && Rejects(heap, count, entry.GetValueUnsafe())) {
				continue;
			}
			if (Insert(heap, count, entry.IsValid(), entry.GetValueUnsafe(), row_ids[pair])) {
				kept[pair] = true;
			}
		}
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

//! Whether the rankings are compared as sort keys: if they are ranked by a key, and for all types but the fixed-width
//! ones, strings and blobs
static bool RanksBySortKey(const PhysicalNearestJoin &op) {
	if (op.ranking_key) {
		return true;
	}
	auto &type = op.ranking->GetReturnType();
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
static idx_t NearestJoinEntrySize(const PhysicalNearestJoin &op) {
	auto &type = op.ranking->GetReturnType();
	if (RanksBySortKey(op)) {
		return sizeof(NearestJoinEntry<string_t>);
	}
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
	if (RanksBySortKey(op)) {
		// the sort keys are created for the order of the join, the lowest ones rank first
		return make_uniq<TypedNearestJoinHeaps<string_t, LessThan>>(allocator, left_count, capacity,
		                                                            op.include_null_rankings);
	}
	if (type.id() == LogicalTypeId::TIME_TZ) {
		// compares the times in UTC instead of their bits
		return CreateTypedHeaps<dtime_tz_t>(allocator, op, left_count, capacity);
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
// Key Groups
//===--------------------------------------------------------------------===//
//! Evaluates the keys of the rows of a side
struct NearestJoinKeyExecutor {
	NearestJoinKeyExecutor(ClientContext &context, const vector<unique_ptr<Expression>> &key_expressions)
	    : executor(context, key_expressions) {
		vector<LogicalType> types;
		for (auto &key : key_expressions) {
			types.push_back(key->GetReturnType());
		}
		keys.Initialize(Allocator::Get(context), types);
	}

	DataChunk &Execute(DataChunk &input) {
		keys.Reset();
		executor.Execute(input, keys);
		return keys;
	}

	ExpressionExecutor executor;
	DataChunk keys;
};

//! The rows of the materialized side, grouped by their keys. A row of the other side is only ranked against the rows
//! of the group of its keys. A row of a group has the columns that the ranking references, and its position
class NearestJoinKeyGroups {
public:
	NearestJoinKeyGroups(ClientContext &context, const vector<unique_ptr<Expression>> &keys,
	                     const vector<LogicalType> &types, const vector<idx_t> &ranking_columns)
	    : ranking_columns(ranking_columns), addresses(LogicalType::POINTER), new_groups(STANDARD_VECTOR_SIZE) {
		vector<LogicalType> key_types;
		for (auto &key : keys) {
			key_types.push_back(key->GetReturnType());
		}
		// the group of a key is kept after it
		table = make_uniq<GroupedAggregateHashTable>(context, BufferAllocator::Get(context), std::move(key_types),
		                                             vector<LogicalType>(), vector<AggregateObject>(),
		                                             GroupedAggregateHashTable::InitialCapacity(), 0ULL,
		                                             TupleDataValidityType::CAN_HAVE_NULL_VALUES, sizeof(idx_t));
		group_offset = table->GetLayout().GetTrailingRegionOffset();

		vector<LogicalType> row_types;
		for (auto &column : ranking_columns) {
			row_types.push_back(types[column]);
		}
		row_types.push_back(LogicalType::UBIGINT);
		row_chunk.InitializeEmpty(row_types);
		positions.Initialize(Allocator::Get(context), {LogicalType::UBIGINT});
		auto layout = make_shared_ptr<TupleDataLayout>();
		layout->Initialize(std::move(row_types), TupleDataValidityType::CAN_HAVE_NULL_VALUES);
		rows = make_uniq<TupleDataCollection>(context, std::move(layout), MemoryTag::HASH_TABLE);
		// the rows are gathered by their locations
		rows->InitializeAppend(append_state, TupleDataPinProperties::KEEP_EVERYTHING_PINNED);
	}

public:
	//! Adds the rows of a chunk, given their keys and the position of the first row
	void Append(DataChunk &keys, DataChunk &chunk, idx_t first_position) {
		const auto count = chunk.size();
		if (count == 0) {
			return;
		}
		const auto new_count = table->FindOrCreateGroups(keys, addresses, new_groups);
		auto address_data = FlatVector::GetData<data_ptr_t>(addresses);
		for (idx_t i = 0; i < new_count; i++) {
			Store<idx_t>(group_count++, address_data[new_groups.get_index(i)] + group_offset);
		}
		for (idx_t i = 0; i < count; i++) {
			row_groups.push_back(Load<idx_t>(address_data[i] + group_offset));
		}

		positions.Reset();
		auto position_writer = FlatVector::Writer<uint64_t>(positions.data[0], count);
		for (idx_t i = 0; i < count; i++) {
			position_writer.WriteValue(first_position + i);
		}
		for (idx_t i = 0; i < ranking_columns.size(); i++) {
			row_chunk.data[i].Reference(chunk.data[ranking_columns[i]]);
		}
		row_chunk.data[ranking_columns.size()].Reference(positions.data[0]);
		row_chunk.SetCardinalityUnsafe(count);
		rows->Append(append_state, row_chunk);
		auto locations = FlatVector::GetData<data_ptr_t>(append_state.chunk_state.row_locations);
		row_locations.insert(row_locations.end(), locations, locations + count);
	}

	//! Orders the rows by their group, once all of them are added
	void Finalize() {
		group_offsets.assign(group_count + 1, 0);
		for (auto group : row_groups) {
			group_offsets[group + 1]++;
		}
		for (idx_t group = 0; group < group_count; group++) {
			group_offsets[group + 1] += group_offsets[group];
		}
		unsafe_vector<idx_t> next_offsets(group_offsets.begin(), group_offsets.end());
		unsafe_vector<data_ptr_t> ordered_locations(row_locations.size());
		for (idx_t row = 0; row < row_groups.size(); row++) {
			ordered_locations[next_offsets[row_groups[row]]++] = row_locations[row];
		}
		row_locations = std::move(ordered_locations);
		unsafe_vector<idx_t>().swap(row_groups);
	}

	//! Finds the group of every key, which is INVALID_INDEX if no row has the key
	void Lookup(DataChunk &keys, AggregateHTLookupState &state, SelectionVector &found, idx_t groups[]) const {
		std::fill_n(groups, keys.size(), DConstants::INVALID_INDEX);
		const auto found_count = table->LookupGroups(keys, state, found);
		auto address_data = FlatVector::GetData<data_ptr_t>(state.addresses);
		for (idx_t i = 0; i < found_count; i++) {
			const auto row = found.get_index(i);
			groups[row] = Load<idx_t>(address_data[row] + group_offset);
		}
	}

public:
	//! The rows, and their locations ordered by group: those of a group start at its offset
	unique_ptr<TupleDataCollection> rows;
	unsafe_vector<data_ptr_t> row_locations;
	unsafe_vector<idx_t> group_offsets;

private:
	//! The columns of a chunk that the ranking references
	const vector<idx_t> &ranking_columns;
	//! The group of every key
	unique_ptr<GroupedAggregateHashTable> table;
	idx_t group_offset;
	idx_t group_count = 0;
	Vector addresses;
	SelectionVector new_groups;
	//! The group of every row, in the order that the rows are added in
	unsafe_vector<idx_t> row_groups;
	TupleDataAppendState append_state;
	DataChunk row_chunk;
	DataChunk positions;
};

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

public:
	//! Keeps the rows of a chunk that are selected, which are the next right rows that are ranked
	void KeepRows(DataChunk &chunk, const SelectionVector &sel, idx_t count) {
		kept_bits.resize((position_count + chunk.size() + 63) / 64, 0);
		for (idx_t i = 0; i < count; i++) {
			const auto position = position_count + sel.get_index(i);
			kept_bits[position / 64] |= uint64_t(1) << (position % 64);
		}
		if (count > 0 && rows.ColumnCount() > 0) {
			rows.Append(append_state, chunk, sel, count);
		}
		position_count += chunk.size();
	}

	//! Returns the row id of a match as the position of the right row in `rows`
	idx_t GetRowPosition(idx_t row_id) const {
		if (keeps_all_rows) {
			return row_id;
		}
		const auto position = row_id & NearestJoinHeaps::POSITION_MASK;
		const auto word = position / 64;
		const auto bit = uint64_t(1) << (position % 64);
		D_ASSERT(kept_bits[word] & bit);
		return first_row_id + kept_before[word] + bitset<64>(kept_bits[word] & (bit - 1)).count();
	}

	//! Prepares to fetch the rows, once all of them are added
	void InitializeFetch() {
		kept_before.resize(kept_bits.size());
		idx_t kept_count = 0;
		for (idx_t word = 0; word < kept_bits.size(); word++) {
			kept_before[word] = kept_count;
			kept_count += bitset<64>(kept_bits[word]).count();
		}
		chunk_locations.clear();
		ColumnDataScanState scan_state;
		rows.InitializeScan(scan_state);
		idx_t chunk_index, segment_index, row_index;
		while (rows.NextScanIndex(scan_state, chunk_index, segment_index, row_index)) {
			// a row is fetched from the chunk of its position
			D_ASSERT(row_index == chunk_locations.size() * STANDARD_VECTOR_SIZE);
			chunk_locations.emplace_back(segment_index, chunk_index);
		}
		rows.InitializeScan(fetch_state, ColumnDataScanProperties::ALLOW_ZERO_COPY);
	}

	//! Fetches a chunk of the rows, which is valid until the next chunk is fetched with the state
	void FetchChunk(ColumnDataLocalScanState &lstate, idx_t chunk, DataChunk &result) {
		auto &location = chunk_locations[chunk];
		result.Reset();
		rows.ScanAtIndex(fetch_state, lstate, result, location.second, location.first, chunk * STANDARD_VECTOR_SIZE);
	}

public:
	ColumnDataCollection rows;
	ColumnDataAppendState append_state;
	//! The row id of the first right row
	const idx_t first_row_id;
	//! Whether `rows` has all right rows. Otherwise it has the right rows that were kept, in the order of their
	//! positions
	const bool keeps_all_rows;
	//! The number of right rows that were ranked as they were streamed
	idx_t position_count = 0;
	//! The heaps of the thread that ranked the rows as they were streamed
	unique_ptr<NearestJoinHeaps> heaps;

private:
	//! Whether the right row at a position was kept, and the number of rows that were kept before every 64 positions
	unsafe_vector<uint64_t> kept_bits;
	unsafe_vector<idx_t> kept_before;
	//! The segment and the chunk in it of every chunk of the rows
	unsafe_vector<pair<idx_t, idx_t>> chunk_locations;
	ColumnDataParallelScanState fetch_state;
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

	//! Materializes right rows and groups them by their keys, if there are any. Requires the lock
	void AppendRightRows(DataChunk &chunk, optional_ptr<NearestJoinKeyExecutor> key_executor) {
		auto &all_rows = AllRightRows();
		if (groups) {
			groups->Append(key_executor->keys, chunk, all_rows.rows.Count());
		}
		all_rows.rows.Append(all_rows.append_state, chunk);
	}

	//! Groups the rows of the right side, all of which are materialized
	void GroupRightRows(ClientContext &context, const PhysicalNearestJoin &op) {
		if (op.HasKeys()) {
			groups = make_uniq<NearestJoinKeyGroups>(context, op.right_keys, op.RightChild().GetTypes(),
			                                         op.ranking_right_columns);
		}
	}

	//! Groups the rows of the left side, all of which are materialized
	void GroupLeftRows(ClientContext &context, const PhysicalNearestJoin &op) {
		if (!op.HasKeys()) {
			return;
		}
		groups =
		    make_uniq<NearestJoinKeyGroups>(context, op.left_keys, op.LeftChild().GetTypes(), op.ranking_left_columns);
		NearestJoinKeyExecutor key_executor(context, op.left_keys);
		DataChunk chunk;
		left_data.InitializeScanChunk(chunk);
		ColumnDataScanState scan_state;
		left_data.InitializeScan(scan_state);
		idx_t position = 0;
		while (left_data.Scan(scan_state, chunk)) {
			groups->Append(key_executor.Execute(chunk), chunk, position);
			position += chunk.size();
		}
		groups->Finalize();
	}

	//! Returns the row id of a match as the position of the right row in the rows of its collection
	idx_t GetRowPosition(idx_t row_id) const {
		return right_rows[row_id >> NearestJoinHeaps::COLLECTION_SHIFT]->GetRowPosition(row_id);
	}

	//! Prepares to fetch the right rows, once all of them are added
	void InitializeFetch() {
		for (auto &rows : right_rows) {
			rows->InitializeFetch();
		}
	}

	mutex lock;
	//! The rows of the left side, if that is the materialized side
	ColumnDataCollection left_data;
	ColumnDataAppendState left_append_state;
	//! The rows of the right side: all of them, or per thread the ones that it kept while it ranked the rows as they
	//! were streamed
	vector<unique_ptr<NearestJoinRightRows>> right_rows;
	//! The rows of the materialized side by their keys, if the join has keys: the left rows if the right rows are
	//! ranked as they are streamed, and the right rows otherwise
	unique_ptr<NearestJoinKeyGroups> groups;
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
		result->GroupRightRows(context, *this);
	}
	return std::move(result);
}

class NearestJoinLocalSinkState : public LocalSinkState {
public:
	//! Evaluates the keys of the right rows that are materialized
	unique_ptr<NearestJoinKeyExecutor> key_executor;
};

unique_ptr<LocalSinkState> PhysicalNearestJoin::GetLocalSinkState(ExecutionContext &context) const {
	auto result = make_uniq<NearestJoinLocalSinkState>();
	if (!materialize_left && HasKeys()) {
		result->key_executor = make_uniq<NearestJoinKeyExecutor>(context.client, right_keys);
	}
	return std::move(result);
}

SinkResultType PhysicalNearestJoin::Sink(ExecutionContext &context, DataChunk &chunk, OperatorSinkInput &input) const {
	auto &gstate = input.global_state.Cast<NearestJoinGlobalSinkState>();
	auto &lstate = input.local_state.Cast<NearestJoinLocalSinkState>();
	if (lstate.key_executor) {
		lstate.key_executor->Execute(chunk);
	}
	lock_guard<mutex> guard(gstate.lock);
	if (materialize_left) {
		gstate.left_data.Append(gstate.left_append_state, chunk);
	} else {
		gstate.AppendRightRows(chunk, lstate.key_executor.get());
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
	heap_size = SaturatingMultiply(heap_size, NearestJoinEntrySize(op));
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
	const auto row_size = gstate.capacity * NearestJoinEntrySize(op);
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
			gstate.GroupLeftRows(context, *this);
			LogFinalize(context, *this, gstate, "STREAM_RIGHT");
		} else {
			gstate.AddRightRows(context, *this, true);
			gstate.GroupRightRows(context, *this);
		}
		return gstate.left_data.Count() == 0 ? SinkFinalizeType::NO_OUTPUT_POSSIBLE : SinkFinalizeType::READY;
	}

	gstate.capacity = MinValue<idx_t>(nearest_count, gstate.AllRightRows().rows.Count());
	if (gstate.capacity == 0) {
		return EmptyResultIfRHSIsEmpty() ? SinkFinalizeType::NO_OUTPUT_POSSIBLE : SinkFinalizeType::READY;
	}
	if (gstate.groups) {
		gstate.groups->Finalize();
	}
	gstate.InitializeFetch();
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
	    : executor(context, *op.ranking), ranks_by_sort_key(RanksBySortKey(op)),
	      sort_key_modifiers(op.order_type, OrderByNullType::NULLS_LAST),
	      kept(make_unsafe_uniq_array<bool>(STANDARD_VECTOR_SIZE)), pair_locations(LogicalType::POINTER),
	      left_sel(STANDARD_VECTOR_SIZE), fetch_sel(STANDARD_VECTOR_SIZE), gather_sel(STANDARD_VECTOR_SIZE),
	      matches(STANDARD_VECTOR_SIZE), row_ids(STANDARD_VECTOR_SIZE), gather_order(STANDARD_VECTOR_SIZE) {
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
		if (op.ranking_key) {
			ranking_key_executor = make_uniq<ExpressionExecutor>(context, *op.ranking_key);
			keyed_rankings.Initialize(allocator, {op.ranking_key->GetReturnType(), op.ranking->GetReturnType()});
			keyed_modifiers.assign(2, sort_key_modifiers);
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

	//! Prepares to rank the rows of chunks of one side with the groups of their keys, which have the rows of the
	//! other side
	void InitializeGroups(ClientContext &context, const PhysicalNearestJoin &op, const NearestJoinKeyGroups &groups,
	                      bool groups_left_p) {
		groups_left = groups_left_p;
		key_executor = make_uniq<NearestJoinKeyExecutor>(context, groups_left ? op.right_keys : op.left_keys);
		key_input.InitializeEmpty(groups_left ? op.RightChild().GetTypes() : op.LeftChild().GetTypes());
		found_sel.Initialize(STANDARD_VECTOR_SIZE);
		row_groups.resize(STANDARD_VECTOR_SIZE);
		pair_sel.Initialize(STANDARD_VECTOR_SIZE);
		pair_values.resize(STANDARD_VECTOR_SIZE);
		pair_kept = make_unsafe_uniq_array<bool>(STANDARD_VECTOR_SIZE);
		auto &row_types = groups.rows->GetLayout().GetTypes();
		TupleDataCollection::InitializeChunkState(gather_state, row_types);
		group_rows.Initialize(Allocator::Get(context), row_types);
	}

	//! Finds the groups of `count` rows of a chunk
	void LookupGroups(const NearestJoinKeyGroups &groups, DataChunk &input, idx_t offset, idx_t count) {
		if (offset == 0 && count == input.size()) {
			key_input.Reference(input);
		} else {
			for (idx_t i = 0; i < input.ColumnCount(); i++) {
				key_input.data[i].Slice(input.data[i], offset, offset + count);
			}
			key_input.SetCardinalityUnsafe(count);
		}
		groups.Lookup(key_executor->Execute(key_input), lookup_state, found_sel, row_groups.data());
	}

	//! Evaluates the ranking on [referenced left columns, referenced right columns]
	ExpressionExecutor executor;
	DataChunk ranking_input;
	DataChunk rankings;
	//! Whether the rankings are compared as sort keys, which are created for the order of the join
	const bool ranks_by_sort_key;
	const OrderModifiers sort_key_modifiers;
	DataChunk sort_keys;
	//! Evaluates the key that the rankings are ranked by, if any. The sort keys are those of [key, ranking]
	unique_ptr<ExpressionExecutor> ranking_key_executor;
	DataChunk keyed_rankings;
	vector<OrderModifiers> keyed_modifiers;
	//! The columns that the ranking references: scanned from the materialized side, and of a chunk of the other side
	ColumnDataScanState scan_state;
	DataChunk scan_chunk;
	DataChunk other_chunk;
	//! Which rows of a right chunk are kept by a left row
	unsafe_unique_array<bool> kept;
	//! The heaps of a batch of left rows
	unique_ptr<NearestJoinHeaps> heaps;

	//! Whether the groups have the left rows, if the join has keys
	bool groups_left = false;
	//! The groups of the rows of a chunk
	unique_ptr<NearestJoinKeyExecutor> key_executor;
	DataChunk key_input;
	AggregateHTLookupState lookup_state;
	SelectionVector found_sel;
	unsafe_vector<idx_t> row_groups;
	//! Pairs of a row of the chunk and a row of its group: the location of the row of the group, the row of the chunk,
	//! and what that row is in the heaps (its heap for a left row, its row id for a right row)
	Vector pair_locations;
	SelectionVector pair_sel;
	unsafe_vector<idx_t> pair_values;
	unsafe_unique_array<bool> pair_kept;
	//! The rows of the groups of the pairs
	TupleDataChunkState gather_state;
	DataChunk group_rows;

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
	vector<ColumnDataLocalScanState> fetch_states;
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
	auto &sort_keys = state.sort_keys.data[0];
	const auto count = state.ranking_input.size();
	if (!state.ranking_key_executor) {
		CreateSortKeyHelpers::CreateSortKeyWithValidity(state.rankings.data[0], sort_keys, state.sort_key_modifiers,
		                                                count);
		return sort_keys;
	}
	// rank by the key of the ranking, and keep the ranking after it
	auto &keyed_rankings = state.keyed_rankings;
	keyed_rankings.Reset();
	state.ranking_key_executor->ExecuteExpression(state.rankings, keyed_rankings.data[0]);
	keyed_rankings.data[1].Reference(state.rankings.data[0]);
	keyed_rankings.SetCardinalityUnsafe(count);
	CreateSortKeyHelpers::CreateSortKey(keyed_rankings, state.keyed_modifiers, sort_keys);
	auto ranking_validity = state.rankings.data[0].Validity();
	if (ranking_validity.CanHaveNull()) {
		for (idx_t i = 0; i < count; i++) {
			if (!ranking_validity.IsValid(i)) {
				FlatVector::SetNull(sort_keys, i, true);
			}
		}
	}
	return sort_keys;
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

//! Ranks pairs of a row of a chunk and a row of its group, evaluating the ranking once for all of them
static void RankPairs(NearestJoinLocalState &state, NearestJoinHeaps &heaps, const NearestJoinKeyGroups &groups,
                      DataChunk &chunk, idx_t pair_count) {
	auto &group_rows = state.group_rows;
	auto &incremental_sel = *FlatVector::IncrementalSelectionVector();
	TupleDataCollection::ResetCachedCastVectors(state.gather_state, state.gather_state.column_ids);
	group_rows.Reset();
	FlatVector::SetSize(state.pair_locations, count_t(pair_count));
	groups.rows->Gather(state.pair_locations, incremental_sel, pair_count, group_rows, incremental_sel,
	                    state.gather_state.cached_cast_vectors);
	group_rows.SetCardinalityUnsafe(pair_count);

	// the last column of a row of a group is its position
	auto &ranking_input = state.ranking_input;
	const auto group_width = group_rows.ColumnCount() - 1;
	const auto chunk_width = chunk.ColumnCount();
	const auto group_offset = state.groups_left ? 0 : chunk_width;
	const auto chunk_offset = state.groups_left ? group_width : 0;
	for (idx_t i = 0; i < group_width; i++) {
		ranking_input.data[group_offset + i].Reference(group_rows.data[i]);
	}
	for (idx_t i = 0; i < chunk_width; i++) {
		ranking_input.data[chunk_offset + i].Slice(chunk.data[i], state.pair_sel, pair_count);
	}
	ranking_input.SetCardinalityUnsafe(pair_count);
	auto &rankings = ComputeRankings(state);

	auto positions = FlatVector::GetData<idx_t>(group_rows.data[group_width]);
	auto pair_kept = state.pair_kept.get();
	if (!state.groups_left) {
		// the position of a right row is its row id
		heaps.InsertPairs(state.pair_values.data(), rankings, positions, pair_kept);
		return;
	}
	// the position of a left row is its heap
	std::fill_n(pair_kept, pair_count, false);
	heaps.InsertPairs(positions, rankings, state.pair_values.data(), pair_kept);
	for (idx_t pair = 0; pair < pair_count; pair++) {
		if (pair_kept[pair]) {
			state.kept[state.pair_sel.get_index(pair)] = true;
		}
	}
}

//! Ranks `count` rows of a chunk against the rows of the groups of their keys. The chunk has the columns that the
//! ranking references. `first_value` is what the first row is in the heaps: its heap, or its row id
static void RankGroups(ExecutionContext &context, NearestJoinLocalState &state, NearestJoinHeaps &heaps,
                       const NearestJoinKeyGroups &groups, DataChunk &chunk, idx_t offset, idx_t count,
                       idx_t first_value) {
	auto pair_locations = FlatVector::GetDataMutable<data_ptr_t>(state.pair_locations);
	idx_t pair_count = 0;
	for (idx_t row = 0; row < count; row++) {
		const auto group = state.row_groups[row];
		if (group == DConstants::INVALID_INDEX) {
			// no row has the keys of this row
			continue;
		}
		auto position = groups.group_offsets[group];
		const auto end = groups.group_offsets[group + 1];
		while (position < end) {
			const auto next_count = MinValue<idx_t>(end - position, STANDARD_VECTOR_SIZE - pair_count);
			memcpy(pair_locations + pair_count, groups.row_locations.data() + position,
			       next_count * sizeof(data_ptr_t));
			for (idx_t i = 0; i < next_count; i++) {
				state.pair_sel.set_index(pair_count + i, offset + row);
				state.pair_values[pair_count + i] = first_value + row;
			}
			position += next_count;
			pair_count += next_count;
			if (pair_count == STANDARD_VECTOR_SIZE) {
				context.client.InterruptCheck();
				RankPairs(state, heaps, groups, chunk, pair_count);
				pair_count = 0;
			}
		}
	}
	if (pair_count > 0) {
		RankPairs(state, heaps, groups, chunk, pair_count);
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
	if (sink.groups) {
		// the left rows of the batch are ranked against the right rows of their groups
		state.LookupGroups(*sink.groups, input, state.batch_offset, state.batch_count);
		RankGroups(context, state, heaps, *sink.groups, state.other_chunk, state.batch_offset, state.batch_count, 0);
		heaps.Sort(state.batch_count);
		StartOutput(op, state, heaps, 0);
		return;
	}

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

	if (sink.groups) {
		// the right rows are ranked for the left rows of their groups
		state.LookupGroups(*sink.groups, input, 0, right_count);
		RankGroups(context, state, *kept_rows.heaps, *sink.groups, state.other_chunk, 0, right_count, first_row_id);
	} else {
		sink.left_data.InitializeScan(state.scan_state, op.ranking_left_columns);
		idx_t left_row = 0;
		while (sink.left_data.Scan(state.scan_state, state.scan_chunk)) {
			const auto left_count = state.scan_chunk.size();
			RankChunks(state, *kept_rows.heaps, state.scan_chunk, 0, left_count, left_row, state.other_chunk,
			           first_row_id);
			left_row += left_count;
		}
	}

	idx_t kept_count = 0;
	for (idx_t i = 0; i < right_count; i++) {
		if (state.kept[i]) {
			state.fetch_sel.set_index(kept_count++, i);
		}
	}
	kept_rows.KeepRows(input, state.fetch_sel, kept_count);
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
		const auto collection_index = row_id >> NearestJoinHeaps::COLLECTION_SHIFT;
		if (collection_index >= state.fetch_states.size()) {
			state.fetch_states.resize(sink.right_rows.size());
		}
		sink.right_rows[collection_index]->FetchChunk(state.fetch_states[collection_index],
		                                              (row_id & NearestJoinHeaps::POSITION_MASK) / STANDARD_VECTOR_SIZE,
		                                              state.fetch_chunk);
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
	if (!state.ranking_key_executor) {
		for (auto entry : sort_keys.Values<string_t>()) {
			if (entry.IsValid()) {
				CreateSortKeyHelpers::DecodeSortKey(entry.GetValue(), ranking_vector, entry.GetIndex(),
				                                    state.sort_key_modifiers);
			} else {
				FlatVector::SetNull(ranking_vector, entry.GetIndex(), true);
			}
		}
		FlatVector::SetSize(ranking_vector, count);
		return;
	}
	// the sort keys are those of the key of the ranking and the ranking
	auto &keyed_rankings = state.keyed_rankings;
	keyed_rankings.Reset();
	for (auto entry : sort_keys.Values<string_t>()) {
		if (entry.IsValid()) {
			CreateSortKeyHelpers::DecodeSortKey(entry.GetValue(), keyed_rankings, entry.GetIndex(),
			                                    state.keyed_modifiers);
		} else {
			FlatVector::SetNull(keyed_rankings.data[1], entry.GetIndex(), true);
		}
	}
	FlatVector::SetSize(keyed_rankings.data[1], count);
	ranking_vector.Reference(keyed_rankings.data[1]);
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
	//! Evaluates the keys of the right rows, if they are streamed and materialized
	unique_ptr<NearestJoinKeyExecutor> key_executor;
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
	} else if (sink.groups) {
		result->key_executor = make_uniq<NearestJoinKeyExecutor>(context.client, right_keys);
	}
	if (result->local && sink.groups) {
		result->local->InitializeGroups(context.client, *this, *sink.groups, sink.ranks_stream);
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
			if (state.key_executor) {
				state.key_executor->Execute(input);
			}
			lock_guard<mutex> guard(sink.lock);
			sink.AppendRightRows(input, state.key_executor.get());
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
			if (sink.groups) {
				local.InitializeGroups(context, op, *sink.groups, false);
			}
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
	sink.InitializeFetch();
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
		if (sink.groups) {
			sink.groups->Finalize();
		}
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
	if (HasKeys()) {
		vector<string> keys;
		for (idx_t i = 0; i < left_keys.size(); i++) {
			keys.push_back(
			    StringUtil::Format("%s IS NOT DISTINCT FROM %s", left_keys[i]->ToString(), right_keys[i]->ToString()));
		}
		result["Keys"] = StringUtil::Join(keys, "\n");
	}
	SetEstimatedCardinality(result, estimated_cardinality);
	return result;
}

} // namespace duckdb

#include "duckdb/optimizer/common_subplan_optimizer.hpp"

#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/cte_inlining.hpp"
#include "duckdb/optimizer/column_binding_replacer.hpp"
#include "duckdb/planner/operator/list.hpp"
#include "duckdb/common/serializer/memory_stream.hpp"
#include "duckdb/common/serializer/binary_serializer.hpp"
#include "duckdb/common/arena_containers/arena_unordered_map.hpp"
#include "duckdb/common/arena_containers/arena_vector.hpp"
#include "duckdb/common/unordered_set.hpp"
#include "duckdb/common/limits.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/column_binding_map.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/expression_barrier.hpp"
#include "duckdb/planner/logical_operator_repeatability.hpp"

#include <algorithm>

namespace duckdb {

//===--------------------------------------------------------------------===//
// Subplan Signature/Info
//===--------------------------------------------------------------------===//
static const LogicalOperator &GetChild(const LogicalOperator &op, idx_t child_idx) {
	return *op.children[child_idx];
}

static LogicalOperator &GetChild(LogicalOperator &op, idx_t child_idx) {
	return op.children[child_idx].write();
}

//! The scans and expression operators that produce the expanded bindings of a subplan
template <class OP>
struct ExpandedBindingSources {
	using scan_type = typename std::conditional<std::is_const<OP>::value, const LogicalGet, LogicalGet>::type;

	vector<reference<scan_type>> scans;
	vector<reference<OP>> expression_sources;
};

template <class OP>
static vector<ColumnBinding> GetExpandedColumnBindingsInternal(OP &op,
                                                               optional_ptr<ExpandedBindingSources<OP>> sources) {
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_FILTER:
	case LogicalOperatorType::LOGICAL_ORDER_BY:
	case LogicalOperatorType::LOGICAL_LIMIT:
	case LogicalOperatorType::LOGICAL_TOP_N:
		return GetExpandedColumnBindingsInternal(GetChild(op, 0), sources);
	case LogicalOperatorType::LOGICAL_WINDOW:
	case LogicalOperatorType::LOGICAL_UNNEST: {
		auto bindings = GetExpandedColumnBindingsInternal(GetChild(op, 0), sources);
		const auto table_index = op.GetTableIndex()[0];
		for (auto col_idx : ProjectionIndex::GetIndexes(op.expressions.size())) {
			bindings.emplace_back(table_index, col_idx);
		}
		return bindings;
	}
	case LogicalOperatorType::LOGICAL_ANY_JOIN:
	case LogicalOperatorType::LOGICAL_ASOF_JOIN:
	case LogicalOperatorType::LOGICAL_COMPARISON_JOIN: {
		auto &join = op.template Cast<LogicalJoin>();
		if (join.join_type == JoinType::RIGHT_SEMI || join.join_type == JoinType::RIGHT_ANTI) {
			return GetExpandedColumnBindingsInternal(GetChild(op, 1), sources);
		}
		auto left_bindings = GetExpandedColumnBindingsInternal(GetChild(op, 0), sources);
		if (join.join_type == JoinType::SEMI || join.join_type == JoinType::ANTI) {
			return left_bindings;
		}
		if (join.join_type == JoinType::MARK) {
			left_bindings.emplace_back(join.mark_index, ProjectionIndex(0));
			return left_bindings;
		}
		auto right_bindings = GetExpandedColumnBindingsInternal(GetChild(op, 1), sources);
		left_bindings.insert(left_bindings.end(), right_bindings.begin(), right_bindings.end());
		return left_bindings;
	}
	case LogicalOperatorType::LOGICAL_CROSS_PRODUCT:
	case LogicalOperatorType::LOGICAL_POSITIONAL_JOIN: {
		auto left_bindings = GetExpandedColumnBindingsInternal(GetChild(op, 0), sources);
		auto right_bindings = GetExpandedColumnBindingsInternal(GetChild(op, 1), sources);
		left_bindings.insert(left_bindings.end(), right_bindings.begin(), right_bindings.end());
		return left_bindings;
	}
	case LogicalOperatorType::LOGICAL_GET:
		if (sources) {
			sources->scans.emplace_back(op.template Cast<LogicalGet>());
		}
		return op.GetColumnBindings();
	case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY:
	case LogicalOperatorType::LOGICAL_PROJECTION:
		if (sources) {
			sources->expression_sources.emplace_back(op);
		}
		return op.GetColumnBindings();
	default:
		return op.GetColumnBindings();
	}
}

static vector<ColumnBinding> GetExpandedColumnBindings(const LogicalOperator &op) {
	return GetExpandedColumnBindingsInternal<const LogicalOperator>(op, nullptr);
}

template <class OP>
static vector<ColumnBinding> GetExpandedColumnBindings(OP &op, ExpandedBindingSources<OP> &sources) {
	return GetExpandedColumnBindingsInternal<OP>(op, sources);
}

static TableIndex GetExpressionOutputTableIndex(const LogicalOperator &op) {
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY:
		return op.Cast<LogicalAggregate>().aggregate_index;
	case LogicalOperatorType::LOGICAL_PROJECTION:
		return op.Cast<LogicalProjection>().table_index;
	default:
		throw InternalException("Operator has no expandable expression outputs");
	}
}

static bool CanShareSubplanExpression(const Expression &expr) {
	if (expr.IsVolatile() || expr.CanThrow() || ExpressionBarrier::Contains(expr)) {
		return false;
	}
	bool unsafe = false;
	ExpressionIterator::VisitExpression<BoundColumnRefExpression>(
	    expr, [&](const BoundColumnRefExpression &ref) { unsafe |= ref.Depth() != 0; });
	ExpressionIterator::VisitExpression<BoundFunctionExpression>(expr, [&](const BoundFunctionExpression &function) {
		unsafe |= ExpressionFilter::IsOptionalExpression(function);
	});
	return !unsafe;
}

static bool CanCombineAggregateState(const BoundAggregateExpression &aggregate) {
	const auto &function = aggregate.Function();
	if (aggregate.IsDistinct() || aggregate.GetOrderBys() ||
	    aggregate.StateExportMode() != AggregateStateExportMode::NONE || !function.HasGetStateTypeCallback() ||
	    function.HasExportAggregateStateCallback() || function.HasImportAggregateStateCallback()) {
		return false;
	}
	// Combining growing states can use more memory than evaluating the original aggregates separately.
	const auto layout = function.GetStateType(aggregate.BindInfo().get());
	return layout.field.IsFixedSize(layout.type);
}

//! The part of an operator that a signature covers
enum class PlanSignatureContent {
	FULL,
	WITHOUT_EXPRESSIONS,
	WITHOUT_TABLE_FILTERS,
};

static void ClearPrivatePredicateMetadata(Expression &expression) {
	expression.SetAlias(Identifier());
	expression.SetQueryLocation(QueryLocation());
	ExpressionIterator::EnumerateChildren(expression,
	                                      [&](ExpressionPtr &child) { ClearPrivatePredicateMetadata(child.write()); });
	auto predicate = ExpressionFilter::GetOptionalFilterChildMutable(expression);
	if (predicate) {
		ClearPrivatePredicateMetadata(*predicate);
	}
}

class PlanSignatureColumnIndexMap {
public:
	explicit PlanSignatureColumnIndexMap(ArenaAllocator &allocator) : to_canonical(allocator) {
	}

public:
	bool Empty() const {
		return to_canonical.empty();
	}

	void Insert(const ProjectionIndex original, const ProjectionIndex canonical) {
		D_ASSERT(to_canonical.find(original) == to_canonical.end());
		to_canonical.emplace(make_pair(original, canonical));
	}

	ProjectionIndex Get(const ProjectionIndex index) const {
		D_ASSERT(!Empty());
		return to_canonical.at(index);
	}

private:
	//! Map from original column index to canonical column index
	arena_unordered_map<ProjectionIndex, ProjectionIndex> to_canonical;
};

class PlanSignatureTableIndexMap {
public:
	explicit PlanSignatureTableIndexMap(ArenaAllocator &allocator_p)
	    : allocator(allocator_p), table_index_map(allocator), to_canonical_table_index(allocator) {
	}

public:
	const arena_unordered_map<TableIndex, PlanSignatureColumnIndexMap> &GetMap() const {
		return table_index_map;
	}

	void AddColumnMapping(TableIndex table_index, ProjectionIndex original, ProjectionIndex canonical) {
		table_index_map.at(table_index).Insert(original, canonical);
	}

	//! Returns a copy of the operator, without its children, that does not depend on the table indexes of the plan.
	//! Returns nullptr if the operator cannot be materialized
	unique_ptr<LogicalOperator> Canonicalize(const LogicalOperator &op, PlanSignatureContent content) {
		Initialize(op);
		auto canonical = op.Copy();
		switch (content) {
		case PlanSignatureContent::WITHOUT_EXPRESSIONS:
			canonical->expressions.clear();
			break;
		case PlanSignatureContent::WITHOUT_TABLE_FILTERS:
			canonical->Cast<LogicalGet>().table_filters.ClearFilters();
			break;
		case PlanSignatureContent::FULL:
			break;
		}
		ConvertTableIndices(*canonical);
		ClearProjectionMaps(*canonical);
		if (!ConvertColumnIndices(*canonical)) {
			return nullptr;
		}
		canonical->children.clear();
		if (!ConvertExpressions(*canonical)) {
			return nullptr;
		}
		return canonical;
	}

private:
	void Initialize(const LogicalOperator &op) {
		to_canonical_table_index.clear();
		table_indices.clear();
		for (auto &child_op : op.children) {
			for (const auto &child_cb : GetExpandedColumnBindings(*child_op)) {
				const auto &original = child_cb.table_index;
				auto it = to_canonical_table_index.find(original);
				if (it != to_canonical_table_index.end()) {
					continue; // We've seen this table index before
				}
				TableIndex canonical(CANONICAL_TABLE_INDEX_OFFSET + to_canonical_table_index.size());
				to_canonical_table_index.emplace(make_pair(original, canonical));
			}
		}
	}

	void ConvertTableIndices(LogicalOperator &op) {
#ifdef D_ASSERT_IS_ENABLED
		const auto table_indices_verification = op.GetTableIndex();
#endif
		switch (op.type) {
		case LogicalOperatorType::LOGICAL_GET:
			ConvertTableIndex(op.Cast<LogicalGet>().table_index, 0);
			break;
		case LogicalOperatorType::LOGICAL_CHUNK_GET:
			ConvertTableIndex(op.Cast<LogicalColumnDataGet>().table_index, 0);
			break;
		case LogicalOperatorType::LOGICAL_EXPRESSION_GET:
			ConvertTableIndex(op.Cast<LogicalExpressionGet>().table_index, 0);
			break;
		case LogicalOperatorType::LOGICAL_DUMMY_SCAN:
			ConvertTableIndex(op.Cast<LogicalDummyScan>().table_index, 0);
			break;
		case LogicalOperatorType::LOGICAL_CTE_REF:
			ConvertTableIndex(op.Cast<LogicalCTERef>().table_index, 0);
			break;
		case LogicalOperatorType::LOGICAL_PROJECTION:
			ConvertTableIndex(op.Cast<LogicalProjection>().table_index, 0);
			break;
		case LogicalOperatorType::LOGICAL_PIVOT:
			ConvertTableIndex(op.Cast<LogicalPivot>().pivot_index, 0);
			break;
		case LogicalOperatorType::LOGICAL_UNNEST:
			ConvertTableIndex(op.Cast<LogicalUnnest>().unnest_index, 0);
			break;
		case LogicalOperatorType::LOGICAL_WINDOW:
			ConvertTableIndex(op.Cast<LogicalWindow>().window_index, 0);
			break;
		case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY: {
			auto &aggr = op.Cast<LogicalAggregate>();
			ConvertTableIndex(aggr.group_index, 0);
			ConvertTableIndex(aggr.aggregate_index, 1);
			if (aggr.groupings_index.IsValid()) {
				ConvertTableIndex(aggr.groupings_index, 2);
			}
			break;
		}
		case LogicalOperatorType::LOGICAL_ANY_JOIN:
		case LogicalOperatorType::LOGICAL_COMPARISON_JOIN: {
			auto &join = op.Cast<LogicalJoin>();
			if (join.join_type == JoinType::MARK) {
				ConvertTableIndex(join.mark_index, 0);
			}
			break;
		}
		case LogicalOperatorType::LOGICAL_UNION:
		case LogicalOperatorType::LOGICAL_EXCEPT:
		case LogicalOperatorType::LOGICAL_INTERSECT:
			ConvertTableIndex(op.Cast<LogicalSetOperation>().table_index, 0);
			break;
		default:
			break;
		}
#ifdef D_ASSERT_IS_ENABLED
		D_ASSERT(table_indices == table_indices_verification);
#endif
	}

	static void ClearProjectionMaps(LogicalOperator &op) {
		switch (op.type) {
		case LogicalOperatorType::LOGICAL_ANY_JOIN:
		case LogicalOperatorType::LOGICAL_COMPARISON_JOIN: {
			auto &join = op.Cast<LogicalJoin>();
			join.left_projection_map.clear();
			join.right_projection_map.clear();
			break;
		}
		case LogicalOperatorType::LOGICAL_FILTER:
			op.Cast<LogicalFilter>().projection_map.clear();
			break;
		case LogicalOperatorType::LOGICAL_ORDER_BY:
			op.Cast<LogicalOrder>().projection_map.clear();
			break;
		default:
			break;
		}
	}

	void ConvertTableIndex(TableIndex &table_index, const idx_t i) {
		D_ASSERT(table_indices.size() == i);
		D_ASSERT(table_index_map.find(table_index) == table_index_map.end());
		table_index_map.emplace(table_index, PlanSignatureColumnIndexMap(allocator));
		table_indices.emplace_back(table_index);
		table_index = TableIndex(CANONICAL_TABLE_INDEX_OFFSET + to_canonical_table_index.size() + i);
	}

	bool ConvertColumnIndices(LogicalOperator &op) {
		if (op.type == LogicalOperatorType::LOGICAL_GET) {
			auto &get = op.Cast<LogicalGet>();
			// Source ordinality is represented by the bound operators.
			get.source_ordinality = OrdinalityType::WITHOUT_ORDINALITY;
			// Grab selected GET columns and populate with all possible columns
			const auto column_ids = get.GetColumnIds();
			get.GetMutableColumnIds().clear();
			for (idx_t col_idx = 0; col_idx < get.names.size(); col_idx++) {
				get.GetMutableColumnIds().push_back(ColumnIndex(col_idx));
			}
			for (const auto &vc : get.virtual_columns) {
				get.GetMutableColumnIds().push_back(ColumnIndex(vc.first));
			}

			// Also don't project any columns out
			const auto projection_ids = get.projection_ids;
			get.projection_ids.clear();

			// FIXME: can probably work for nested columns in the future
			for (const auto &col_id : column_ids) {
				if (col_id.IsVirtualColumn() || col_id.HasChildren()) {
					return false;
				}
			}

			// Filters refer to the columns of the table, so two selected columns cannot refer to the same one
			unordered_map<ProjectionIndex, ProjectionIndex> filter_indexes;
			bool valid_filter_indexes = true;
			get.table_filters.VisitColumns([&](ProjectionIndex column) {
				D_ASSERT(column.GetIndex() < column_ids.size());
				const auto canonical_index = ProjectionIndex(column_ids[column.GetIndex()].GetPrimaryIndex());
				auto entry = filter_indexes.emplace(canonical_index, column);
				valid_filter_indexes = valid_filter_indexes && (entry.second || entry.first->second == column);
			});
			if (!valid_filter_indexes) {
				return false;
			}
			if (!filter_indexes.empty()) {
				get.table_filters.RemapColumns([&](ProjectionIndex column) {
					return ProjectionIndex(column_ids[column.GetIndex()].GetPrimaryIndex());
				});
			}

			// Store mapping for base tables
			auto &column_index_map = table_index_map.at(table_indices[0]);
			if (projection_ids.empty()) {
				for (idx_t col_idx = 0; col_idx < column_ids.size(); col_idx++) {
					ProjectionIndex primary_index(column_ids[col_idx].GetPrimaryIndex());
					column_index_map.Insert(ProjectionIndex(col_idx), primary_index);
				}
			} else {
				for (const auto &proj_id : projection_ids) {
					ProjectionIndex primary_index(column_ids[proj_id].GetPrimaryIndex());
					column_index_map.Insert(proj_id, primary_index);
				}
			}
		}
		if (op.type == LogicalOperatorType::LOGICAL_CHUNK_GET) {
			auto &get = op.Cast<LogicalColumnDataGet>();
			const auto column_ids = get.GetColumnIds();

			unordered_set<column_t> selected_columns;
			for (auto column_id : column_ids) {
				if (!selected_columns.insert(column_id).second) {
					return false;
				}
			}

			// Expose all collection columns so pruning does not change the scan signature.
			vector<column_t> all_column_ids;
			all_column_ids.reserve(get.chunk_types.size());
			for (idx_t column_id = 0; column_id < get.chunk_types.size(); column_id++) {
				all_column_ids.push_back(column_id);
			}
			get.SetColumnIds(std::move(all_column_ids));

			auto &column_index_map = table_index_map.at(table_indices[0]);
			for (idx_t column_idx = 0; column_idx < column_ids.size(); column_idx++) {
				column_index_map.Insert(ProjectionIndex(column_idx), ProjectionIndex(column_ids[column_idx]));
			}
		}
		return true;
	}

	bool ConvertExpressions(LogicalOperator &op) {
		bool can_materialize = true;
		std::function<void(ExpressionPtr &)> convert = [&](ExpressionPtr &expr) {
			if (!expr) {
				return;
			}
			ConvertExpression(expr, can_materialize);
			ExpressionIterator::EnumerateChildren(expr, convert);
		};
		LogicalOperatorVisitor::EnumerateExpressions(op, [&](ExpressionPtr *expr) { convert(*expr); });
		if (op.type == LogicalOperatorType::LOGICAL_GET) {
			auto &get = op.Cast<LogicalGet>();
			for (auto entry : get.table_filters.GetFilters()) {
				convert(ExpressionFilter::GetExpressionFilter(*entry, "CommonSubplanOptimizer").expr);
			}
		}
		return can_materialize;
	}

	void ConvertExpression(ExpressionPtr &expr, bool &can_materialize) {
		if (expr->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
			// Replace column binding
			auto &col_ref = expr->Cast<BoundColumnRefExpression>();
			auto binding = col_ref.Binding();
			auto &table_map = table_index_map.at(binding.table_index);
			if (!table_map.Empty()) {
				// Replace column index
				binding.column_index = table_map.Get(binding.column_index);
			}
			// Replace table index
			binding.table_index = to_canonical_table_index.at(binding.table_index);
			expr = make_uniq<BoundColumnRefExpression>(col_ref.GetReturnType(), binding, col_ref.Depth());
		} else if (!expr->GetAlias().empty() || expr->GetQueryLocation().IsValid()) {
			// The alias and query location do not change what an expression computes
			auto &expression = expr.write();
			expression.SetAlias(Identifier());
			expression.SetQueryLocation(QueryLocation());
		}
		if (ExpressionFilter::GetOptionalFilterChild(*expr)) {
			// Private references index the optional function's arguments, so only clear their metadata.
			ClearPrivatePredicateMetadata(*ExpressionFilter::GetOptionalFilterChildMutable(expr.write()));
		}
		if (expr->IsVolatile()) {
			can_materialize = false;
		}
	}

private:
	//! Offset for table index conversion
	static constexpr idx_t CANONICAL_TABLE_INDEX_OFFSET = 10000000000000;

	//! For batching allocations
	ArenaAllocator &allocator;

	//! Map from original table index to column index map
	arena_unordered_map<TableIndex, PlanSignatureColumnIndexMap> table_index_map;

	//! Temporary map from original table index to canonical table index
	arena_unordered_map<TableIndex, TableIndex> to_canonical_table_index;
	//! Temporary vector to store the original table indices of the operator
	vector<TableIndex> table_indices;
};

class PlanSignatureCreateState;

class PlanSignature {
private:
	PlanSignature(const MemoryStream &stream_p, idx_t offset_p, idx_t length_p,
	              vector<reference<const PlanSignature>> &&child_signatures_p, idx_t operator_count_p)
	    : stream(stream_p), offset(offset_p), length(length_p),
	      signature_hash(ComputeHash(stream_p, offset_p, length_p, child_signatures_p)),
	      child_signatures(std::move(child_signatures_p)), operator_count(operator_count_p) {
	}

public:
	static optional_ptr<const PlanSignature> Create(PlanSignatureCreateState &state, const LogicalOperator &op,
	                                                vector<reference<const PlanSignature>> &&child_signatures,
	                                                const vector<vector<ColumnBinding>> &positional_inputs = {},
	                                                PlanSignatureContent content = PlanSignatureContent::FULL);

	PlanSignature(PlanSignature &&) = default;
	PlanSignature(const PlanSignature &) = delete;

	idx_t OperatorCount() const {
		return operator_count;
	}

	hash_t HashSignature() const {
		return signature_hash;
	}

	bool Equals(const PlanSignature &other) const {
		D_ASSERT(RefersToSameObject(stream, other.stream));
		if (RefersToSameObject(*this, other)) {
			return true;
		}
		if (this->GetSignature() != other.GetSignature()) {
			return false;
		}
		if (this->child_signatures.size() != other.child_signatures.size()) {
			return false;
		}
		// Children are interned before their parents, so their identities prove exact subtree equality.
		for (idx_t child_idx = 0; child_idx < this->child_signatures.size(); ++child_idx) {
			if (!RefersToSameObject(this->child_signatures[child_idx].get(), other.child_signatures[child_idx].get())) {
				return false;
			}
		}
		return true;
	}

private:
	static hash_t ComputeHash(const MemoryStream &stream, idx_t offset, idx_t length,
	                          const vector<reference<const PlanSignature>> &children) {
		auto result = Hash(stream.GetData() + offset, length);
		for (auto &child : children) {
			result = Hash(CombineHash(result, child.get().HashSignature()));
		}
		return result;
	}

	String GetSignature() const {
		return String::Reference(char_ptr_cast(stream.GetData() + offset), NumericCast<uint32_t>(length));
	}

	static bool OperatorIsSupported(const LogicalOperator &op) {
		if (!op.SupportSerialization()) {
			if (op.type != LogicalOperatorType::LOGICAL_GET) {
				return false;
			}
			// signatures only compare scans within this query, they are never deserialized
			auto &get = op.Cast<LogicalGet>();
			if (!get.bind_data || !get.bind_data->IsIdentifiedByCall()) {
				return false;
			}
		}
		switch (op.type) {
		case LogicalOperatorType::LOGICAL_PROJECTION:
		case LogicalOperatorType::LOGICAL_FILTER:
		case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY:
		case LogicalOperatorType::LOGICAL_WINDOW:
		case LogicalOperatorType::LOGICAL_UNNEST:
		case LogicalOperatorType::LOGICAL_LIMIT:
		case LogicalOperatorType::LOGICAL_ORDER_BY:
		case LogicalOperatorType::LOGICAL_TOP_N:
		case LogicalOperatorType::LOGICAL_PIVOT:
		case LogicalOperatorType::LOGICAL_EXPRESSION_GET:
		case LogicalOperatorType::LOGICAL_DUMMY_SCAN:
		case LogicalOperatorType::LOGICAL_COMPARISON_JOIN:
		case LogicalOperatorType::LOGICAL_ANY_JOIN:
		case LogicalOperatorType::LOGICAL_CROSS_PRODUCT:
		case LogicalOperatorType::LOGICAL_POSITIONAL_JOIN:
		case LogicalOperatorType::LOGICAL_ASOF_JOIN:
		case LogicalOperatorType::LOGICAL_UNION:
		case LogicalOperatorType::LOGICAL_EXCEPT:
		case LogicalOperatorType::LOGICAL_INTERSECT:
			return true;
		case LogicalOperatorType::LOGICAL_GET: {
			auto &get = op.Cast<LogicalGet>();
			// A function's arguments do not describe hidden state or volatile work performed by its scan.
			// Only share scans that explicitly promise repeatable results, or scan an ordinary table.
			if (ClassifyLogicalOperatorRepeatability(get) != LogicalOperatorRepeatability::REPEATABLE) {
				return false;
			}
			if (get.bind_data && !get.bind_data->IsIdentifiedByCall() && !get.function.HasSerializationCallbacks() &&
			    get.parameters.empty()) {
				// Without serialization callbacks, the serialized form carries only the call parameters
				// (see LogicalGet::Serialize). A scan without positional parameters - e.g., one created through
				// an attached catalog - keeps its identity solely in the bind data, and its options do not
				// identify what it reads, so equal serialized bytes cannot prove that two scans read the same
				// table.
				return false;
			}
			return true;
		}
		case LogicalOperatorType::LOGICAL_CHUNK_GET:
			// Avoid serializing massive amounts of data (this is here because of the "Test TPCH arrow roundtrip" test)
			return op.Cast<LogicalColumnDataGet>().collection->Count() < 1000;
		default:
			// Unsupported:
			// - case LogicalOperatorType::LOGICAL_COPY_TO_FILE:
			// - case LogicalOperatorType::LOGICAL_SAMPLE:
			// - case LogicalOperatorType::LOGICAL_COPY_DATABASE:
			// - case LogicalOperatorType::LOGICAL_DELIM_GET:
			// - case LogicalOperatorType::LOGICAL_EMPTY_RESULT:
			// - case LogicalOperatorType::LOGICAL_CTE_REF:
			// - case LogicalOperatorType::LOGICAL_JOIN:
			// - case LogicalOperatorType::LOGICAL_DELIM_JOIN:
			// - case LogicalOperatorType::LOGICAL_DEPENDENT_JOIN:
			// - case LogicalOperatorType::LOGICAL_RECURSIVE_CTE:
			// - case LogicalOperatorType::LOGICAL_MATERIALIZED_CTE:
			// - case LogicalOperatorType::LOGICAL_EXTENSION_OPERATOR
			return false;
		}
	}

private:
	const MemoryStream &stream;
	const idx_t offset;
	const idx_t length;

	const hash_t signature_hash;

	vector<reference<const PlanSignature>> child_signatures;
	const idx_t operator_count;
};

struct PlanSignatureHash {
	std::size_t operator()(const PlanSignature &k) const {
		return k.HashSignature();
	}
};

struct PlanSignatureEquality {
	bool operator()(const PlanSignature &a, const PlanSignature &b) const {
		return a.Equals(b);
	}
};

class PlanSignatureCreateState {
public:
	explicit PlanSignatureCreateState(ClientContext &context)
	    : stream(DEFAULT_BLOCK_ALLOC_SIZE), serializer(stream, SignatureOptions()),
	      allocator(BufferAllocator::Get(context)), table_index_map(allocator) {
	}

private:
	static SerializationOptions SignatureOptions() {
		SerializationOptions options;
		// Signatures live only within this optimizer pass and must include every current plan field.
		options.storage_compatibility = StorageCompatibility::Latest();
		return options;
	}

	//! For serializing operators to a binary string
	MemoryStream stream;
	BinarySerializer serializer;

public:
	//! For batching allocations together
	ArenaAllocator allocator;

	//! Manages mappings
	PlanSignatureTableIndexMap table_index_map;

private:
	friend class PlanSignature;

	bool SerializeOperator(const LogicalOperator &op) {
		bool serializable = true;
		serializer.Begin();
		try {
			op.Serialize(serializer);
		} catch (std::exception &) {
			serializable = false;
		}
		serializer.End();
		return serializable;
	}

	const PlanSignature &Intern(PlanSignature signature) {
		auto entry = signatures.find(signature);
		if (entry != signatures.end()) {
			return entry->first.get();
		}
		auto owned = allocator.MakePtr<PlanSignature>(std::move(signature));
		auto &result = *owned;
		signatures.emplace(result, std::move(owned));
		return result;
	}

private:
	//! Own canonical signatures for this discovery pass; parent signatures borrow their children.
	unordered_map<reference<const PlanSignature>, arena_ptr<PlanSignature>, PlanSignatureHash, PlanSignatureEquality>
	    signatures;
};

optional_ptr<const PlanSignature> PlanSignature::Create(PlanSignatureCreateState &state, const LogicalOperator &op,
                                                        vector<reference<const PlanSignature>> &&child_signatures,
                                                        const vector<vector<ColumnBinding>> &positional_inputs,
                                                        PlanSignatureContent content) {
	if (!OperatorIsSupported(op)) {
		return nullptr;
	}

	const auto canonical = state.table_index_map.Canonicalize(op, content);
	if (!canonical) {
		return nullptr; // Cannot materialize, no point in adding it
	}

	// Serialize canonical representation of operator
	const auto offset = state.stream.GetPosition();
	state.serializer.Begin();
	state.serializer.WriteProperty(100, "positional_inputs", positional_inputs);
	state.serializer.End();
	if (!state.SerializeOperator(*canonical)) {
		return nullptr;
	}
	const auto length = state.stream.GetPosition() - offset;

	// Collect some statistics so we can select a good candidate later
	idx_t operator_count = 1;
	for (auto &child_signature : child_signatures) {
		D_ASSERT(RefersToSameObject(state.stream, child_signature.get().stream));
		operator_count += child_signature.get().OperatorCount();
	}
	return state.Intern(PlanSignature(state.stream, offset, length, std::move(child_signatures), operator_count));
}

//! Numbers the operators of a plan while it is only read, and gives write access to them afterwards
class PlanNodes {
public:
	static constexpr idx_t ROOT = 0;

	explicit PlanNodes(const LogicalOperatorPtr &root) {
		nodes.emplace_back(root, ROOT, 0, 0);
	}

public:
	const LogicalOperatorPtr &Get(idx_t node) const {
		return nodes[node].op;
	}

	idx_t Parent(idx_t node) const {
		return nodes[node].parent;
	}

	idx_t Depth(idx_t node) const {
		return nodes[node].depth;
	}

	idx_t Count() const {
		return nodes.size();
	}

	//! Numbers the children of a node, which get consecutive numbers, and returns the number of the first child
	idx_t AddChildren(idx_t node) {
		const auto first_child = nodes.size();
		const auto depth = Depth(node) + 1;
		auto &children = Get(node)->children;
		for (idx_t child_idx = 0; child_idx < children.size(); child_idx++) {
			nodes.emplace_back(children[child_idx], node, child_idx, depth);
		}
		return first_child;
	}

	bool IsWritable() const {
		return !slots.empty();
	}

	//! Makes the numbered operators writable: this copies the ones that are shared with another plan
	void MakeWritable(LogicalOperatorPtr &root) {
		D_ASSERT(!IsWritable());
		D_ASSERT(RefersToSameObject(root, Get(ROOT)));
		slots.reserve(nodes.size());
		slots.emplace_back(root);
		for (idx_t node = 1; node < nodes.size(); node++) {
			auto &slot = slots[nodes[node].parent].get().write().children[nodes[node].child_index];
			slots.emplace_back(slot);
			nodes[node].op = slot;
		}
	}

	LogicalOperatorPtr &GetMutable(idx_t node) {
		D_ASSERT(IsWritable());
		return slots[node];
	}

private:
	struct Node {
		Node(const LogicalOperatorPtr &op, idx_t parent, idx_t child_index, idx_t depth)
		    : op(op), parent(parent), child_index(child_index), depth(depth) {
		}

		reference<const LogicalOperatorPtr> op;
		idx_t parent;
		idx_t child_index;
		idx_t depth;
	};

	vector<Node> nodes;
	vector<reference<LogicalOperatorPtr>> slots;
};

struct Subplan {
	//! The number of the operator in PlanNodes
	idx_t node;
	arena_vector<ColumnBinding> canonical_bindings;
};

struct SubplanInfo {
	SubplanInfo(ArenaAllocator &allocator, idx_t node, arena_vector<idx_t> &&canonical_table_indices_p,
	            arena_vector<ColumnBinding> &&canonical_bindings)
	    : canonical_table_indices(std::move(canonical_table_indices_p)), subplans(allocator),
	      lowest_common_ancestor(node) {
		subplans.push_back({node, std::move(canonical_bindings)});
	}
	arena_vector<idx_t> canonical_table_indices;
	arena_vector<Subplan> subplans;
	idx_t lowest_common_ancestor;
};

using subplan_map_t =
    unordered_map<reference<const PlanSignature>, SubplanInfo, PlanSignatureHash, PlanSignatureEquality>;

//! Append generated CTEs in extraction order at each original lowest common ancestor.
class CommonSubplanCTEPlacement {
public:
	void Insert(LogicalOperatorPtr &ancestor, Identifier name, TableIndex index, idx_t column_count,
	            LogicalOperatorPtr producer) {
		auto entry = insertion_points.emplace(ancestor, ancestor).first;
		auto &consumer = entry->second.get();
		auto cte = make_uniq<LogicalMaterializedCTE>(std::move(name), index, column_count, std::move(producer),
		                                             std::move(consumer), CTEMaterialize::CTE_MATERIALIZE_DEFAULT);
		auto &result = *cte;
		consumer = std::move(cte);
		entry->second = result.children[1];
	}

private:
	//! Earlier CTEs must enclose later ones to preserve pipeline dependencies. The original ancestor slots
	//! identify insertion sites; their consumer tails move into the newly appended CTEs.
	//! Subplans are extracted smallest first, so a site's extractions finish before an enclosing subplan can remove it.
	reference_map_t<LogicalOperatorPtr, reference<LogicalOperatorPtr>> insertion_points;
};

//! Rewrite a consumer scope without revisiting the producers already finalized by this extraction.
class CommonSubplanBindingRewriter : public ColumnBindingReplacer {
public:
	CommonSubplanBindingRewriter(const BindingReplacementGraph &replacements, TableIndex first_cte_index_p)
	    : ColumnBindingReplacer(replacements), first_cte_index(first_cte_index_p) {
	}

	void VisitOperator(LogicalOperator &op) override {
		if (op.type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE &&
		    op.Cast<LogicalMaterializedCTE>().table_index >= first_cte_index) {
			VisitOperator(op.children[1].write());
			VisitOperatorBindings(op);
			return;
		}
		ColumnBindingReplacer::VisitOperator(op);
	}

private:
	TableIndex first_cte_index;
};

//===--------------------------------------------------------------------===//
// CommonSubplanFinder
//===--------------------------------------------------------------------===//
class CommonSubplanFinder {
public:
	CommonSubplanFinder(ClientContext &context, const LogicalOperatorPtr &plan) : state(context), nodes(plan) {
	}

private:
	struct StackNode {
		StackNode(idx_t node, idx_t first_child) : node(node), first_child(first_child), child_index(0) {
		}

		idx_t node;
		idx_t first_child;
		idx_t child_index;
	};

	struct SubplanStats {
		idx_t base_table_count = 0;
		idx_t max_base_table_cardinality = 0;
		bool ends_in_aggregate_or_distinct = false;
	};

	using subplan_stats_map_t = reference_map_t<const LogicalOperator, SubplanStats>;

	template <class OP>
	struct SubplanBindings {
		struct ExpressionSource {
			ExpressionSource(OP &op, const vector<ExpressionPtr> &expressions, SubplanBindings input)
			    : op(op), expressions(expressions), input(make_uniq<SubplanBindings>(std::move(input))) {
			}

			OP &op;
			const vector<ExpressionPtr> &expressions;
			unique_ptr<SubplanBindings> input;
		};

		column_binding_map_t<ColumnBinding> bindings;
		unordered_map<TableIndex, optional_ptr<typename ExpandedBindingSources<OP>::scan_type>> scans;
		unordered_map<TableIndex, unique_ptr<ExpressionSource>> expression_sources;

		bool Contains(const ColumnBinding &binding) const {
			auto scan = scans.find(binding.table_index);
			if (bindings.find(binding) != bindings.end() || (scan != scans.end() && scan->second)) {
				return true;
			}
			auto expression_source = expression_sources.find(binding.table_index);
			if (expression_source == expression_sources.end() || !expression_source->second) {
				return false;
			}
			auto &source = *expression_source->second;
			bool available = true;
			ExpressionIterator::VisitExpression<BoundColumnRefExpression>(
			    *source.expressions[binding.column_index],
			    [&](const BoundColumnRefExpression &ref) { available &= source.input->Contains(ref.Binding()); });
			return available;
		}

		ColumnBinding Expose(const ColumnBinding &binding) {
			auto entry = bindings.find(binding);
			if (entry != bindings.end()) {
				return entry->second;
			}
			ColumnBinding result;
			auto scan_entry = scans.find(binding.table_index);
			if (scan_entry != scans.end() && scan_entry->second) {
				auto &scan = *scan_entry->second;
				// Appending columns preserves existing filter and expression bindings.
				auto column_index = scan.TryGetProjectionIndex(binding.column_index.GetIndex());
				if (!column_index.IsValid()) {
					column_index = scan.AddColumnId(binding.column_index.GetIndex());
				}
				// Scan projections prune columns; they cannot reorder a full-width scan.
				scan.projection_ids.clear();
				result = ColumnBinding(scan.table_index, column_index);
			} else {
				auto &source = *expression_sources.at(binding.table_index);
				ExpressionPtr expression = source.expressions[binding.column_index];
				expression = ExpressionIterator::PreorderReplace<BoundColumnRefExpression>(
				    std::move(expression), [&](const BoundColumnRefExpression &ref) {
					    return ref.WithBinding(source.input->Expose(ref.Binding()));
				    });
				result = ColumnBinding(GetExpressionOutputTableIndex(source.op),
				                       ProjectionIndex(source.op.expressions.size()));
				source.op.expressions.push_back(std::move(expression));
			}
			bindings.emplace(binding, result);
			return result;
		}
	};

public:
	//! Finds the common subplans without writing to the plan
	void FindCommonSubplans() {
		// Discard the statistics before CTE extraction starts.
		subplan_stats_map_t subplan_stats;
		CollectCommonSubplans(subplan_stats);
		FilterSubplans(subplan_stats);
	}

private:
	idx_t AddChildren(idx_t node) {
		const auto first_child = nodes.AddChildren(node);
		signatures.resize(nodes.Count());
		return first_child;
	}

	void CollectCommonSubplans(subplan_stats_map_t &subplan_stats) {
		// Find first operator with more than 1 child
		auto root = PlanNodes::ROOT;
		while (nodes.Get(root)->children.size() == 1) {
			root = AddChildren(root);
		}

		// Recurse through query plan using stack-based recursion
		arena_vector<StackNode> stack(state.allocator);
		stack.emplace_back(root, AddChildren(root));

		while (!stack.empty()) {
			auto &current = stack.back();
			const auto node = current.node;
			auto &op = *nodes.Get(node);

			// Depth-first
			if (current.child_index < op.children.size()) {
				const auto child = current.first_child + current.child_index++;
				stack.emplace_back(child, AddChildren(child));
				continue;
			}

			subplan_stats.emplace(op, GetSubplanStats(op, [&](const LogicalOperator &child) -> const SubplanStats & {
				                      return subplan_stats.at(child);
			                      }));

			if (node != root) {
				// We have all child information for this operator now, compute signature
				const auto signature = CreatePlanSignature(op, current.first_child);
				signatures[node] = signature;

				// Add to subplans (if we got actually got a signature)
				if (signature) {
					const auto current_op_table_index = op.GetTableIndex();
					auto it = subplans.find(*signature);
					if (it == subplans.end()) {
						// New subplan, map table indices
						arena_vector<idx_t> canonical_table_indices(state.allocator);
						for (auto &table_index : current_op_table_index) {
							const auto next_canonical_table_index = to_canonical_table_index.size();
							canonical_table_indices.push_back(next_canonical_table_index);
							D_ASSERT(to_canonical_table_index.find(table_index) == to_canonical_table_index.end());
							to_canonical_table_index.emplace(table_index, next_canonical_table_index);
						}
						RegisterExpressionBindings(op);

						// Add new subplan
						SubplanInfo subplan_info(state.allocator, node, std::move(canonical_table_indices),
						                         GetCanonicalBindings(op));
						subplans.emplace(*signature, std::move(subplan_info));
					} else {
						auto &info = it->second;
						// Matches existing subplan, map already existing table indices
						D_ASSERT(current_op_table_index.size() == info.canonical_table_indices.size());
						for (idx_t i = 0; i < current_op_table_index.size(); i++) {
							to_canonical_table_index.emplace(current_op_table_index[i],
							                                 info.canonical_table_indices[i]);
						}
						RegisterExpressionBindings(op);

						// Add subplan to existing
						info.subplans.push_back({node, GetCanonicalBindings(op)});
						info.lowest_common_ancestor = LowestCommonAncestor(info.lowest_common_ancestor, node);
					}
				}
			}

			// Done with current
			stack.pop_back();
		}
	}

	void FilterSubplans(const subplan_stats_map_t &subplan_stats) {
		// Filter out redundant or ineligible subplans before returning
		vector<subplan_map_t::key_type> to_remove;
		for (auto &entry : subplans) {
			auto &signature = entry.first.get();
			auto &subplan_info = entry.second;
			if (signature.OperatorCount() == 1) {
				to_remove.push_back(signature); // Just one operator in this subplan
				continue;
			}

			if (subplan_info.subplans.size() == 1) {
				to_remove.push_back(signature); // No other identical subplan
				continue;
			}

			const auto parent_signature = signatures[nodes.Parent(subplan_info.subplans[0].node)];
			if (parent_signature) {
				auto parent_it = subplans.find(*parent_signature);
				if (parent_it != subplans.end()) {
					const auto subplan_count = subplan_info.subplans.size() * signature.OperatorCount();
					const auto parent_subplan_count = parent_it->second.subplans.size();
					const auto parent_count = parent_subplan_count * parent_signature->OperatorCount();
					if (parent_subplan_count != 1 && parent_count >= subplan_count &&
					    ShouldMaterialize(parent_it->second, subplan_stats)) {
						to_remove.push_back(signature); // Parent is better, this one is redundant
						continue;
					}
				}
			}

			// We can bail on a subplan for various reasons (some of which could potentially be fixed)
			bool bail = false;

			for (auto &subplan : subplan_info.subplans) {
				column_binding_set_t subplan_bindings;
				for (auto &cb : subplan.canonical_bindings) {
					if (subplan_bindings.find(cb) != subplan_bindings.end()) {
						bail =
						    true; // Subplan contains duplicate column bindings, i.e., another nested duplicate subplan
						break;
					}
					subplan_bindings.insert(cb);
				}
				if (bail) {
					break;
				}
			}

			if (bail || !SelectPrimarySubplan(subplan_info)) {
				to_remove.push_back(signature);
				continue;
			}
		}

		// Only remove them all at the end so the logic above doesn't get affected
		for (auto &signature : to_remove) {
			subplans.erase(signature);
		}
	}

public:
	void ConvertSubplansToCTEs(Optimizer &optimizer, LogicalOperatorPtr &op) {
		const auto sorted_subplans = GetSortedSubplans();
		CommonSubplanCTEPlacement placement;
		BindingReplacementGraph pending_replacements;
		TableIndex first_cte_index;
		idx_t index = 1;
		for (auto &entry : sorted_subplans) {
			auto &subplan_info = entry.get().second;
			if (!ShouldMaterialize(subplan_info)) {
				continue; // No longer worth materializing due to other materializations
			}
			if (!SelectPrimarySubplan(subplan_info)) {
				continue; // Nested subplans were replaced by CTE refs that no longer expose the required bindings
			}

			if (!nodes.IsWritable()) {
				nodes.MakeWritable(op);
			}
			const auto cte_index = optimizer.binder.GenerateTableIndex();
			const auto cte_name = StringUtil::Format("__common_subplan_%llu", index++);
			if (!first_cte_index.IsValid()) {
				first_cte_index = cte_index;
			}
			const auto &primary_subplan = subplan_info.subplans[0];

			vector<vector<ColumnBinding>> old_bindings(subplan_info.subplans.size());
			vector<vector<LogicalType>> old_types(subplan_info.subplans.size());
			arena_vector<ColumnBinding> required_canonical_bindings(state.allocator);
			column_binding_set_t required_canonical_binding_set;
			for (idx_t subplan_idx = 0; subplan_idx < subplan_info.subplans.size(); subplan_idx++) {
				auto &subplan = subplan_info.subplans[subplan_idx];
				// Earlier extractions can introduce new CTE readers within this subplan.
				nodes.GetMutable(subplan.node).write().ResolveOperatorTypes();
				old_bindings[subplan_idx] = nodes.Get(subplan.node)->GetColumnBindings();
				old_types[subplan_idx] = nodes.Get(subplan.node)->types;
				for (auto &cb : subplan.canonical_bindings) {
					if (required_canonical_binding_set.find(cb) != required_canonical_binding_set.end()) {
						continue;
					}
					required_canonical_binding_set.insert(cb);
					required_canonical_bindings.push_back(cb);
				}
			}

			auto available_bindings = GetAvailableBindings(nodes.GetMutable(primary_subplan.node).write());
			vector<ColumnBinding> materialized_output_bindings;
			materialized_output_bindings.reserve(required_canonical_bindings.size());
			column_binding_map_t<idx_t> cte_binding_index;
			for (idx_t i = 0; i < required_canonical_bindings.size(); i++) {
				auto &cb = required_canonical_bindings[i];
				cte_binding_index.emplace(cb, i);
				materialized_output_bindings.push_back(available_bindings.Expose(cb));
			}
			ClearProjectionMaps(nodes.GetMutable(primary_subplan.node).write());
			nodes.GetMutable(primary_subplan.node).write().ResolveOperatorTypes();

			const auto materialized_bindings = nodes.Get(primary_subplan.node)->GetColumnBindings();
			column_binding_map_t<idx_t> materialized_binding_index;
			for (idx_t i = 0; i < materialized_bindings.size(); i++) {
				materialized_binding_index.emplace(materialized_bindings[i], i);
			}
			vector<LogicalType> types;
			for (auto &binding : materialized_output_bindings) {
				types.push_back(nodes.Get(primary_subplan.node)->types[materialized_binding_index.at(binding)]);
			}

			// Get names
			vector<Identifier> col_names;
			for (idx_t i = 0; i < types.size(); i++) {
				col_names.emplace_back(StringUtil::Format("%s_col_%llu", cte_name, i + 1));
			}
			vector<vector<idx_t>> cte_column_indexes(subplan_info.subplans.size());
			vector<bool> needs_projection(subplan_info.subplans.size(), false);
			for (idx_t subplan_idx = 0; subplan_idx < subplan_info.subplans.size(); subplan_idx++) {
				const auto &subplan = subplan_info.subplans[subplan_idx];
				const auto &canonical_bindings = subplan.canonical_bindings;
				cte_column_indexes[subplan_idx].reserve(canonical_bindings.size());
				needs_projection[subplan_idx] = canonical_bindings.size() != types.size();
				for (idx_t i = 0; i < canonical_bindings.size(); i++) {
					const auto &cb = canonical_bindings[i];
					const auto entry = cte_binding_index.find(cb);
					D_ASSERT(entry != cte_binding_index.end()); // guaranteed by FilterSubplans
					const auto cte_col_idx = entry->second;
					// Types must match: same canonical binding = same base column = same type
					D_ASSERT(old_types[subplan_idx][i] == types[cte_col_idx]);
					cte_column_indexes[subplan_idx].push_back(cte_col_idx);
					needs_projection[subplan_idx] = needs_projection[subplan_idx] || cte_col_idx != i;
				}
			}

			// Create CTE refs and figure out column binding replacements
			vector<LogicalOperatorPtr> cte_refs;
			BindingReplacementGraph replacements;
			for (idx_t subplan_idx = 0; subplan_idx < subplan_info.subplans.size(); subplan_idx++) {
				const auto &subplan = subplan_info.subplans[subplan_idx];
				const auto cte_ref_index = optimizer.binder.GenerateTableIndex();
				cte_refs.emplace_back(make_uniq<LogicalCTERef>(cte_ref_index, cte_index, types, col_names));
				if (nodes.Get(subplan.node)->has_estimated_cardinality) {
					cte_refs.back().write().SetEstimatedCardinality(nodes.Get(subplan.node)->estimated_cardinality);
				}
				auto new_bindings = cte_refs.back()->GetColumnBindings();
				if (needs_projection[subplan_idx]) {
					// Preserve each subplan's original output order when it differs from the
					// materialized CTE.
					vector<ExpressionPtr> select_list;
					for (auto cte_col_idx : cte_column_indexes[subplan_idx]) {
						select_list.emplace_back(make_uniq<BoundColumnRefExpression>(
						    types[cte_col_idx], ColumnBinding(cte_ref_index, ProjectionIndex(cte_col_idx))));
					}

					// Place the projection on top
					auto proj =
					    make_uniq<LogicalProjection>(optimizer.binder.GenerateTableIndex(), std::move(select_list));
					proj->children.emplace_back(std::move(cte_refs.back()));
					cte_refs.back() = std::move(proj);
					new_bindings = cte_refs.back()->GetColumnBindings();
				}
				D_ASSERT(old_bindings[subplan_idx].size() == new_bindings.size());
				D_ASSERT(subplan.canonical_bindings.size() == new_bindings.size());
				for (idx_t i = 0; i < old_bindings[subplan_idx].size(); i++) {
					replacements.Add(old_bindings[subplan_idx][i], new_bindings[i]);
#ifdef D_ASSERT_IS_ENABLED
					const auto inserted = generated_binding_map.emplace(new_bindings[i], subplan.canonical_bindings[i]);
					D_ASSERT(inserted.second);
#else
					generated_binding_map.emplace(new_bindings[i], subplan.canonical_bindings[i]);
#endif
				}
			}

			// Create the materialized CTE and replace the common subplans with references to it
			const auto materialized_column_count = types.size();
			auto materialized_subplan = std::move(nodes.GetMutable(primary_subplan.node));
			vector<ExpressionPtr> materialized_select_list;
			for (idx_t i = 0; i < materialized_output_bindings.size(); i++) {
				materialized_select_list.emplace_back(
				    make_uniq<BoundColumnRefExpression>(types[i], materialized_output_bindings[i]));
			}
			auto materialized_projection = make_uniq<LogicalProjection>(optimizer.binder.GenerateTableIndex(),
			                                                            std::move(materialized_select_list));
			materialized_projection->children.emplace_back(std::move(materialized_subplan));
			// Finish this producer using only earlier extractions. Its own output replacements apply to
			// its readers, never to the retained definition. Later extractions cannot occur inside it.
			if (!pending_replacements.Empty()) {
				CommonSubplanBindingRewriter rewriter(pending_replacements, first_cte_index);
				rewriter.VisitOperator(*materialized_projection);
			}
			for (idx_t subplan_idx = 0; subplan_idx < subplan_info.subplans.size(); subplan_idx++) {
				const auto &subplan = subplan_info.subplans[subplan_idx];
				nodes.GetMutable(subplan.node) = std::move(cte_refs[subplan_idx]);
			}
			placement.Insert(nodes.GetMutable(subplan_info.lowest_common_ancestor), Identifier(cte_name), cte_index,
			                 materialized_column_count, std::move(materialized_projection));
			pending_replacements.Merge(replacements);
		}
		// Selection reads output bindings and canonical expressions, which do not require rewriting
		// the remaining consumer expressions after every extraction.
		if (!pending_replacements.Empty()) {
			CommonSubplanBindingRewriter rewriter(pending_replacements, first_cte_index);
			rewriter.VisitOperator(op.write());
		}
	}

private:
	bool CanExpandExpressionOutputs(const LogicalOperator &op) {
		switch (op.type) {
		case LogicalOperatorType::LOGICAL_PROJECTION:
			break;
		case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY: {
			auto &aggregate = op.Cast<LogicalAggregate>();
			if (!aggregate.groups.empty() || !aggregate.grouping_sets.empty() ||
			    !aggregate.grouping_functions.empty()) {
				return false;
			}
			for (const auto &expression : aggregate.expressions) {
				if (!CanCombineAggregateState(expression->Cast<BoundAggregateExpression>())) {
					return false;
				}
			}
			break;
		}
		default:
			return false;
		}
		for (const auto &expression : op.expressions) {
			if (!CanShareSubplanExpression(*expression)) {
				return false;
			}
		}
		unordered_map<TableIndex, TableIndex> input_tables;
		for (const auto &binding : GetExpandedColumnBindings(*op.children[0])) {
			const auto canonical_table_index = to_canonical_table_index.at(binding.table_index);
			auto entry = input_tables.emplace(canonical_table_index, binding.table_index);
			if (!entry.second && entry.first->second != binding.table_index) {
				// Expression matching must distinguish repeated occurrences of the same input.
				return false;
			}
		}
		return true;
	}

	void RegisterExpressionBindings(const LogicalOperator &op) {
		if (!CanExpandExpressionOutputs(op)) {
			return;
		}
		const auto output_table_index = GetExpressionOutputTableIndex(op);
		auto &expressions = canonical_expressions[to_canonical_table_index.at(output_table_index)];
		unordered_set<idx_t> used_indexes;
		for (idx_t i = 0; i < op.expressions.size(); i++) {
			ExpressionPtr expression = op.expressions[i];
			expression = ExpressionIterator::PreorderReplace<BoundColumnRefExpression>(
			    std::move(expression), [&](const BoundColumnRefExpression &ref) {
				    return ref.WithBinding(GetCanonicalBinding(ref.Binding()));
			    });
			idx_t index = 0;
			for (; index < expressions.size(); index++) {
				if (used_indexes.find(index) == used_indexes.end() &&
				    expression->GetReturnType().EqualsIncludingCollation(expressions[index]->GetReturnType()) &&
				    expression->Equals(*expressions[index])) {
					break;
				}
			}
			if (index == expressions.size()) {
				expressions.push_back(std::move(expression));
			}
			used_indexes.insert(index);
			state.table_index_map.AddColumnMapping(output_table_index, ProjectionIndex(i), ProjectionIndex(index));
		}
	}

	optional_ptr<const PlanSignature> CreatePlanSignature(const LogicalOperator &op, idx_t first_child) {
		vector<reference<const PlanSignature>> child_signatures;
		for (idx_t child_idx = 0; child_idx < op.children.size(); child_idx++) {
			const auto signature = signatures[first_child + child_idx];
			if (!signature) {
				return nullptr; // Failed to create signature from one of the children
			}
			child_signatures.emplace_back(*signature);
		}
		vector<vector<ColumnBinding>> positional_inputs;
		switch (op.type) {
		case LogicalOperatorType::LOGICAL_UNION:
		case LogicalOperatorType::LOGICAL_EXCEPT:
		case LogicalOperatorType::LOGICAL_INTERSECT:
		case LogicalOperatorType::LOGICAL_PIVOT:
		case LogicalOperatorType::LOGICAL_GET:
			// These operators consume child values by position rather than by bound expressions.
			for (auto &child : op.children) {
				auto bindings = child->GetColumnBindings();
				for (auto &binding : bindings) {
					binding = GetCanonicalBinding(binding);
				}
				positional_inputs.push_back(std::move(bindings));
			}
			break;
		default:
			break;
		}
		// Match the row domain separately from the expandable expression outputs.
		const auto content =
		    CanExpandExpressionOutputs(op) ? PlanSignatureContent::WITHOUT_EXPRESSIONS : PlanSignatureContent::FULL;
		return PlanSignature::Create(state, op, std::move(child_signatures), positional_inputs, content);
	}

	arena_vector<ColumnBinding> GetCanonicalBindings(const LogicalOperator &op) {
		// Compute the canonical column bindings coming out of this operator for convenience later
		const auto original_bindings = op.GetColumnBindings();
		return GetCanonicalBindings(original_bindings);
	}

	idx_t LowestCommonAncestor(idx_t a, idx_t b) const {
		// Get parents of a and b until they're at the same depth
		while (nodes.Depth(a) > nodes.Depth(b)) {
			a = nodes.Parent(a);
		}
		while (nodes.Depth(b) > nodes.Depth(a)) {
			b = nodes.Parent(b);
		}

		// Move up one level at a time for both until ancestor is the same
		while (a != b) {
			a = nodes.Parent(a);
			b = nodes.Parent(b);
		}
		return a;
	}

	ColumnBinding GetCanonicalBinding(const ColumnBinding &binding) {
		auto generated_entry = generated_binding_map.find(binding);
		if (generated_entry != generated_binding_map.end()) {
			return generated_entry->second;
		}
		const auto &table_index_map = state.table_index_map.GetMap();
		const auto canonical_table_index = to_canonical_table_index.at(binding.table_index);
		auto &table_map = table_index_map.at(binding.table_index);
		auto column_index = table_map.Empty() ? binding.column_index : table_map.Get(binding.column_index);
		return ColumnBinding(canonical_table_index, column_index);
	}

	arena_vector<ColumnBinding> GetCanonicalBindings(const vector<ColumnBinding> &original_bindings) {
		arena_vector<ColumnBinding> canonical_bindings(state.allocator);
		for (auto &cb : original_bindings) {
			canonical_bindings.push_back(GetCanonicalBinding(cb));
		}
		return canonical_bindings;
	}

	template <class OP>
	SubplanBindings<OP> GetAvailableBindings(OP &op) {
		ExpandedBindingSources<OP> sources;
		const auto expanded_bindings = GetExpandedColumnBindings(op, sources);
		const auto canonical_bindings = GetCanonicalBindings(expanded_bindings);
		SubplanBindings<OP> result;
		for (idx_t i = 0; i < expanded_bindings.size(); i++) {
			result.bindings.emplace(canonical_bindings[i], expanded_bindings[i]);
		}
		for (auto &scan : sources.scans) {
			if (!CanExpandScan(scan)) {
				continue;
			}
			const auto table_index = to_canonical_table_index.at(scan.get().table_index);
			auto entry = result.scans.emplace(table_index, scan.get());
			if (!entry.second) {
				// Multiple occurrences of the same scan do not identify an unambiguous column source.
				entry.first->second = nullptr;
			}
		}
		for (auto &source_op : sources.expression_sources) {
			auto table_index = to_canonical_table_index.find(GetExpressionOutputTableIndex(source_op));
			if (table_index == to_canonical_table_index.end()) {
				continue; // Generated CTE reader projections expose only their existing bindings.
			}
			auto expressions = canonical_expressions.find(table_index->second);
			if (expressions == canonical_expressions.end()) {
				continue;
			}
			auto source = make_uniq<typename SubplanBindings<OP>::ExpressionSource>(
			    source_op, expressions->second, GetAvailableBindings(GetChild(source_op.get(), 0)));
			auto entry = result.expression_sources.emplace(table_index->second, std::move(source));
			if (!entry.second) {
				entry.first->second.reset();
			}
		}
		return result;
	}

	//! Moves a subplan that can expose every binding required by the duplicate occurrences to the front
	bool SelectPrimarySubplan(SubplanInfo &subplan_info) {
		column_binding_set_t required_bindings;
		for (auto &subplan : subplan_info.subplans) {
			required_bindings.insert(subplan.canonical_bindings.begin(), subplan.canonical_bindings.end());
		}

		optional_idx primary_subplan_idx;
		idx_t primary_subplan_binding_count = 0;
		for (idx_t subplan_idx = 0; subplan_idx < subplan_info.subplans.size(); subplan_idx++) {
			auto &subplan = subplan_info.subplans[subplan_idx];
			const auto available_bindings = GetAvailableBindings(*nodes.Get(subplan.node));
			bool contains_required_bindings = true;
			for (auto &cb : required_bindings) {
				if (!available_bindings.Contains(cb)) {
					contains_required_bindings = false;
					break;
				}
			}
			if (!contains_required_bindings) {
				continue;
			}
			if (!primary_subplan_idx.IsValid() || subplan.canonical_bindings.size() > primary_subplan_binding_count) {
				primary_subplan_idx = subplan_idx;
				primary_subplan_binding_count = subplan.canonical_bindings.size();
			}
		}
		if (!primary_subplan_idx.IsValid()) {
			return false;
		}
		std::swap(subplan_info.subplans[0], subplan_info.subplans[primary_subplan_idx.GetIndex()]);
		return true;
	}

	static void ClearProjectionMaps(LogicalOperator &op) {
		switch (op.type) {
		case LogicalOperatorType::LOGICAL_ANY_JOIN:
		case LogicalOperatorType::LOGICAL_ASOF_JOIN:
		case LogicalOperatorType::LOGICAL_COMPARISON_JOIN: {
			auto &join = op.Cast<LogicalJoin>();
			join.left_projection_map.clear();
			join.right_projection_map.clear();
			break;
		}
		case LogicalOperatorType::LOGICAL_FILTER:
			op.Cast<LogicalFilter>().projection_map.clear();
			break;
		case LogicalOperatorType::LOGICAL_ORDER_BY:
			op.Cast<LogicalOrder>().projection_map.clear();
			break;
		default:
			break;
		}
		for (auto &child : op.children) {
			ClearProjectionMaps(child.write());
		}
	}

	bool ShouldMaterialize(const SubplanInfo &subplan_info) const {
		auto &subplan = nodes.Get(subplan_info.subplans[0].node);
		return CTEInlining::EndsInAggregateOrDistinct(*subplan) ||
		       (subplan->has_estimated_cardinality &&
		        IsSelectiveMultiTablePlan(*subplan, subplan->estimated_cardinality));
	}

	bool ShouldMaterialize(const SubplanInfo &subplan_info, const subplan_stats_map_t &subplan_stats) const {
		auto &subplan = *nodes.Get(subplan_info.subplans[0].node);
		const auto &stats = subplan_stats.at(subplan);
		return stats.ends_in_aggregate_or_distinct ||
		       (subplan.has_estimated_cardinality && IsSelectiveMultiTablePlan(stats, subplan.estimated_cardinality));
	}

	static bool CanExpandScan(const LogicalGet &get) {
		return get.children.empty() && !get.has_pushed_projection && !get.extra_info.sample_options &&
		       !get.dynamic_filters;
	}

	template <class GET_CHILD_STATS>
	static SubplanStats GetSubplanStats(const LogicalOperator &op, GET_CHILD_STATS get_child_stats) {
		SubplanStats subplan_stats;
		subplan_stats.ends_in_aggregate_or_distinct = CTEInlining::IsAggregateOrWindow(op);
		if (op.children.empty()) {
			subplan_stats.base_table_count = 1;
			subplan_stats.max_base_table_cardinality = op.has_estimated_cardinality ? op.estimated_cardinality : 0;
		} else {
			for (auto &child : op.children) {
				const auto &child_stats = get_child_stats(*child);
				subplan_stats.base_table_count += child_stats.base_table_count;
				subplan_stats.max_base_table_cardinality =
				    MaxValue(subplan_stats.max_base_table_cardinality, child_stats.max_base_table_cardinality);
				if (op.children.size() == 1) {
					subplan_stats.ends_in_aggregate_or_distinct |= child_stats.ends_in_aggregate_or_distinct;
				}
			}
		}
		return subplan_stats;
	}

	static SubplanStats GetSubplanStats(const LogicalOperator &op) {
		return GetSubplanStats(op, [](const LogicalOperator &child) { return GetSubplanStats(child); });
	}

	static bool IsSelectiveMultiTablePlan(const SubplanStats &subplan_stats, idx_t cardinality) {
		static constexpr idx_t CARDINALITY_THRESHOLD = 2048;
		static constexpr idx_t CARDINALITY_RATIO = 2;

		// Must select more than 1 base table
		if (subplan_stats.base_table_count < 2) {
			return false;
		}

		// If it has this cardinality or less, just materialize
		if (cardinality <= CARDINALITY_THRESHOLD) {
			return true;
		}

		// Otherwise, materialize if it is selective enough
		return cardinality < subplan_stats.max_base_table_cardinality / CARDINALITY_RATIO;
	}

public:
	static bool IsSelectiveMultiTablePlan(const LogicalOperator &op, idx_t cardinality) {
		return IsSelectiveMultiTablePlan(GetSubplanStats(op), cardinality);
	}

private:
	vector<reference<subplan_map_t::value_type>> GetSortedSubplans() {
		// Grab entries from map, and sort by smallest plans first
		vector<reference<subplan_map_t::value_type>> subplan_infos;
		for (auto &entry : subplans) {
			subplan_infos.push_back(entry);
		}
		std::sort(subplan_infos.begin(), subplan_infos.end(),
		          [](reference<subplan_map_t::value_type> lhs, reference<subplan_map_t::value_type> rhs) {
			          return lhs.get().first.get().OperatorCount() < rhs.get().first.get().OperatorCount();
		          });
		return subplan_infos;
	}

private:
	//! State for creating PlanSignature with reusable data structures
	PlanSignatureCreateState state;
	//! The operators of the plan
	PlanNodes nodes;
	//! The signature of each operator, if it has one
	vector<optional_ptr<const PlanSignature>> signatures;
	//! Mapping from subplan signature to subplan information
	subplan_map_t subplans;
	//! Mapping from original table index to canonical table index
	unordered_map<TableIndex, TableIndex> to_canonical_table_index;
	//! Mapping from generated CTE bindings to canonical bindings
	column_binding_map_t<ColumnBinding> generated_binding_map;
	//! Output expressions in canonical input bindings, indexed by canonical output column.
	unordered_map<TableIndex, vector<ExpressionPtr>> canonical_expressions;
};

//===--------------------------------------------------------------------===//
// Filtered join inputs
//===--------------------------------------------------------------------===//
class CommonJoinFilters {
	struct Candidate {
		explicit Candidate(idx_t op) : op(op) {
		}

		//! The numbers of the operators in PlanNodes
		idx_t op;
		vector<idx_t> scans;
	};

	struct CandidateGroup {
		explicit CandidateGroup(Candidate &candidate) {
			candidates.emplace_back(candidate);
		}

		bool TryAdd(const PlanNodes &nodes, Candidate &candidate) {
			auto &primary = candidates[0].get();
			if (candidate.scans.size() != primary.scans.size()) {
				return false;
			}
			auto varying_scan = differing_scan;
			for (idx_t i = 0; i < primary.scans.size(); i++) {
				auto &left = nodes.Get(primary.scans[i])->Cast<LogicalGet>();
				auto &right = nodes.Get(candidate.scans[i])->Cast<LogicalGet>();
				if (left.GetColumnIds() != right.GetColumnIds()) {
					return false;
				}
				if (left.table_filters.Equals(right.table_filters)) {
					continue;
				}
				// One varying input avoids cross-combinations between independent filter disjunctions.
				if (varying_scan.IsValid() && varying_scan.GetIndex() != i) {
					return false;
				}
				varying_scan = i;
			}
			differing_scan = varying_scan;
			candidates.emplace_back(candidate);
			return true;
		}

		vector<reference<Candidate>> candidates;
		optional_idx differing_scan;
	};

public:
	CommonJoinFilters(ClientContext &context, const LogicalOperatorPtr &plan) : state(context), nodes(plan) {
	}

	void Normalize(LogicalOperatorPtr &plan) {
		FindCandidates(PlanNodes::ROOT);
		for (auto &entry : candidates) {
			vector<CandidateGroup> groups;
			for (auto &candidate : entry.second) {
				bool added = false;
				for (auto &group : groups) {
					if (group.TryAdd(nodes, candidate)) {
						added = true;
						break;
					}
				}
				if (!added) {
					groups.emplace_back(candidate);
				}
			}
			for (auto &group : groups) {
				NormalizeGroup(plan, group);
			}
		}
	}

private:
	static bool IsInnerJoin(const LogicalOperator &op) {
		return op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN &&
		       op.Cast<LogicalComparisonJoin>().join_type == JoinType::INNER;
	}

	optional_ptr<const PlanSignature> Signature(idx_t node, Candidate &candidate, bool movable) {
		auto &op = nodes.Get(node);
		const bool traverse = movable && (IsInnerJoin(*op) || op->type == LogicalOperatorType::LOGICAL_FILTER);
		if (traverse) {
			bool safe = true;
			LogicalOperatorVisitor::EnumerateExpressions(
			    *op, [&](const ExpressionPtr *expr) { safe &= CanShareSubplanExpression(**expr); });
			if (!safe) {
				return nullptr;
			}
		}
		vector<reference<const PlanSignature>> children;
		const auto first_child = nodes.AddChildren(node);
		for (idx_t child_idx = 0; child_idx < op->children.size(); child_idx++) {
			auto signature = Signature(first_child + child_idx, candidate, traverse);
			if (!signature) {
				return nullptr;
			}
			children.emplace_back(*signature);
		}
		auto create = [&](PlanSignatureContent content) {
			return PlanSignature::Create(state, *op, std::move(children), {}, content);
		};
		if (!movable || op->type != LogicalOperatorType::LOGICAL_GET) {
			return create(PlanSignatureContent::FULL);
		}
		auto &get = op->Cast<LogicalGet>();
		if (!get.children.empty() || get.dynamic_filters || get.extra_info.sample_options ||
		    get.has_pushed_projection) {
			return create(PlanSignatureContent::FULL);
		}
		bool shareable = true;
		get.table_filters.VisitFilters([&](const TableFilter &entry, array_ptr<const ProjectionIndex>) {
			const auto &filter = ExpressionFilter::GetExpressionFilter(entry, "CommonJoinFilters");
			shareable &= CanShareSubplanExpression(*filter.expr) && !ExpressionFilter::IsOptionalFilter(filter);
		});
		if (!shareable) {
			return create(PlanSignatureContent::FULL);
		}
		// The scans of a group only differ in their filters
		auto signature = create(PlanSignatureContent::WITHOUT_TABLE_FILTERS);
		candidate.scans.emplace_back(node);
		return signature;
	}

	void FindCandidates(idx_t node) {
		auto &op = nodes.Get(node);
		if (IsInnerJoin(*op)) {
			Candidate candidate(node);
			auto signature = Signature(node, candidate, true);
			if (signature) {
				candidates[*signature].push_back(std::move(candidate));
			}
			return;
		}
		const auto first_child = nodes.AddChildren(node);
		for (idx_t child_idx = 0; child_idx < op->children.size(); child_idx++) {
			FindCandidates(first_child + child_idx);
		}
	}

	static ExpressionPtr ScanPredicate(const LogicalGet &get) {
		vector<ExpressionPtr> expressions;
		get.table_filters.VisitFilters([&](const TableFilter &entry, array_ptr<const ProjectionIndex> columns) {
			const auto &filter = ExpressionFilter::GetExpressionFilter(entry, "CommonJoinFilters");
			expressions.push_back(filter.ToExpression(get, columns));
		});
		if (expressions.empty()) {
			return make_uniq<BoundConstantExpression>(Value::BOOLEAN(true));
		}
		return BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_AND, std::move(expressions));
	}

	static void ExposeFilterColumns(LogicalOperator &op) {
		if (IsInnerJoin(op)) {
			auto &join = op.Cast<LogicalComparisonJoin>();
			join.left_projection_map.clear();
			join.right_projection_map.clear();
		} else if (op.type == LogicalOperatorType::LOGICAL_FILTER) {
			op.Cast<LogicalFilter>().projection_map.clear();
		} else {
			return;
		}
		for (auto &child : op.children) {
			ExposeFilterColumns(child.write());
		}
	}

	void NormalizeGroup(LogicalOperatorPtr &plan, CandidateGroup &candidate_group) {
		auto &group = candidate_group.candidates;
		auto differing_scan = candidate_group.differing_scan;
		if (group.size() < 2 || !differing_scan.IsValid()) {
			return;
		}
		auto &primary = group[0].get();
		idx_t cardinality = 0;
		for (Candidate &candidate : group) {
			auto &op = *nodes.Get(candidate.op);
			if (!op.has_estimated_cardinality ||
			    op.estimated_cardinality > NumericLimits<idx_t>::Maximum() - cardinality) {
				return;
			}
			cardinality += op.estimated_cardinality;
		}
		if (!CommonSubplanFinder::IsSelectiveMultiTablePlan(*nodes.Get(primary.op), cardinality)) {
			return;
		}

		vector<ExpressionPtr> predicates;
		vector<TableIndex> table_indexes;
		for (Candidate &candidate : group) {
			auto &get = nodes.Get(candidate.scans[differing_scan.GetIndex()])->Cast<LogicalGet>();
			predicates.push_back(ScanPredicate(get));
			table_indexes.push_back(get.table_index);
		}
		if (!nodes.IsWritable()) {
			nodes.MakeWritable(plan);
		}
		for (idx_t i = 0; i < group.size(); i++) {
			auto &candidate = group[i].get();
			auto &op = nodes.GetMutable(candidate.op);
			const auto old_cardinality = op->estimated_cardinality;
			const auto old_bindings = op->GetColumnBindings();
			auto &scan = nodes.GetMutable(candidate.scans[differing_scan.GetIndex()]);
			auto &get = scan.write().Cast<LogicalGet>();
			vector<ExpressionPtr> disjuncts;
			for (idx_t j = 0; j < predicates.size(); j++) {
				ExpressionPtr predicate = predicates[j];
				ColumnBindingReplacer replacer;
				for (auto index : ProjectionIndex::GetIndexes(get.GetColumnIds().size())) {
					replacer.replacement_bindings.emplace_back(ColumnBinding(table_indexes[j], index),
					                                           ColumnBinding(get.table_index, index));
				}
				replacer.VisitExpression(&predicate);
				disjuncts.push_back(std::move(predicate));
			}
			get.table_filters.ClearFilters();
			get.projection_ids.clear();
			auto guard = make_uniq<LogicalFilter>(
			    BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_OR, std::move(disjuncts)));
			guard->children.push_back(std::move(scan));
			scan = std::move(guard);
			ExposeFilterColumns(op.write());
			op.write().SetEstimatedCardinality(cardinality);
			auto new_bindings = op->GetColumnBindings();
			auto residual = make_uniq<LogicalFilter>(predicates[i]);
			for (auto &binding : old_bindings) {
				auto entry = std::find(new_bindings.begin(), new_bindings.end(), binding);
				D_ASSERT(entry != new_bindings.end());
				residual->projection_map.emplace_back(NumericCast<idx_t>(entry - new_bindings.begin()));
			}
			residual->SetEstimatedCardinality(old_cardinality);
			residual->children.push_back(std::move(op));
			op = std::move(residual);
		}
	}

private:
	PlanSignatureCreateState state;
	//! The operators of the plan
	PlanNodes nodes;
	unordered_map<reference<const PlanSignature>, vector<Candidate>, PlanSignatureHash, PlanSignatureEquality>
	    candidates;
};

//===--------------------------------------------------------------------===//
// CommonSubplanOptimizer
//===--------------------------------------------------------------------===//
CommonSubplanOptimizer::CommonSubplanOptimizer(Optimizer &optimizer_p) : optimizer(optimizer_p) {
}

LogicalOperatorPtr CommonSubplanOptimizer::Optimize(LogicalOperatorPtr op) {
	CommonJoinFilters join_filters(optimizer.context, op);
	join_filters.Normalize(op);
	// Bottom-up identification of identical subplans
	CommonSubplanFinder finder(optimizer.context, op);
	finder.FindCommonSubplans();
	finder.ConvertSubplansToCTEs(optimizer, op);
	return op;
}

} // namespace duckdb

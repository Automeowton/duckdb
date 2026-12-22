#include "duckdb/planner/logical_operator_deep_copy.hpp"

#include "duckdb/planner/expression/list.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/list.hpp"

namespace duckdb {

LogicalOperatorDeepCopy::LogicalOperatorDeepCopy(Binder &binder, optional_ptr<bound_parameter_map_t> parameter_data)
    : binder(binder), parameter_data(parameter_data) {
}

LogicalOperatorPtr LogicalOperatorDeepCopy::DeepCopy(const LogicalOperatorPtr &op) {
	auto copy = op;
	CopyOperator(copy, false);
	TableBindingReplacer replacer(table_idx_replacements, parameter_data);
	replacer.VisitOperator(copy.write());
	return copy;
}

//! Scans are bound again, as two scans cannot share bind data or a collection that only one of them can own.
//! The operators that modify a table do not support a copy of one operator.
static bool RequiresSerializedCopy(const LogicalOperator &op) {
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_GET:
	case LogicalOperatorType::LOGICAL_CHUNK_GET:
	case LogicalOperatorType::LOGICAL_INSERT:
	case LogicalOperatorType::LOGICAL_DELETE:
	case LogicalOperatorType::LOGICAL_UPDATE:
	case LogicalOperatorType::LOGICAL_MERGE_INTO:
		return true;
	default:
		return false;
	}
}

//! Drops what ties an operator to the rest of the plan it was copied from
static void ResetPlanState(LogicalOperator &op) {
	// the callers change what the copy scans
	op.has_estimated_cardinality = false;
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_TOP_N:
		op.Cast<LogicalTopN>().dynamic_filter.reset();
		break;
	case LogicalOperatorType::LOGICAL_TOP_KEY_FILTER:
		op.Cast<LogicalTopKeyFilter>().dynamic_filter.reset();
		break;
	case LogicalOperatorType::LOGICAL_COMPARISON_JOIN:
	case LogicalOperatorType::LOGICAL_DELIM_JOIN:
	case LogicalOperatorType::LOGICAL_ASOF_JOIN:
		op.Cast<LogicalComparisonJoin>().filter_pushdown.reset();
		break;
	case LogicalOperatorType::LOGICAL_MATERIALIZED_CTE:
		op.Cast<LogicalMaterializedCTE>().filter_dependency.reset();
		break;
	default:
		break;
	}
}

void LogicalOperatorDeepCopy::CopyOperator(LogicalOperatorPtr &op, bool is_copy) {
	if (!is_copy && RequiresSerializedCopy(*op)) {
		// this copies everything below the operator as well
		op = op->DeepCopy(binder.context);
		is_copy = true;
	}
	// an operator that is shared with the original plan is copied here, its children and expressions stay shared
	auto &copy = op.write();
	for (auto &child : copy.children) {
		CopyOperator(child, is_copy);
	}
	ResetPlanState(copy);
	ReplaceTableIndexes(copy);
}

// The following templates of TableIndexAccessor with ReplaceTableIndex and ReplaceTableIndexMulti
// reduces the amount of code significantly.
template <typename T>
struct TableIndexAccessor {
	static TableIndex &Get(T &plan) {
		return plan.table_index; // default
	}
};

template <>
struct TableIndexAccessor<LogicalAggregate> {
	static vector<reference<TableIndex>> Get(LogicalAggregate &plan) {
		return {std::ref(plan.group_index), std::ref(plan.aggregate_index), std::ref(plan.groupings_index)};
	}
};

template <>
struct TableIndexAccessor<LogicalWindow> {
	static TableIndex &Get(LogicalWindow &plan) {
		return plan.window_index;
	}
};

template <>
struct TableIndexAccessor<LogicalUnnest> {
	static TableIndex &Get(LogicalUnnest &plan) {
		return plan.unnest_index;
	}
};

template <>
struct TableIndexAccessor<LogicalPivot> {
	static TableIndex &Get(LogicalPivot &plan) {
		return plan.pivot_index;
	}
};

template <>
struct TableIndexAccessor<LogicalJoin> {
	static TableIndex &Get(LogicalJoin &plan) {
		return plan.mark_index;
	}
};

// Single-field version
template <typename T>
void LogicalOperatorDeepCopy::ReplaceTableIndex(LogicalOperator &op) {
	auto &plan = op.Cast<T>();
	auto &field = TableIndexAccessor<T>::Get(plan);
	auto new_idx = binder.GenerateTableIndex();
	table_idx_replacements[field] = new_idx;
	field = new_idx;
}

// Multi-field version
template <typename T>
void LogicalOperatorDeepCopy::ReplaceTableIndexMulti(LogicalOperator &op) {
	auto &plan = op.Cast<T>();
	for (auto &field_ref : TableIndexAccessor<T>::Get(plan)) {
		auto &field = field_ref.get();
		if (!field.IsValid()) {
			continue;
		}
		auto new_idx = binder.GenerateTableIndex();
		table_idx_replacements[field] = new_idx;
		field = new_idx;
	}
}

void LogicalOperatorDeepCopy::ReplaceTableIndexes(LogicalOperator &op) {
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_PROJECTION:
		ReplaceTableIndex<LogicalProjection>(op);
		break;

	case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY:
		ReplaceTableIndexMulti<LogicalAggregate>(op);
		break;

	case LogicalOperatorType::LOGICAL_WINDOW:
		ReplaceTableIndex<LogicalWindow>(op);
		break;
	case LogicalOperatorType::LOGICAL_UNNEST: {
		ReplaceTableIndex<LogicalUnnest>(op);
		break;
	}
	case LogicalOperatorType::LOGICAL_PIVOT: {
		ReplaceTableIndex<LogicalPivot>(op);
		break;
	}

	// -----------------------------
	// Data sources
	// -----------------------------
	case LogicalOperatorType::LOGICAL_GET: {
		ReplaceTableIndex<LogicalGet>(op);
		break;
	}
	case LogicalOperatorType::LOGICAL_CHUNK_GET: {
		ReplaceTableIndex<LogicalColumnDataGet>(op);
		break;
	}
	case LogicalOperatorType::LOGICAL_DELIM_GET: {
		ReplaceTableIndex<LogicalDelimGet>(op);
		break;
	}
	case LogicalOperatorType::LOGICAL_EXPRESSION_GET: {
		ReplaceTableIndex<LogicalExpressionGet>(op);
		break;
	}
	case LogicalOperatorType::LOGICAL_DUMMY_SCAN: {
		ReplaceTableIndex<LogicalDummyScan>(op);
		break;
	}
	case LogicalOperatorType::LOGICAL_EMPTY_RESULT: {
		auto &empty_result = op.Cast<LogicalEmptyResult>();
		for (auto &binding : empty_result.bindings) {
			if (table_idx_replacements.find(binding.table_index) == table_idx_replacements.end()) {
				table_idx_replacements[binding.table_index] = binder.GenerateTableIndex();
			}
		}
		break;
	}
	case LogicalOperatorType::LOGICAL_CTE_REF: {
		ReplaceTableIndex<LogicalCTERef>(op);
		break;
	}
	// -----------------------------
	// Joins
	// -----------------------------
	case LogicalOperatorType::LOGICAL_DELIM_JOIN:
	case LogicalOperatorType::LOGICAL_COMPARISON_JOIN:
	case LogicalOperatorType::LOGICAL_ANY_JOIN:
	case LogicalOperatorType::LOGICAL_ASOF_JOIN:
	case LogicalOperatorType::LOGICAL_DEPENDENT_JOIN:
	case LogicalOperatorType::LOGICAL_JOIN: {
		auto &join = op.Cast<LogicalJoin>();
		// Only replace the mark index for JOINs that have a valid mark index in the first place
		if (join.join_type == JoinType::MARK) {
			ReplaceTableIndex<LogicalJoin>(op);
		}
		break;
	}
	// -----------------------------
	// SetOps
	// -----------------------------
	case LogicalOperatorType::LOGICAL_UNION:
	case LogicalOperatorType::LOGICAL_EXCEPT:
	case LogicalOperatorType::LOGICAL_INTERSECT: {
		ReplaceTableIndex<LogicalSetOperation>(op);
		break;
	}
	case LogicalOperatorType::LOGICAL_RECURSIVE_CTE:
	case LogicalOperatorType::LOGICAL_MATERIALIZED_CTE: {
		ReplaceTableIndex<LogicalCTE>(op);
		break;
	}

	case LogicalOperatorType::LOGICAL_INSERT: {
		ReplaceTableIndex<LogicalInsert>(op);
		break;
	}
	case LogicalOperatorType::LOGICAL_DELETE: {
		ReplaceTableIndex<LogicalDelete>(op);
		break;
	}
	case LogicalOperatorType::LOGICAL_UPDATE: {
		ReplaceTableIndex<LogicalUpdate>(op);
		break;
	}
	case LogicalOperatorType::LOGICAL_MERGE_INTO: {
		ReplaceTableIndex<LogicalMergeInto>(op);
		break;
	}

	default:
		break;
	}
}

TableBindingReplacer::TableBindingReplacer(unordered_map<TableIndex, TableIndex> &table_idx_replacements,
                                           optional_ptr<bound_parameter_map_t> parameter_data)
    : table_idx_replacements(table_idx_replacements), parameter_data(parameter_data) {
}

void TableBindingReplacer::VisitOperator(LogicalOperator &op) {
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_DEPENDENT_JOIN: {
		// The visitor does not catch the correlated_column vector of DEPENDENT_JOINs,
		// therefore we need to special case it.
		auto &join = op.Cast<LogicalDependentJoin>();
		for (auto &col : join.correlated_columns) {
			auto entry = table_idx_replacements.find(col.binding.table_index);
			if (entry != table_idx_replacements.end()) {
				col.binding.table_index = entry->second;
			}
		}
		break;
	}
	case LogicalOperatorType::LOGICAL_RECURSIVE_CTE:
	case LogicalOperatorType::LOGICAL_MATERIALIZED_CTE: {
		// The visitor does not catch the correlated_column vector,
		// therefore we need to special case it.
		auto &cte = op.Cast<LogicalCTE>();
		for (auto &col : cte.correlated_columns) {
			auto entry = table_idx_replacements.find(col.binding.table_index);
			if (entry != table_idx_replacements.end()) {
				col.binding.table_index = entry->second;
			}
		}
		break;
	}
	case LogicalOperatorType::LOGICAL_CTE_REF: {
		// Similarly, the visitor is unable to replace the cte reference's cte_index,
		// which may have changed. We have to check that and adapt accordingly.
		auto &cteref = op.Cast<LogicalCTERef>();
		auto entry = table_idx_replacements.find(cteref.cte_index);
		if (entry != table_idx_replacements.end()) {
			cteref.cte_index = entry->second;
		}
		break;
	}
	case LogicalOperatorType::LOGICAL_SECURE_VIEW: {
		auto &view = op.Cast<LogicalSecureView>();
		for (auto &binding : view.output_bindings) {
			auto entry = table_idx_replacements.find(binding.table_index);
			if (entry != table_idx_replacements.end()) {
				binding.table_index = entry->second;
			}
		}
		break;
	}
	case LogicalOperatorType::LOGICAL_EMPTY_RESULT: {
		auto &empty_result = op.Cast<LogicalEmptyResult>();
		for (auto &binding : empty_result.bindings) {
			auto entry = table_idx_replacements.find(binding.table_index);
			if (entry != table_idx_replacements.end()) {
				binding.table_index = entry->second;
			}
		}
		break;
	}
	default:
		break;
	}

	// Because we are changing table bindings, VisitOperatorChildren will clear projection maps
	// Therefore, the recursion is implemented here to avoid that
	for (auto &child : op.children) {
		VisitOperator(child.write());
	}
	VisitOperatorExpressions(op);
}

void TableBindingReplacer::VisitExpression(ExpressionPtr *expression) {
	auto &expr = *expression;
	if (expr->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
		auto &bound_column_ref = expr->Cast<BoundColumnRefExpression>();
		auto entry = table_idx_replacements.find(bound_column_ref.Binding().table_index);
		if (entry != table_idx_replacements.end()) {
			expr = bound_column_ref.WithBinding(ColumnBinding(entry->second, bound_column_ref.Binding().column_index));
		}
	} else if (expr->GetExpressionClass() == ExpressionClass::BOUND_PARAMETER && parameter_data) {
		// a parameter that was copied by serializing it does not point to the parameter data of the statement
		auto &bound_parameter = expr->Cast<BoundParameterExpression>();
		auto entry = parameter_data->find(bound_parameter.Identifier());
		if (entry != parameter_data->end() && bound_parameter.ParameterData() != entry->second) {
			expr.write().Cast<BoundParameterExpression>().ParameterDataMutable() = entry->second;
		}
	}

	VisitExpressionChildren(expression);
}

} // namespace duckdb

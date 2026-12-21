//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/filter_pushdown.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/unordered_set.hpp"
#include "duckdb/common/optional_ptr.hpp"
#include "duckdb/optimizer/filter_combiner.hpp"
#include "duckdb/optimizer/rule.hpp"
#include "duckdb/planner/logical_operator_ptr.hpp"

namespace duckdb {

class LogicalComparisonJoin;
class LogicalGet;
class LogicalWindow;
class Optimizer;

class FilterPushdown {
public:
	enum class ProjectionMode : uint8_t { ALLOW_COMPUTED_EXPRESSIONS, PRESERVE_COMPUTED_EXPRESSIONS };

	explicit FilterPushdown(Optimizer &optimizer,
	                        ProjectionMode projection_mode = ProjectionMode::ALLOW_COMPUTED_EXPRESSIONS);

	//! The single later pushdown opportunity, after consumer filters and bindings have settled.
	static LogicalOperatorPtr RewriteAndRestrictCTEs(Optimizer &optimizer, LogicalOperatorPtr op);

	//! Perform ordinary filter pushdown
	LogicalOperatorPtr Rewrite(LogicalOperatorPtr op);
	//! Return a reference to the client context (from the optimizer)
	ClientContext &GetContext();

	//! Whether a filter carrying a barrier may be pushed through this operator - i.e. whether the operator is
	//! guaranteed not to remove any rows. A barred expression must never be evaluated on rows that an operator below
	//! it filters out.
	static bool BarrierCanPassThrough(LogicalOperatorType type);
	//! Whether the filter compares something that every window expression partitions by with constants, so that it
	//! keeps or removes whole partitions
	static bool ComparesWindowPartitions(const LogicalWindow &window, const Expression &filter);
	//! Whether every window expression is a ranking function without arguments, e.g. row_number(), which neither fails
	//! nor has side effects, so a filter may change the partitions it runs for
	static bool OnlyRanksWithoutArguments(const LogicalWindow &window);
	//! Whether this conjunct requires the MARK join's bare marker to be TRUE
	static bool IsMarkFilter(const LogicalComparisonJoin &join, const Expression &filter);

	//! Whether replacing the columns of these inputs with NULL makes the predicate reject the row.
	static bool FilterRemovesNull(Optimizer &optimizer, const Expression &expr,
	                              const unordered_set<TableIndex> &bindings);

	struct Filter {
		unordered_set<TableIndex> bindings;
		ExpressionPtr filter;
		//! Whether the filter contains a barrier - see ExpressionBarrier
		bool has_barrier = false;

		Filter() {
		}
		explicit Filter(ExpressionPtr filter) : filter(std::move(filter)) {
		}

		void ExtractBindings();
		//! Recompute has_barrier after the filter expression has been created or rewritten
		void ExtractBarrier();
	};

private:
	struct CTEFilterState;
	class CTEFilterRewriter;
	FilterPushdown(const FilterPushdown &parent, ProjectionMode projection_mode);
	FilterPushdown CreateChildPushdown() const;
	FilterPushdown CreateChildPushdown(ProjectionMode projection_mode) const;

	Optimizer &optimizer;
	FilterCombiner combiner;
	ProjectionMode projection_mode;
	//! Owned by the named later entrypoint; child workers inherit it automatically.
	optional_ptr<CTEFilterState> cte_state;

	vector<unique_ptr<Filter>> filters;
	//! A child worker may retain proof that its complete input is nonvolatile. Other workers start uncertified.
	bool input_is_nonvolatile = false;
	//! Infer left key constraints for a required match, reusing only this worker's nonvolatile-input proof.
	vector<ExpressionPtr> GenerateJoinFilters(LogicalComparisonJoin &join);
	//! Push down a LogicalAggregate op
	LogicalOperatorPtr PushdownAggregate(LogicalOperatorPtr op);
	//! Push down a LogicalFilter op
	LogicalOperatorPtr PushdownFilter(LogicalOperatorPtr op);
	//! Rewrite materialized CTE consumers before propagating their restrictions into the producer.
	LogicalOperatorPtr PushdownMaterializedCTE(LogicalOperatorPtr op);
	//! Restrict the seed of a recursive UNION ALL on a column preserved by each step.
	LogicalOperatorPtr PushdownRecursiveCTE(LogicalOperatorPtr op);
	//! Push down a LogicalCrossProduct op
	LogicalOperatorPtr PushdownCrossProduct(LogicalOperatorPtr op);
	//! Push down a join operator
	LogicalOperatorPtr PushdownJoin(LogicalOperatorPtr op);
	//! Push down a LogicalProjection op
	LogicalOperatorPtr PushdownProjection(LogicalOperatorPtr op);
	//! Split a projection so filters can reuse computed outputs without forcing all expressions to be evaluated early
	LogicalOperatorPtr SplitProjection(LogicalOperatorPtr op, vector<ExpressionPtr> split_expressions);
	//! Push down a LogicalProjection op
	LogicalOperatorPtr PushdownUnnest(LogicalOperatorPtr op);
	//! Push down a LogicalSetOperation op
	LogicalOperatorPtr PushdownSetOperation(LogicalOperatorPtr op);
	//! Push down a LogicalGet op
	LogicalOperatorPtr PushdownGet(LogicalOperatorPtr op);
	//! Push the barrier filters into a LogicalGet, if all the other filters were pushed into the scan as well
	void PushdownBarrierFilters(LogicalGet &get, vector<unique_ptr<Filter>> &barrier_filters);
	//! Push down a LogicalLimit op
	LogicalOperatorPtr PushdownLimit(LogicalOperatorPtr op);
	//! Push down a LogicalWindow op
	LogicalOperatorPtr PushdownWindow(LogicalOperatorPtr op);
	//! Push down a LogicalSecureView op
	LogicalOperatorPtr PushdownSecureView(LogicalOperatorPtr op);
	//! Remove the filters carrying a barrier from the current filter set and return them
	vector<ExpressionPtr> ExtractBarrierFilters();
	// Pushdown an inner join
	LogicalOperatorPtr PushdownInnerJoin(LogicalOperatorPtr op, unordered_set<TableIndex> &left_bindings,
	                                     unordered_set<TableIndex> &right_bindings);
	// Pushdown a left join
	LogicalOperatorPtr PushdownLeftJoin(LogicalOperatorPtr op, unordered_set<TableIndex> &left_bindings,
	                                    unordered_set<TableIndex> &right_bindings);

	// Pushdown an outer join
	LogicalOperatorPtr PushdownOuterJoin(LogicalOperatorPtr op, unordered_set<TableIndex> &left_bindings,
	                                     unordered_set<TableIndex> &right_bindings);
	//! Push left filters through SEMI/ANTI joins, or a MARK join whose marker must be TRUE
	LogicalOperatorPtr PushdownFilterJoin(LogicalOperatorPtr op);
	// Pushdown a mark join
	LogicalOperatorPtr PushdownMarkJoin(LogicalOperatorPtr op, unordered_set<TableIndex> &left_bindings,
	                                    unordered_set<TableIndex> &right_bindings);
	// Pushdown a single join
	LogicalOperatorPtr PushdownSingleJoin(LogicalOperatorPtr op, unordered_set<TableIndex> &left_bindings,
	                                      unordered_set<TableIndex> &right_bindings);

	// AddLogicalFilter used to add an extra LogicalFilter at this level,
	// because in some cases, some expressions can not be pushed down.
	LogicalOperatorPtr AddLogicalFilter(LogicalOperatorPtr op, vector<ExpressionPtr> expressions);
	//! Push any remaining filters into a LogicalFilter at this level
	LogicalOperatorPtr PushFinalFilters(LogicalOperatorPtr op);
	// Finish pushing down at this operator, creating a LogicalFilter to store any of the stored filters and recursively
	// pushing down into its children (if any)
	LogicalOperatorPtr FinishPushdown(LogicalOperatorPtr op);
	//! Rewrite a child of op with this pushdown, keeping op's projection map of that child on its new layout
	void RewriteChild(LogicalOperator &op, idx_t child_idx);
	//! Adds a filter to the set of filters. Returns FilterResult::UNSATISFIABLE if the subtree should be stripped, or
	//! FilterResult::SUCCESS otherwise

	LogicalOperatorPtr PushFiltersIntoDelimJoin(LogicalOperatorPtr op);
	FilterResult AddFilter(ExpressionPtr expr);
	//! Extract filter bindings to compare them with expressions in an operator and determine if the filter
	//! can be pushed down
	void ExtractFilterBindings(const Expression &expr, vector<ColumnBinding> &bindings);
	//! Generate filters from the current set of filters stored in the FilterCombiner
	void GenerateFilters();
	//! if there are filters in this FilterPushdown node, push them into the combiner. Returns
	//! FilterResult::UNSATISFIABLE if the subtree should be stripped, or FilterResult::SUCCESS otherwise
	FilterResult PushFilters();
};

} // namespace duckdb

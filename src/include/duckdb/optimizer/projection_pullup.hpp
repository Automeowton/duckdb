#pragma once

#include "duckdb/planner/logical_operator.hpp"
#include "duckdb/optimizer/column_binding_replacer.hpp"
#include "duckdb/planner/column_binding_map.hpp"

namespace duckdb {

class Optimizer;
class LogicalOperator;

class ProjectionPullup : public LogicalOperatorVisitor {
public:
	//! Run a complete pass, applying all pending binding replacements before returning.
	static void Optimize(Optimizer &optimizer, LogicalOperatorPtr &op);

private:
	struct ParentOperator {
		explicit ParentOperator(LogicalOperator &op_p, optional_ptr<vector<ProjectionIndex>> projection_map_p = nullptr)
		    : op(op_p), projection_map(projection_map_p) {
		}

		reference<LogicalOperator> op;
		optional_ptr<vector<ProjectionIndex>> projection_map;
	};

	ProjectionPullup(Optimizer &optimizer_p, LogicalOperatorPtr &root_p, BindingReplacementGraph &replacements_p)
	    : optimizer(optimizer_p), root(root_p), replacements(replacements_p) {
	}

	Optimizer &optimizer;
	LogicalOperatorPtr &root;
	//! Borrowed from OptimizeSubtree and shared by nested pullup scopes within the same binding boundary.
	BindingReplacementGraph &replacements;
	vector<ParentOperator> parents;
	static void OptimizeSubtree(Optimizer &optimizer, LogicalOperatorPtr &root, LogicalOperatorPtr &op);
	void VisitOperator(LogicalOperatorPtr &op) override;
	void FlushReplacements();
	void ClearParentProjectionMaps();
	optional_ptr<LogicalOperator> FindParent(LogicalOperator &target, LogicalOperator &current);
	void PopParents(const LogicalOperator &op);
	void InsertProjectionBelowOp(LogicalOperatorPtr &op, LogicalOperatorPtr &child, bool stop_at_op);
	void CanPullThrough(column_binding_map_t<ExpressionPtr> &projection_map, const LogicalProjection &proj,
	                    bool &can_pull_through);
	void RemoveProjection(LogicalOperatorPtr &op, LogicalProjection &proj, vector<ColumnBinding> &proj_bindings);
	void PullUpNonColrefProjection(LogicalOperatorPtr &op, LogicalProjection &proj,
	                               vector<ColumnBinding> &proj_bindings, idx_t pull_up_to_here);
};

} // namespace duckdb

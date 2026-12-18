//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/optimizer.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/optimizer/expression_rewriter.hpp"
#include "duckdb/planner/logical_operator.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/common/enums/optimizer_type.hpp"

#include <functional>

namespace duckdb {
class Binder;
class FilterStatisticsOptimizer;
struct MetricsTimer;

class Optimizer {
public:
	Optimizer(Binder &binder, ClientContext &context);

	//! Optimize a plan by running specialized optimizers
	unique_ptr<LogicalOperator> Optimize(unique_ptr<LogicalOperator> plan);
	//! Lower aggregates whose ordinary grouped execution requires an explicit relational plan.
	unique_ptr<LogicalOperator> LowerMandatoryAggregateRewrites(unique_ptr<LogicalOperator> plan);
	//! Return a reference to the client context of this optimizer
	ClientContext &GetContext();
	//! Whether the specific optimizer is disabled
	bool OptimizerDisabled(OptimizerType type);
	static bool OptimizerDisabled(ClientContext &context, OptimizerType type);

public:
	ClientContext &context;
	Binder &binder;
	ExpressionRewriter rewriter;

private:
	friend class FilterStatisticsOptimizer;

	void RunBuiltInOptimizers();
	void RunOptimizer(OptimizerType type, const std::function<void()> &callback);
	MetricsTimer StartProfiler(OptimizerType type);
	void Verify(LogicalOperator &op);

public:
	// helper functions
	ExpressionPtr BindScalarFunction(const Identifier &name, ExpressionPtr c1, Identifier alias = Identifier());
	ExpressionPtr BindScalarFunction(const Identifier &name, ExpressionPtr c1, ExpressionPtr c2,
	                                 Identifier alias = Identifier());
	ExpressionPtr BindScalarFunction(const Identifier &name, ExpressionPtr c1, ExpressionPtr c2, ExpressionPtr c3);

private:
	unique_ptr<LogicalOperator> plan;
	//! enable_optimizer and debug_verify_column_bindings as set when this optimizer was created
	const bool enable_optimizer;
	const bool verify_column_bindings;

private:
	ExpressionPtr BindScalarFunction(const Identifier &name, vector<ExpressionPtr> children,
	                                 Identifier alias = Identifier());
};

} // namespace duckdb

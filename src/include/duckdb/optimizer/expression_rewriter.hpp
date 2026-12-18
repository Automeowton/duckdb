//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/expression_rewriter.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/optimizer/rule.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/common/types/value.hpp"

namespace duckdb {
class ClientContext;

//! The ExpressionRewriter performs a set of fixed rewrite rules on the expressions that occur in a SQL statement
class ExpressionRewriter : public LogicalOperatorVisitor {
public:
	explicit ExpressionRewriter(ClientContext &context) : context(context) {
	}

public:
	ClientContext &context;

public:
	void VisitOperator(LogicalOperator &op) override;
	void VisitExpression(ExpressionPtr *expression) override;

	//! Adds a custom rule; a rewriter with custom rules skips the default rule set
	void AddRule(unique_ptr<Rule> rule);

	// Generates either a constant_or_null(child) expression
	static ExpressionPtr ConstantOrNull(ClientContext &context, ExpressionPtr child, Value value);
	static ExpressionPtr ConstantOrNull(ClientContext &context, vector<ExpressionPtr> children, Value value);

private:
	//! Returns the custom rules if any were added, otherwise the default rules shared by the client context
	const vector<unique_ptr<Rule>> &GetRules();
	//! Creates the default rules, which only use the rewriter to reach its client context
	static vector<unique_ptr<Rule>> CreateDefaultRules(ExpressionRewriter &rewriter);

	//! Apply a set of rules to a specific expression
	static ExpressionPtr ApplyRules(LogicalOperator &op, const vector<unique_ptr<Rule>> &rules, ExpressionPtr expr,
	                                bool &changes_made, bool is_root = false);

	//! The set of rules as known by the Expression Rewriter
	vector<unique_ptr<Rule>> rules;
	optional_ptr<LogicalOperator> op;
};

} // namespace duckdb

#include "duckdb/optimizer/expression_rewriter.hpp"

#include "duckdb/common/exception.hpp"
#include "duckdb/function/builtin_function_lookup.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/function/scalar/generic_functions.hpp"
#include "duckdb/function/scalar/generic_common.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/optimizer/rule/contains_to_in_clause.hpp"
#include "duckdb/optimizer/rule/distinct_aggregate_optimizer.hpp"
#include "duckdb/optimizer/rule/empty_needle_removal.hpp"
#include "duckdb/optimizer/rule/equal_or_null_simplification.hpp"
#include "duckdb/optimizer/rule/in_clause_simplification.hpp"
#include "duckdb/optimizer/rule/join_dependent_filter.hpp"
#include "duckdb/optimizer/rule/list.hpp"
#include "duckdb/optimizer/rule/monotone_preimage.hpp"
#include "duckdb/optimizer/rule/predicate_factoring.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"

namespace duckdb {

vector<unique_ptr<Rule>> ExpressionRewriter::CreateDefaultRules(ExpressionRewriter &rewriter) {
	vector<unique_ptr<Rule>> rules;
	rules.push_back(make_uniq<ConstantOrderNormalizationRule>(rewriter));
	rules.push_back(make_uniq<ConstantFoldingRule>(rewriter));
	rules.push_back(make_uniq<StructExtractStructPackFoldingRule>(rewriter));
	rules.push_back(make_uniq<DistributivityRule>(rewriter));
	rules.push_back(make_uniq<ArithmeticSimplificationRule>(rewriter));
	rules.push_back(make_uniq<LeastGreatestSimplificationRule>(rewriter));
	rules.push_back(make_uniq<CaseSimplificationRule>(rewriter));
	rules.push_back(make_uniq<ConjunctionSimplificationRule>(rewriter));
	rules.push_back(make_uniq<OrRangeMergeRule>(rewriter));
	rules.push_back(make_uniq<DatePartSimplificationRule>(rewriter));
	rules.push_back(make_uniq<DateTruncSimplificationRule>(rewriter));
	rules.push_back(make_uniq<ComparisonSimplificationRule>(rewriter));
	rules.push_back(make_uniq<BetweenNullSimplificationRule>(rewriter));
	rules.push_back(make_uniq<RowComparisonSimplificationRule>(rewriter));
	rules.push_back(make_uniq<InClauseSimplificationRule>(rewriter));
	rules.push_back(make_uniq<InEnumSimplificationRule>(rewriter));
	rules.push_back(make_uniq<EnumCompareSimplificationRule>(rewriter));
	rules.push_back(make_uniq<EqualOrNullSimplification>(rewriter));
	rules.push_back(make_uniq<MoveConstantsRule>(rewriter));
	rules.push_back(make_uniq<MoveUnaryMinusRule>(rewriter));
	rules.push_back(make_uniq<MonotonePreimageRule>(rewriter));
	rules.push_back(make_uniq<LikeOptimizationRule>(rewriter));
	rules.push_back(make_uniq<StringPrefixRule>(rewriter));
	rules.push_back(make_uniq<InstrPrefixRule>(rewriter));
	rules.push_back(make_uniq<OrderedAggregateOptimizer>(rewriter));
	rules.push_back(make_uniq<DistinctAggregateOptimizer>(rewriter));
	rules.push_back(make_uniq<DistinctWindowedOptimizer>(rewriter));
	rules.push_back(make_uniq<RegexOptimizationRule>(rewriter));
	rules.push_back(make_uniq<RegexpReplaceExtractRule>(rewriter));
	rules.push_back(make_uniq<EmptyNeedleRemovalRule>(rewriter));
	rules.push_back(make_uniq<NoopReplaceRemovalRule>(rewriter));
	rules.push_back(make_uniq<EnumComparisonRule>(rewriter));
	rules.push_back(make_uniq<JoinDependentFilterRule>(rewriter));
	rules.push_back(make_uniq<TimeStampComparison>(rewriter));
	rules.push_back(make_uniq<PredicateFactoringRule>(rewriter));
	rules.push_back(make_uniq<ListComprehensionRewriteRule>(rewriter));
	rules.push_back(make_uniq<ContainsToInClauseRule>(rewriter));
	rules.push_back(make_uniq<NotComparisonSimplificationRule>(rewriter));
	rules.push_back(make_uniq<NotConjunctionSimplificationRule>(rewriter));
	rules.push_back(make_uniq<NotConstantOrNullSimplificationRule>(rewriter));

#ifdef DEBUG
	for (auto &rule : rules) {
		// root not defined in rule
		D_ASSERT(rule->root);
	}
#endif
	return rules;
}

const vector<unique_ptr<Rule>> &ExpressionRewriter::GetRules() {
	if (!rules.empty()) {
		return rules;
	}
	auto &client_data = ClientData::Get(context);
	CallOnce(client_data.default_expression_rewriter_once, [&]() {
		auto default_rewriter = make_uniq<ExpressionRewriter>(context);
		default_rewriter->rules = CreateDefaultRules(*default_rewriter);
		client_data.default_expression_rewriter = std::move(default_rewriter);
	});
	return client_data.default_expression_rewriter->rules;
}

void ExpressionRewriter::AddRule(unique_ptr<Rule> rule) {
	D_ASSERT(rule->root);
	rules.push_back(std::move(rule));
}

//! A frame of the rewrite stack: the stack holds the path from the root to the expression that is being rewritten
struct RewriteFrame {
	//! The expression of this frame
	optional_ptr<const ExpressionPtr> expr;
	//! The children of the expression
	vector<reference<const ExpressionPtr>> children;
	//! The children as they can be replaced, set once the expression is written
	vector<reference<ExpressionPtr>> writable_children;
	//! The next child to rewrite
	idx_t next_child = 0;
	bool is_root = false;

	void Initialize(const ExpressionPtr &expr_p, bool is_root_p) {
		expr = expr_p;
		is_root = is_root_p;
		next_child = 0;
		children.clear();
		writable_children.clear();
		ExpressionIterator::EnumerateChildren(*expr_p, [&](const ExpressionPtr &child) { children.push_back(child); });
	}
};

static ExpressionPtr ApplyRule(LogicalOperator &op, const vector<unique_ptr<Rule>> &rules, const ExpressionPtr &expr,
                               bool is_root) {
	vector<reference<const ExpressionPtr>> bindings;
	for (auto &rule : rules) {
		bindings.clear();
		if (!rule->root->Match(expr, bindings)) {
			continue;
		}
		// the rule matches! try to apply it
		auto result = rule->Apply(op, bindings, is_root);
		if (result) {
			D_ASSERT(result->GetReturnType() != expr->GetReturnType() ||
			         result->GetReturnType().EqualsIncludingCollation(expr->GetReturnType()));
			return result;
		}
	}
	return nullptr;
}

ExpressionPtr ExpressionRewriter::ApplyRules(LogicalOperator &op, const vector<unique_ptr<Rule>> &rules,
                                             ExpressionPtr expr, bool &changes_made, bool is_root) {
	// frames above the depth are kept to reuse their allocations
	vector<RewriteFrame> stack;
	idx_t depth = 0;
	// the number of frames at the bottom of the stack of which the expression has been written
	idx_t written_depth = 0;
	auto push_frame = [&](const ExpressionPtr &child, bool child_is_root) {
		if (depth == stack.size()) {
			stack.emplace_back();
		}
		stack[depth++].Initialize(child, child_is_root);
	};
	push_frame(expr, is_root);

	while (depth > 0) {
		auto &frame = stack[depth - 1];
		if (frame.next_child < frame.children.size()) {
			// Rewrite the subtree bottom-up so parent rules see already-simplified children.
			auto &child = frame.children[frame.next_child++].get();
			push_frame(child, false);
			continue;
		}
		auto result = ApplyRule(op, rules, *frame.expr, frame.is_root);
		if (!result) {
			depth--;
			written_depth = MinValue(written_depth, depth);
			continue;
		}
		changes_made = true;
		// write the path from the root to this expression: only shared expressions on the path are copied
		reference<ExpressionPtr> target = expr;
		for (idx_t i = 0; i + 1 < depth; i++) {
			auto &parent = stack[i];
			if (i >= written_depth) {
				auto &parent_expr = i == 0 ? expr : stack[i - 1].writable_children[stack[i - 1].next_child - 1].get();
				parent.expr = parent_expr;
				parent.children.clear();
				parent.writable_children.clear();
				ExpressionIterator::EnumerateChildren(parent_expr.write(), [&](ExpressionPtr &child) {
					parent.children.push_back(child);
					parent.writable_children.push_back(child);
				});
			}
			target = parent.writable_children[parent.next_child - 1];
		}
		written_depth = depth - 1;
		auto alias = target.get()->GetAlias();
		target.get() = std::move(result);
		if (alias.IsSet()) {
			target.get().write().SetAlias(std::move(alias));
		}
		// the expression changed: rewrite it again
		stack[depth - 1].Initialize(target, stack[depth - 1].is_root);
	}
	return expr;
}

ExpressionPtr ExpressionRewriter::ConstantOrNull(ClientContext &context, ExpressionPtr child, Value value) {
	vector<ExpressionPtr> children;
	children.push_back(std::move(child));
	return ConstantOrNull(context, std::move(children), std::move(value));
}

ExpressionPtr ExpressionRewriter::ConstantOrNull(ClientContext &context, vector<ExpressionPtr> children, Value value) {
	for (auto &child : children) {
		if (child->GetReturnType().id() == LogicalTypeId::SQLNULL) {
			// an untyped NULL child folds the call before its types are resolved: keep the type of the constant
			return make_uniq<BoundConstantExpression>(Value(value.type()));
		}
	}
	children.insert(children.begin(), make_uniq<BoundConstantExpression>(std::move(value)));
	// constant_or_null has the type of the leading constant, also when a typed NULL child folds the call
	return BindBuiltinScalarExpression(context, ConstantOrNullFun::Name, std::move(children));
}

void ExpressionRewriter::VisitOperator(LogicalOperator &op) {
	VisitOperatorChildren(op);
	this->op = &op;

	if (op.type == LogicalOperatorType::LOGICAL_FILTER) {
		// For FILTER we want to ensure we always visit the split predicates
		// Rewrites can add more predicates, so we need to loop
		auto &filter = op.Cast<LogicalFilter>();
		idx_t visited_until = 0;
		do {
			for (idx_t i = visited_until; i < filter.expressions.size(); i++) {
				VisitExpression(&filter.expressions[i]);
			}
			visited_until = filter.expressions.size();
		} while (LogicalFilter::SplitPredicates(filter.expressions));
	} else {
		VisitOperatorExpressions(op);
	}
}

void ExpressionRewriter::VisitExpression(ExpressionPtr *expression) {
	bool changes_made = false;
	*expression = ExpressionRewriter::ApplyRules(*op, GetRules(), std::move(*expression), changes_made, true);
}

ClientContext &Rule::GetContext() const {
	return rewriter.context;
}

} // namespace duckdb

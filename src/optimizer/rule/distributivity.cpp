#include "duckdb/optimizer/rule/distributivity.hpp"

#include "duckdb/optimizer/matcher/expression_matcher.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"

namespace duckdb {

DistributivityRule::DistributivityRule(ExpressionRewriter &rewriter) : Rule(rewriter) {
	// we match on an OR expression within a LogicalFilter node
	root = make_uniq<ExpressionMatcher>();
	root->expr_type = make_uniq<SpecificExpressionTypeMatcher>(ExpressionType::CONJUNCTION_OR);
}

void DistributivityRule::AddExpressionSet(const Expression &expr, expression_set_t &set) {
	// a volatile conjunct in two branches is two evaluations, so it is never common to the branches
	if (expr.GetExpressionType() == ExpressionType::CONJUNCTION_AND) {
		auto &and_expr = expr.Cast<BoundConjunctionExpression>();
		for (auto &child : and_expr.GetChildren()) {
			if (!child->IsVolatile()) {
				set.insert(*child);
			}
		}
	} else if (!expr.IsVolatile()) {
		set.insert(expr);
	}
}

ExpressionPtr DistributivityRule::ExtractExpression(vector<ExpressionPtr> &children, idx_t idx,
                                                    const Expression &expr) {
	auto &child = children[idx];
	ExpressionPtr result;
	if (child->GetExpressionType() == ExpressionType::CONJUNCTION_AND) {
		// AND, remove expression from the list
		auto remaining = child->Cast<BoundConjunctionExpression>().GetChildren();
		for (idx_t i = 0; i < remaining.size(); i++) {
			if (remaining[i]->Equals(expr)) {
				result = std::move(remaining[i]);
				remaining.erase_at(i);
				break;
			}
		}
		if (remaining.size() == 1) {
			child = std::move(remaining[0]);
		} else if (result) {
			child.write().Cast<BoundConjunctionExpression>().GetChildrenMutable() = std::move(remaining);
		}
	}
	// not an AND node(e.g. (X AND B) OR X) or this is the last expr,
	// remove the entire expression
	if (!result) {
		D_ASSERT(child->Equals(expr));
		result = std::move(child);
		children[idx] = nullptr;
	}
	D_ASSERT(result);
	return result;
}

ExpressionPtr DistributivityRule::Apply(LogicalOperator &op, const vector<reference<const ExpressionPtr>> &bindings,
                                        bool is_root) {
	auto &initial_or = bindings[0].get()->Cast<BoundConjunctionExpression>();

	// we want to find expressions that occur in each of the children of the OR
	// i.e. (X AND A) OR (X AND B) => X occurs in all branches
	// first, for the initial child, we create an expression set of which expressions occur
	// this is our initial candidate set (in the example: [X, A])
	expression_set_t candidate_set;
	AddExpressionSet(*initial_or.GetChildren()[0], candidate_set);
	// now for each of the remaining children, we create a set again and intersect them
	// in our example: the second set would be [X, B]
	// the intersection would leave [X]
	for (idx_t i = 1; i < initial_or.GetChildren().size(); i++) {
		expression_set_t next_set;
		AddExpressionSet(*initial_or.GetChildren()[i], next_set);
		expression_set_t intersect_result;
		for (auto &expr : candidate_set) {
			if (next_set.find(expr) != next_set.end()) {
				intersect_result.insert(expr);
			}
		}
		candidate_set = intersect_result;
	}
	if (candidate_set.empty()) {
		// nothing found: abort
		return nullptr;
	}
	// the branches of the OR, from which the common expressions are removed
	auto or_children = initial_or.GetChildren();
	// now for each of the remaining expressions in the candidate set we know that it is contained in all branches of
	// the OR
	auto new_root = make_uniq<BoundConjunctionExpression>(ExpressionType::CONJUNCTION_AND);
	for (auto &expr : candidate_set) {
		D_ASSERT(or_children.size() > 0);

		// extract the expression from the first child of the OR
		auto result = ExtractExpression(or_children, 0, expr.get());
		// now for the subsequent expressions, simply remove the expression
		for (idx_t i = 1; i < or_children.size(); i++) {
			ExtractExpression(or_children, i, *result);
		}
		// now we add the expression to the new root
		new_root->GetChildrenMutable().push_back(std::move(result));
	}

	// check if we completely erased one of the children of the OR
	// this happens if we have an OR in the form of "X OR (X AND A)"
	// the left child will be completely empty, as it only contains common expressions
	// in this case, any other children are not useful:
	// X OR (X AND A) is the same as "X"
	// since (1) only tuples that do not qualify "X" will not pass this predicate
	//   and (2) all tuples that qualify "X" will pass this predicate
	for (idx_t i = 0; i < or_children.size(); i++) {
		if (!or_children[i]) {
			if (new_root->GetChildren().size() <= 1) {
				return std::move(new_root->GetChildrenMutable()[0]);
			} else {
				return std::move(new_root);
			}
		}
	}
	// finally we need to add the remaining expressions in the OR to the new root
	if (or_children.size() == 1) {
		// one child: skip the OR entirely and only add the single child
		new_root->GetChildrenMutable().push_back(std::move(or_children[0]));
	} else if (or_children.size() > 1) {
		// multiple children still remain: push them into a new OR and add that to the new root
		auto new_or = make_uniq<BoundConjunctionExpression>(ExpressionType::CONJUNCTION_OR);
		for (auto &child : or_children) {
			new_or->GetChildrenMutable().push_back(std::move(child));
		}
		new_root->GetChildrenMutable().push_back(std::move(new_or));
	}
	// finally return the new root
	if (new_root->GetChildren().size() == 1) {
		return std::move(new_root->GetChildrenMutable()[0]);
	}
	return std::move(new_root);
}

} // namespace duckdb

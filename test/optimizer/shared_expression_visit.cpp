#include "catch.hpp"

#include "duckdb/optimizer/column_binding_replacer.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"

using namespace duckdb;

namespace {

ColumnBinding SharedVisitBinding(idx_t table_index) {
	return ColumnBinding(TableIndex(table_index), ProjectionIndex(0));
}

ExpressionPtr SharedVisitIsNull(ColumnBinding binding) {
	return make_uniq<BoundOperatorExpression>(ExpressionType::OPERATOR_IS_NULL, LogicalType::BOOLEAN,
	                                          make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, binding));
}

//! (a IS NULL) AND (b IS NULL)
ExpressionPtr SharedVisitConjunction() {
	return make_uniq<BoundConjunctionExpression>(ExpressionType::CONJUNCTION_AND,
	                                             SharedVisitIsNull(SharedVisitBinding(0)),
	                                             SharedVisitIsNull(SharedVisitBinding(1)));
}

const vector<ExpressionPtr> &SharedVisitChildren(const ExpressionPtr &conjunction) {
	return conjunction->Cast<BoundConjunctionExpression>().GetChildren();
}

ColumnBinding SharedVisitReferencedBinding(const ExpressionPtr &is_null) {
	auto &column = *is_null->Cast<BoundOperatorExpression>().GetChildren()[0];
	return column.Cast<BoundColumnRefExpression>().Binding();
}

} // namespace

TEST_CASE("A visitor that changes nothing keeps an expression shared", "[optimizer][expression]") {
	auto original = SharedVisitConjunction();
	auto visited = original;

	ColumnBindingReplacer replacer;
	replacer.replacement_bindings.emplace_back(SharedVisitBinding(2), SharedVisitBinding(0));
	replacer.VisitExpression(&visited);
	REQUIRE(visited.shares_with(original));

	ExpressionIterator::EnumerateExpression(visited, [](ExpressionPtr &) {});
	REQUIRE(visited.shares_with(original));

	visited = ExpressionIterator::PreorderReplace(std::move(visited),
	                                              [](const Expression &) -> ExpressionPtr { return nullptr; });
	REQUIRE(visited.shares_with(original));
}

TEST_CASE("A visitor copies the path to the expression it replaces", "[optimizer][expression]") {
	auto original = SharedVisitConjunction();
	auto visited = original;

	ColumnBindingReplacer replacer;
	replacer.replacement_bindings.emplace_back(SharedVisitBinding(0), SharedVisitBinding(2));
	replacer.VisitExpression(&visited);

	// the other holder of the expression does not see the replacement
	REQUIRE(!visited.shares_with(original));
	REQUIRE(SharedVisitReferencedBinding(SharedVisitChildren(original)[0]) == SharedVisitBinding(0));
	REQUIRE(SharedVisitReferencedBinding(SharedVisitChildren(visited)[0]) == SharedVisitBinding(2));
	REQUIRE(!SharedVisitChildren(visited)[0].shares_with(SharedVisitChildren(original)[0]));
	// the child that does not change stays shared
	REQUIRE(SharedVisitChildren(visited)[1].shares_with(SharedVisitChildren(original)[1]));
}

TEST_CASE("Replacing a child through the expression iterator copies the path to it", "[optimizer][expression]") {
	auto original = SharedVisitConjunction();
	auto visited = original;

	ExpressionIterator::VisitExpressionMutable<BoundColumnRefExpression>(visited, [](ExpressionPtr &column_ptr) {
		auto &column = column_ptr->Cast<BoundColumnRefExpression>();
		if (column.Binding() == SharedVisitBinding(1)) {
			column_ptr = make_uniq<BoundConstantExpression>(Value::INTEGER(42));
		}
	});

	REQUIRE(!visited.shares_with(original));
	REQUIRE(SharedVisitReferencedBinding(SharedVisitChildren(original)[1]) == SharedVisitBinding(1));
	REQUIRE(SharedVisitChildren(visited)[0].shares_with(SharedVisitChildren(original)[0]));
	auto &replaced = *SharedVisitChildren(visited)[1]->Cast<BoundOperatorExpression>().GetChildren()[0];
	REQUIRE(replaced.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT);
}

TEST_CASE("A visitor changes an expression that is not shared in place", "[optimizer][expression]") {
	auto visited = SharedVisitConjunction();
	auto &root = *visited;
	auto &first_child = *SharedVisitChildren(visited)[0];

	ColumnBindingReplacer replacer;
	replacer.replacement_bindings.emplace_back(SharedVisitBinding(0), SharedVisitBinding(2));
	replacer.VisitExpression(&visited);

	REQUIRE(RefersToSameObject(*visited, root));
	REQUIRE(RefersToSameObject(*SharedVisitChildren(visited)[0], first_child));
	REQUIRE(SharedVisitReferencedBinding(SharedVisitChildren(visited)[0]) == SharedVisitBinding(2));
}

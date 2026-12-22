#include "catch.hpp"

#include "duckdb/common/serializer/binary_serializer.hpp"
#include "duckdb/common/serializer/memory_stream.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/logical_operator_deep_copy.hpp"
#include "duckdb/planner/operator/logical_column_data_get.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_top_n.hpp"
#include "duckdb/planner/planner.hpp"
#include "test_helpers.hpp"

#include <typeinfo>

using namespace duckdb;

namespace {

void RequireCopiedOperator(const LogicalOperator &original, const LogicalOperator &copy) {
	REQUIRE(&original != &copy);
	REQUIRE(typeid(original) == typeid(copy));
	REQUIRE(original.type == copy.type);
	REQUIRE(original.types == copy.types);
	REQUIRE(original.has_estimated_cardinality == copy.has_estimated_cardinality);
	REQUIRE(original.estimated_cardinality == copy.estimated_cardinality);
	REQUIRE(original.GetColumnBindings() == copy.GetColumnBindings());
	REQUIRE(original.GetTableIndex() == copy.GetTableIndex());
	REQUIRE(original.expressions.size() == copy.expressions.size());
	for (idx_t i = 0; i < original.expressions.size(); i++) {
		REQUIRE(original.expressions[i].shares_with(copy.expressions[i]));
	}
	// the copy is a copy of one operator: it shares the children
	REQUIRE(original.children.size() == copy.children.size());
	for (idx_t i = 0; i < original.children.size(); i++) {
		REQUIRE(original.children[i].shares_with(copy.children[i]));
	}
}

bool TrySerializePlan(ClientContext &context, const LogicalOperator &op, string &result) {
	MemoryStream stream(Allocator::Get(context));
	try {
		BinarySerializer::Serialize(op, stream);
	} catch (std::exception &) {
		return false;
	}
	result = string(const_char_ptr_cast(stream.GetData()), stream.GetPosition());
	return true;
}

void RequireCopiedPlan(ClientContext &context, const LogicalOperator &plan) {
	auto copy = plan.Copy();
	RequireCopiedOperator(plan, *copy);
	REQUIRE(plan.ToString() == copy->ToString());
	string original_bytes;
	if (TrySerializePlan(context, plan, original_bytes)) {
		string copy_bytes;
		REQUIRE(TrySerializePlan(context, *copy, copy_bytes));
		REQUIRE(original_bytes == copy_bytes);
	}
	for (auto &child : plan.children) {
		RequireCopiedPlan(context, *child);
	}
}

void CopyPlansOfQuery(Connection &con, const string &sql) {
	INFO(sql);
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	REQUIRE(parser.statements.size() == 1);

	con.context->transaction.BeginTransaction();
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto plan = std::move(planner.plan);
	RequireCopiedPlan(*con.context, *plan);

	Optimizer optimizer(*planner.binder, *con.context);
	plan = optimizer.Optimize(std::move(plan));
	plan.write().ResolveOperatorTypes();
	RequireCopiedPlan(*con.context, *plan);
	con.context->transaction.Commit();
}

void CollectOperators(const LogicalOperator &op, vector<reference<const LogicalOperator>> &result) {
	result.push_back(op);
	for (auto &child : op.children) {
		CollectOperators(*child, result);
	}
}

unordered_set<TableIndex> CollectTableIndexes(const LogicalOperator &plan) {
	vector<reference<const LogicalOperator>> operators;
	CollectOperators(plan, operators);
	unordered_set<TableIndex> result;
	for (auto &op : operators) {
		for (auto &index : op.get().GetTableIndex()) {
			result.insert(index);
		}
	}
	return result;
}

void RequireUnsharedPlan(const LogicalOperator &plan) {
	for (auto &child : plan.children) {
		REQUIRE_FALSE(child.is_shared());
		RequireUnsharedPlan(*child);
	}
}

void RequireRenumberedCopy(ClientContext &context, Binder &binder, const LogicalOperatorPtr &plan) {
	string original_bytes;
	if (!TrySerializePlan(context, *plan, original_bytes)) {
		return;
	}
	auto original_text = plan->ToString();
	auto original_indexes = CollectTableIndexes(*plan);

	LogicalOperatorDeepCopy copier(binder, nullptr);
	auto copy = copier.DeepCopy(plan);

	// the original is unchanged, and no operator of it is shared with the copy
	string bytes_after_copy;
	REQUIRE(TrySerializePlan(context, *plan, bytes_after_copy));
	REQUIRE(original_bytes == bytes_after_copy);
	REQUIRE(plan->ToString() == original_text);
	RequireUnsharedPlan(*plan);
	RequireUnsharedPlan(*copy);

	// the copy has the same operators with other table indexes
	vector<reference<const LogicalOperator>> original_operators;
	vector<reference<const LogicalOperator>> copy_operators;
	CollectOperators(*plan, original_operators);
	CollectOperators(*copy, copy_operators);
	REQUIRE(original_operators.size() == copy_operators.size());
	for (idx_t i = 0; i < original_operators.size(); i++) {
		auto &original = original_operators[i].get();
		auto &copied = copy_operators[i].get();
		REQUIRE(&original != &copied);
		REQUIRE(typeid(original) == typeid(copied));
		REQUIRE(original.GetTableIndex().size() == copied.GetTableIndex().size());
		REQUIRE_FALSE(copied.has_estimated_cardinality);
	}
	for (auto &index : CollectTableIndexes(*copy)) {
		REQUIRE(original_indexes.find(index) == original_indexes.end());
	}

	// a copy of the plan and a copy of the serialized and deserialized plan are the same
	auto deserialized_plan = plan->DeepCopy(context);
	string deserialized_bytes;
	REQUIRE(TrySerializePlan(context, *deserialized_plan, deserialized_bytes));
	if (deserialized_bytes != original_bytes) {
		// the types of aggregate states are not serialized in a fixed order
		return;
	}
	auto shared_binder = Binder::CreateBinder(context);
	auto serialized_binder = Binder::CreateBinder(context);
	LogicalOperatorDeepCopy shared_copier(*shared_binder, nullptr);
	LogicalOperatorDeepCopy serialized_copier(*serialized_binder, nullptr);
	auto shared_copy = shared_copier.DeepCopy(plan);
	auto serialized_copy = serialized_copier.DeepCopy(deserialized_plan);
	string shared_bytes;
	string serialized_bytes;
	REQUIRE(TrySerializePlan(context, *shared_copy, shared_bytes));
	REQUIRE(TrySerializePlan(context, *serialized_copy, serialized_bytes));
	REQUIRE(shared_bytes == serialized_bytes);
	REQUIRE(shared_copy->ToString() == serialized_copy->ToString());
}

void RenumberPlansOfQuery(Connection &con, const string &sql) {
	INFO(sql);
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	REQUIRE(parser.statements.size() == 1);

	con.context->transaction.BeginTransaction();
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto plan = std::move(planner.plan);
	RequireRenumberedCopy(*con.context, *planner.binder, plan);

	Optimizer optimizer(*planner.binder, *con.context);
	plan = optimizer.Optimize(std::move(plan));
	RequireRenumberedCopy(*con.context, *planner.binder, plan);
	con.context->transaction.Commit();
}

LogicalOperatorPtr OptimizedPlan(Connection &con, Planner &planner, const string &sql) {
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	planner.CreatePlan(std::move(parser.statements[0]));
	Optimizer optimizer(*planner.binder, *con.context);
	return optimizer.Optimize(std::move(planner.plan));
}

template <class T>
optional_ptr<const T> FindOperator(const LogicalOperator &plan, LogicalOperatorType type) {
	vector<reference<const LogicalOperator>> operators;
	CollectOperators(plan, operators);
	for (auto &op : operators) {
		if (op.get().type == type) {
			return &op.get().Cast<T>();
		}
	}
	return nullptr;
}

void CreateCopyTables(Connection &con) {
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE t (i INTEGER, j INTEGER, s VARCHAR)"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO t SELECT range, range % 10, range::VARCHAR FROM range(1000)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE u (i INTEGER, k INTEGER)"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO u SELECT range, range % 7 FROM range(500)"));
}

vector<string> CopiedQueries() {
	return {
	    "SELECT 42",
	    "SELECT i + 1 FROM t WHERE j = 3 AND s LIKE '1%'",
	    "SELECT * FROM t WHERE 1 = 0",
	    "SELECT j, sum(i), count(*) FROM t GROUP BY ROLLUP (j)",
	    "SELECT j, count(DISTINCT i) FROM t GROUP BY j",
	    "SELECT * FROM t JOIN u USING (i) WHERE t.j > 2",
	    "SELECT * FROM t LEFT JOIN u ON t.i < u.k + t.j",
	    "SELECT * FROM t, u",
	    "SELECT * FROM t POSITIONAL JOIN u",
	    "SELECT * FROM t ASOF JOIN u ON t.i >= u.i",
	    "SELECT * FROM t SEMI JOIN u ON t.i = u.i",
	    "SELECT * FROM t ORDER BY j DESC NULLS LAST, i",
	    "SELECT * FROM t ORDER BY j LIMIT 5 OFFSET 2",
	    "SELECT * FROM t LIMIT 10",
	    "SELECT * FROM t LIMIT 10 PERCENT",
	    "SELECT DISTINCT ON (j) i, j FROM t ORDER BY j, i",
	    "SELECT DISTINCT j FROM t",
	    "SELECT i, row_number() OVER (PARTITION BY j ORDER BY i) FROM t",
	    "SELECT unnest([i, j]) FROM t",
	    "SELECT i FROM t UNION ALL SELECT i FROM u",
	    "SELECT i FROM t INTERSECT SELECT i FROM u",
	    "SELECT i FROM t EXCEPT SELECT k FROM u",
	    "WITH c AS MATERIALIZED (SELECT j, count(*) AS n FROM t GROUP BY j) SELECT * FROM c a JOIN c b ON a.j = b.n",
	    "WITH RECURSIVE r(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM r WHERE x < 10) SELECT * FROM r",
	    "SELECT * FROM t USING SAMPLE 10 ROWS",
	    "SELECT * FROM t TABLESAMPLE SYSTEM (10%)",
	    "SELECT * FROM (VALUES (1, 'a'), (2, 'b')) v(x, y)",
	    "SELECT i, (SELECT max(k) FROM u WHERE u.i = t.i) FROM t",
	    "SELECT * FROM t WHERE i IN (SELECT k FROM u)",
	    "SELECT * FROM t WHERE EXISTS (SELECT 1 FROM u WHERE u.k = t.j AND u.i < t.i)",
	    "SELECT * FROM range(10) r(x), LATERAL (SELECT r.x + i FROM u LIMIT 2)",
	};
}

} // namespace

TEST_CASE("Logical operators are copied with all of their fields", "[optimizer][logical_operator_copy]") {
	DuckDB db;
	Connection con(db);
	CreateCopyTables(con);

	for (auto &query : CopiedQueries()) {
		CopyPlansOfQuery(con, query);
	}
}

TEST_CASE("Logical operators that cannot be copied throw", "[optimizer][logical_operator_copy]") {
	DuckDB db;
	Connection con(db);

	Parser parser(*con.context);
	parser.ParseQuery("CREATE TABLE created (i INTEGER)");
	con.context->transaction.BeginTransaction();
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	REQUIRE_THROWS_WITH(planner.plan->Copy(), Catch::Contains("cannot be copied"));
	con.context->transaction.Commit();

	vector<LogicalType> types {LogicalType::INTEGER};
}

TEST_CASE("A copy of a column data scan scans the same collection", "[optimizer][logical_operator_copy]") {
	DuckDB db;
	Connection con(db);
	vector<LogicalType> types {LogicalType::INTEGER};

	// a collection that the plan owns is owned by the copies together
	LogicalOperatorPtr copy_of_owning;
	const ColumnDataCollection *owned_collection;
	{
		LogicalColumnDataGet owning(TableIndex(0), types, make_uniq<ColumnDataCollection>(*con.context, types));
		REQUIRE(owning.owns_collection);
		owned_collection = owning.collection.get();
		copy_of_owning = owning.Copy();
		RequireCopiedOperator(owning, *copy_of_owning);
	}
	auto &owning_copy = copy_of_owning->Cast<LogicalColumnDataGet>();
	REQUIRE(owning_copy.owns_collection);
	REQUIRE(owning_copy.collection.get() == owned_collection);
	REQUIRE(owning_copy.collection->Count() == 0);

	ColumnDataCollection collection(*con.context, types);
	LogicalColumnDataGet referencing(TableIndex(0), types, collection);
	REQUIRE_FALSE(referencing.owns_collection);
	auto copy = referencing.Copy();
	REQUIRE(copy->Cast<LogicalColumnDataGet>().collection.get() == &collection);
	REQUIRE_FALSE(copy->Cast<LogicalColumnDataGet>().owns_collection);
	RequireCopiedOperator(referencing, *copy);
}

TEST_CASE("Writing to a shared logical operator copies only that operator", "[optimizer][logical_operator_copy]") {
	DuckDB db;
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE t (i INTEGER, j INTEGER)"));

	Parser parser(*con.context);
	parser.ParseQuery("SELECT i + 1 FROM t WHERE j = 3");
	con.context->transaction.BeginTransaction();
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto plan = std::move(planner.plan);
	REQUIRE(plan->children.size() == 1);
	REQUIRE_FALSE(plan.is_shared());

	// an unshared operator is written in place
	auto original = plan.get();
	plan.write().SetEstimatedCardinality(1);
	REQUIRE(plan.get() == original);

	auto snapshot = plan;
	auto snapshot_text = snapshot->ToString();
	REQUIRE(plan.is_shared());

	plan.write().SetEstimatedCardinality(2);
	REQUIRE_FALSE(plan.shares_with(snapshot));
	REQUIRE(snapshot.get() == original);
	REQUIRE(snapshot->estimated_cardinality == 1);
	REQUIRE(plan->estimated_cardinality == 2);
	// the copy still shares the child with the snapshot
	REQUIRE(plan->children[0].shares_with(snapshot->children[0]));

	plan.write().children[0].write().SetEstimatedCardinality(3);
	REQUIRE_FALSE(plan->children[0].shares_with(snapshot->children[0]));
	REQUIRE(plan->children[0]->estimated_cardinality == 3);
	REQUIRE(snapshot->ToString() == snapshot_text);
	con.context->transaction.Commit();
}

TEST_CASE("A logical plan is copied with new table indexes", "[optimizer][logical_operator_copy]") {
	DuckDB db;
	Connection con(db);
	CreateCopyTables(con);

	for (auto &query : CopiedQueries()) {
		RenumberPlansOfQuery(con, query);
	}
}

TEST_CASE("A copy of a logical plan shares what the new table indexes do not change",
          "[optimizer][logical_operator_copy]") {
	DuckDB db;
	Connection con(db);
	CreateCopyTables(con);

	Parser parser(*con.context);
	parser.ParseQuery("SELECT i + 1, 42 FROM t");
	con.context->transaction.BeginTransaction();
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto plan = std::move(planner.plan);
	REQUIRE(plan->type == LogicalOperatorType::LOGICAL_PROJECTION);

	LogicalOperatorDeepCopy copier(*planner.binder, nullptr);
	auto copy = copier.DeepCopy(plan);
	REQUIRE(copy->type == LogicalOperatorType::LOGICAL_PROJECTION);
	REQUIRE(copy->expressions.size() == 2);

	// the addition refers to a column of the scan, the constants do not
	REQUIRE_FALSE(copy->expressions[0].shares_with(plan->expressions[0]));
	auto &addition = plan->expressions[0]->Cast<BoundFunctionExpression>();
	auto &copied_addition = copy->expressions[0]->Cast<BoundFunctionExpression>();
	REQUIRE_FALSE(copied_addition.GetChildren()[0].shares_with(addition.GetChildren()[0]));
	REQUIRE(copied_addition.GetChildren()[1].shares_with(addition.GetChildren()[1]));
	REQUIRE(copy->expressions[1].shares_with(plan->expressions[1]));
	con.context->transaction.Commit();
}

TEST_CASE("A copy of a logical plan does not push filters into the scans of the original",
          "[optimizer][logical_operator_copy]") {
	DuckDB db;
	Connection con(db);
	CreateCopyTables(con);
	con.context->transaction.BeginTransaction();

	{
		Planner planner(*con.context);
		auto plan = OptimizedPlan(con, planner, "SELECT * FROM t ORDER BY i LIMIT 5");
		auto top_n = FindOperator<LogicalTopN>(*plan, LogicalOperatorType::LOGICAL_TOP_N);
		REQUIRE(top_n);
		REQUIRE(top_n->dynamic_filter);
		// a copy of the operator is the same operator of another version of the plan
		REQUIRE(top_n->Copy()->Cast<LogicalTopN>().dynamic_filter == top_n->dynamic_filter);

		LogicalOperatorDeepCopy copier(*planner.binder, nullptr);
		auto copy = copier.DeepCopy(plan);
		auto copied_top_n = FindOperator<LogicalTopN>(*copy, LogicalOperatorType::LOGICAL_TOP_N);
		REQUIRE(copied_top_n);
		REQUIRE_FALSE(copied_top_n->dynamic_filter);
		REQUIRE(top_n->dynamic_filter);
	}
	{
		Planner planner(*con.context);
		auto plan = OptimizedPlan(con, planner, "SELECT * FROM t JOIN u USING (i)");
		auto join = FindOperator<LogicalComparisonJoin>(*plan, LogicalOperatorType::LOGICAL_COMPARISON_JOIN);
		REQUIRE(join);
		REQUIRE(join->filter_pushdown);
		auto join_copy = join->Copy();
		auto &copied_pushdown = join_copy->Cast<LogicalComparisonJoin>().filter_pushdown;
		REQUIRE(copied_pushdown);
		REQUIRE(copied_pushdown->probe_info.size() == join->filter_pushdown->probe_info.size());

		LogicalOperatorDeepCopy copier(*planner.binder, nullptr);
		auto copy = copier.DeepCopy(plan);
		auto copied_join = FindOperator<LogicalComparisonJoin>(*copy, LogicalOperatorType::LOGICAL_COMPARISON_JOIN);
		REQUIRE(copied_join);
		REQUIRE_FALSE(copied_join->filter_pushdown);
		REQUIRE(join->filter_pushdown);
	}
	con.context->transaction.Commit();
}

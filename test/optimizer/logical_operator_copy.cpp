#include "catch.hpp"

#include "duckdb/common/serializer/binary_serializer.hpp"
#include "duckdb/common/serializer/memory_stream.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/operator/logical_column_data_get.hpp"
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

} // namespace

TEST_CASE("Logical operators are copied with all of their fields", "[optimizer][logical_operator_copy]") {
	DuckDB db;
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE t (i INTEGER, j INTEGER, s VARCHAR)"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO t SELECT range, range % 10, range::VARCHAR FROM range(1000)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE u (i INTEGER, k INTEGER)"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO u SELECT range, range % 7 FROM range(500)"));
	// a join that has join filters to push down cannot be copied
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers = 'join_filter_pushdown'"));

	const vector<string> queries {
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
	for (auto &query : queries) {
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
	// the only owner of a collection cannot share it with a copy
	LogicalColumnDataGet owning(TableIndex(0), types, make_uniq<ColumnDataCollection>(*con.context, types));
	REQUIRE_THROWS_WITH(owning.Copy(), Catch::Contains("only owner of its collection"));

	ColumnDataCollection collection(*con.context, types);
	LogicalColumnDataGet referencing(TableIndex(0), types, collection);
	auto copy = referencing.Copy();
	REQUIRE(copy->Cast<LogicalColumnDataGet>().collection.get() == &collection);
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

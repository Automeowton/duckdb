#include "catch.hpp"
#include "duckdb/common/serializer/binary_deserializer.hpp"
#include "duckdb/common/serializer/binary_serializer.hpp"
#include "duckdb/common/serializer/memory_stream.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/operator_expression.hpp"

using namespace duckdb;

static unique_ptr<ParsedExpression> SpreadExpression() {
	return make_uniq<OperatorExpression>(ExpressionType::OPERATOR_SPREAD, make_uniq<ColumnRefExpression>("t"));
}

TEST_CASE("A spread argument is not serialized to storage versions before v2.1.0", "[serialization]") {
	auto spread = SpreadExpression();
	for (auto &version : {"v1.0.0", "v1.5.2", "v2.0.0"}) {
		MemoryStream stream;
		SerializationOptions options;
		options.storage_compatibility = StorageCompatibility::FromString(version);
		REQUIRE_THROWS_WITH(BinarySerializer::Serialize(*spread, stream, options),
		                    Catch::Contains("Cannot serialize a spread argument"));
	}
}

TEST_CASE("A spread argument round-trips through serialization from storage version v2.1.0", "[serialization]") {
	auto spread = SpreadExpression();
	for (auto &version : {"v2.1.0", "latest"}) {
		MemoryStream stream;
		SerializationOptions options;
		options.storage_compatibility = StorageCompatibility::FromString(version);
		BinarySerializer::Serialize(*spread, stream, options);
		stream.Rewind();
		auto result = BinaryDeserializer::Deserialize<ParsedExpression>(stream);
		REQUIRE(result->GetExpressionType() == ExpressionType::OPERATOR_SPREAD);
		REQUIRE(result->ToString() == "t...");
	}
}

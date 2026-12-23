#include "catch.hpp"
#include "test_helpers.hpp"

#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/function/builtin_function_lookup.hpp"
#include "duckdb/optimizer/expression_rewriter.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_lambda_expression.hpp"
#include "duckdb/planner/expression/bound_lambdaref_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/operator/logical_dummy_scan.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"

using namespace duckdb;

namespace {

//! The columns of the chunk that the built expressions are executed on
constexpr idx_t LIST_COLUMN = 0;
constexpr idx_t C_COLUMN = 1;
constexpr idx_t D_COLUMN = 2;
constexpr idx_t OTHER_LIST_COLUMN = 3;

//! Builds expressions around lambdas in a transaction, and executes them on the row
//! l = [1, 2, 3], c = 10, d = 100, other = [10, 20]
struct LambdaBuilderTest {
	LambdaBuilderTest() : con(db), context(*con.context) {
		con.BeginTransaction();
		input.Initialize(context, {LogicalType::LIST(LogicalType::INTEGER), LogicalType::INTEGER, LogicalType::INTEGER,
		                           LogicalType::LIST(LogicalType::INTEGER)});
		input.data[LIST_COLUMN].Append(Value::LIST({Value::INTEGER(1), Value::INTEGER(2), Value::INTEGER(3)}));
		input.data[C_COLUMN].Append(Value::INTEGER(10));
		input.data[D_COLUMN].Append(Value::INTEGER(100));
		input.data[OTHER_LIST_COLUMN].Append(Value::LIST({Value::INTEGER(10), Value::INTEGER(20)}));
		input.CheckCardinality(1);
	}
	~LambdaBuilderTest() {
		con.Rollback();
	}

	unique_ptr<Expression> Column(idx_t column) {
		return make_uniq<BoundReferenceExpression>(input.data[column].GetType(), column);
	}
	unique_ptr<Expression> Call(const string &name, unique_ptr<Expression> left, unique_ptr<Expression> right) {
		vector<unique_ptr<Expression>> children;
		children.push_back(std::move(left));
		children.push_back(std::move(right));
		return BindBuiltinScalarExpression(context, Identifier(name), std::move(children));
	}
	//! Binds a function that takes a lambda
	unique_ptr<BoundFunctionExpression> Bind(const string &name, vector<unique_ptr<Expression>> children) {
		return BindBuiltinScalarFunction(context, Identifier(name), std::move(children));
	}
	unique_ptr<BoundFunctionExpression> BindList(const string &name, unique_ptr<Expression> list,
	                                             unique_ptr<Expression> lambda) {
		vector<unique_ptr<Expression>> children;
		children.push_back(std::move(list));
		children.push_back(std::move(lambda));
		return Bind(name, std::move(children));
	}
	string Execute(const Expression &expr) {
		ExpressionExecutor executor(context, expr);
		Vector result(expr.GetReturnType());
		executor.ExecuteExpression(input, result);
		return result.GetValue(0).ToString();
	}

	DuckDB db;
	Connection con;
	ClientContext &context;
	DataChunk input;
};

const BoundLambdaRefExpression &LambdaRef(const Expression &expr) {
	return expr.Cast<BoundLambdaRefExpression>();
}

//! Whether an expression refers to a lambda around it: the references in the bodies of its own lambdas do not count
bool HasFreeLambdaRef(const Expression &expr) {
	if (expr.GetExpressionClass() == ExpressionClass::BOUND_LAMBDA_REF) {
		return true;
	}
	bool result = false;
	ExpressionIterator::EnumerateChildrenSkipLambdaBody(
	    expr, [&](const Expression &child) { result = result || HasFreeLambdaRef(child); });
	return result;
}

//! Runs the expression rewriter on a projection of the expression
unique_ptr<Expression> Rewrite(ClientContext &context, unique_ptr<Expression> expr) {
	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(std::move(expr));
	LogicalProjection projection(TableIndex(1), std::move(expressions));
	projection.children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
	ExpressionRewriter rewriter(context);
	rewriter.VisitOperator(projection);
	return std::move(projection.expressions[0]);
}

} // namespace

TEST_CASE("LambdaBuilder builds a lambda with a parameter and a capture", "[lambda_builder]") {
	LambdaBuilderTest test;
	// list_transform(l, lambda x: x + c)
	auto lambda = BoundLambdaExpression::Build([&](LambdaBuilder &builder) {
		auto x = builder.AddParameter(Identifier("x"), LogicalType::INTEGER);
		auto c = builder.AddCapture(test.Column(C_COLUMN));
		REQUIRE(LambdaRef(*x).IsParameter());
		REQUIRE(LambdaRef(*x).Index() == 0);
		REQUIRE(LambdaRef(*c).IsCapture());
		REQUIRE(LambdaRef(*c).Index() == 0);
		return test.Call("+", std::move(x), std::move(c));
	});
	REQUIRE(lambda->ParameterCount() == 1);
	REQUIRE(lambda->ParameterNames() == vector<Identifier> {Identifier("x")});
	REQUIRE(lambda->Captures().size() == 1);
	REQUIRE(lambda->GetReturnType() == LogicalType::LAMBDA);
	REQUIRE(lambda->ToString() == "lambda x: \"+\"(x, #[capture.0])");

	auto function = test.BindList("list_transform", test.Column(LIST_COLUMN), std::move(lambda));
	REQUIRE(function->GetReturnType() == LogicalType::LIST(LogicalType::INTEGER));
	REQUIRE(test.Execute(*function) == "[11, 12, 13]");
	// a copy holds its own lambda
	REQUIRE(test.Execute(*function->Copy()) == "[11, 12, 13]");
}

TEST_CASE("LambdaBuilder parameters can be used more than once, or not at all", "[lambda_builder]") {
	LambdaBuilderTest test;
	SECTION("a parameter that is used twice") {
		// list_transform(l, lambda x: x * x)
		auto lambda = BoundLambdaExpression::Build([&](LambdaBuilder &builder) {
			auto x = builder.AddParameter(Identifier("x"), LogicalType::INTEGER);
			auto x_copy = x->Copy();
			return test.Call("*", std::move(x), std::move(x_copy));
		});
		REQUIRE(lambda->ParameterCount() == 1);
		REQUIRE(lambda->Captures().empty());
		REQUIRE(test.Execute(*test.BindList("list_transform", test.Column(LIST_COLUMN), std::move(lambda))) ==
		        "[1, 4, 9]");
	}
	SECTION("the index of list_transform is declared, but not used") {
		// list_transform(l, lambda x, i: x + c)
		auto lambda = BoundLambdaExpression::Build([&](LambdaBuilder &builder) {
			auto x = builder.AddParameter(Identifier("x"), LogicalType::INTEGER);
			builder.AddParameter(Identifier("i"), LogicalType::BIGINT);
			return test.Call("+", std::move(x), builder.AddCapture(test.Column(C_COLUMN)));
		});
		REQUIRE(lambda->ParameterCount() == 2);
		REQUIRE(lambda->ParameterNames() == vector<Identifier> {Identifier("x"), Identifier("i")});
		REQUIRE(test.Execute(*test.BindList("list_transform", test.Column(LIST_COLUMN), std::move(lambda))) ==
		        "[11, 12, 13]");
	}
	SECTION("the element is declared, but not used") {
		// list_filter(l, lambda x, i: i > 1)
		auto lambda = BoundLambdaExpression::Build([&](LambdaBuilder &builder) {
			builder.AddParameter(Identifier("x"), LogicalType::INTEGER);
			auto i = builder.AddParameter(Identifier("i"), LogicalType::BIGINT);
			REQUIRE(LambdaRef(*i).Index() == 1);
			return test.Call(">", std::move(i), make_uniq<BoundConstantExpression>(Value::BIGINT(1)));
		});
		REQUIRE(lambda->ParameterCount() == 2);
		REQUIRE(test.Execute(*test.BindList("list_filter", test.Column(LIST_COLUMN), std::move(lambda))) == "[2, 3]");
	}
}

TEST_CASE("LambdaBuilder captures and parameters can be added in any order", "[lambda_builder]") {
	LambdaBuilderTest test;
	// list_transform(l, lambda x, i: x * c + i * d + 1000)
	auto lambda = BoundLambdaExpression::Build([&](LambdaBuilder &builder) {
		auto c = builder.AddCapture(test.Column(C_COLUMN));
		auto x = builder.AddParameter(Identifier("x"), LogicalType::INTEGER);
		auto d = builder.AddCapture(test.Column(D_COLUMN));
		auto i = builder.AddParameter(Identifier("i"), LogicalType::BIGINT);
		auto constant = builder.AddCapture(make_uniq<BoundConstantExpression>(Value::BIGINT(1000)));
		REQUIRE(LambdaRef(*c).Index() == 0);
		REQUIRE(LambdaRef(*d).Index() == 1);
		REQUIRE(LambdaRef(*constant).Index() == 2);
		REQUIRE(LambdaRef(*x).Index() == 0);
		REQUIRE(LambdaRef(*i).Index() == 1);
		auto left = test.Call("*", std::move(x), std::move(c));
		auto right = test.Call("*", std::move(i), std::move(d));
		return test.Call("+", test.Call("+", std::move(left), std::move(right)), std::move(constant));
	});
	REQUIRE(lambda->ParameterCount() == 2);
	REQUIRE(lambda->Captures().size() == 3);
	REQUIRE(test.Execute(*test.BindList("list_transform", test.Column(LIST_COLUMN), std::move(lambda))) ==
	        "[1110, 1220, 1330]");
}

TEST_CASE("LambdaBuilder merges equal captures, unless they are volatile", "[lambda_builder]") {
	LambdaBuilderTest test;
	SECTION("equal captures are one capture") {
		// list_transform(l, lambda x: x + c + (c + d) + c + (c + d))
		auto lambda = BoundLambdaExpression::Build([&](LambdaBuilder &builder) {
			auto x = builder.AddParameter(Identifier("x"), LogicalType::INTEGER);
			auto c = builder.AddCapture(test.Column(C_COLUMN));
			auto sum = builder.AddCapture(test.Call("+", test.Column(C_COLUMN), test.Column(D_COLUMN)));
			auto same_c = builder.AddCapture(test.Column(C_COLUMN));
			auto same_sum = builder.AddCapture(test.Call("+", test.Column(C_COLUMN), test.Column(D_COLUMN)));
			auto d = builder.AddCapture(test.Column(D_COLUMN));
			REQUIRE(LambdaRef(*c).Index() == 0);
			REQUIRE(LambdaRef(*sum).Index() == 1);
			REQUIRE(LambdaRef(*same_c).Index() == 0);
			REQUIRE(LambdaRef(*same_sum).Index() == 1);
			REQUIRE(LambdaRef(*d).Index() == 2);
			auto result = test.Call("+", std::move(x), std::move(c));
			result = test.Call("+", std::move(result), std::move(sum));
			result = test.Call("+", std::move(result), std::move(same_c));
			return test.Call("+", std::move(result), std::move(same_sum));
		});
		REQUIRE(lambda->Captures().size() == 3);
		REQUIRE(test.Execute(*test.BindList("list_transform", test.Column(LIST_COLUMN), std::move(lambda))) ==
		        "[241, 242, 243]");
	}
	SECTION("volatile captures are evaluated separately") {
		// list_transform(l, lambda x: random() = random())
		auto lambda = BoundLambdaExpression::Build([&](LambdaBuilder &builder) {
			builder.AddParameter(Identifier("x"), LogicalType::INTEGER);
			auto random = builder.AddCapture(test.Bind("random", {}));
			auto other_random = builder.AddCapture(test.Bind("random", {}));
			REQUIRE(LambdaRef(*random).Index() == 0);
			REQUIRE(LambdaRef(*other_random).Index() == 1);
			return test.Call("=", std::move(random), std::move(other_random));
		});
		REQUIRE(lambda->Captures().size() == 2);
		REQUIRE(Expression::Equals(*lambda->Captures()[0], *lambda->Captures()[1]));
		auto function = test.BindList("list_transform", test.Column(LIST_COLUMN), std::move(lambda));
		REQUIRE(function->IsVolatile());
		REQUIRE(test.Execute(*function) == "[false, false, false]");
	}
}

TEST_CASE("LambdaBuilder builds a lambda in the body of another", "[lambda_builder]") {
	LambdaBuilderTest test;
	// list_transform(l, lambda x: list_transform(other, lambda y: x + y + c))
	auto lambda = BoundLambdaExpression::Build([&](LambdaBuilder &outer) {
		auto x = outer.AddParameter(Identifier("x"), LogicalType::INTEGER);
		auto other = outer.AddCapture(test.Column(OTHER_LIST_COLUMN));
		auto inner_lambda = BoundLambdaExpression::Build([&](LambdaBuilder &inner) {
			auto y = inner.AddParameter(Identifier("y"), LogicalType::INTEGER);
			// the parameter of the enclosing lambda, and a column that the enclosing lambda captures in turn
			auto outer_x = inner.AddCapture(x->Copy());
			auto c = inner.AddCapture(outer.AddCapture(test.Column(C_COLUMN)));
			REQUIRE(LambdaRef(*outer_x).IsCapture());
			return test.Call("+", test.Call("+", std::move(outer_x), std::move(y)), std::move(c));
		});
		REQUIRE(inner_lambda->Captures().size() == 2);
		REQUIRE(LambdaRef(*inner_lambda->Captures()[0]).IsParameter());
		REQUIRE(LambdaRef(*inner_lambda->Captures()[1]).IsCapture());
		return test.BindList("list_transform", std::move(other), std::move(inner_lambda));
	});
	REQUIRE(lambda->ParameterCount() == 1);
	REQUIRE(lambda->Captures().size() == 2);
	auto function = test.BindList("list_transform", test.Column(LIST_COLUMN), std::move(lambda));
	REQUIRE(function->GetReturnType() == LogicalType::LIST(LogicalType::LIST(LogicalType::INTEGER)));
	REQUIRE(test.Execute(*function) == "[[21, 31], [22, 32], [23, 33]]");
}

TEST_CASE("LambdaBuilder builds the lambdas of invoke and list_reduce", "[lambda_builder]") {
	LambdaBuilderTest test;
	SECTION("invoke with two parameters") {
		// invoke(lambda a, b: a - b + d, c, d)
		auto lambda = BoundLambdaExpression::Build([&](LambdaBuilder &builder) {
			auto a = builder.AddParameter(Identifier("a"), LogicalType::INTEGER);
			auto b = builder.AddParameter(Identifier("b"), LogicalType::INTEGER);
			auto d = builder.AddCapture(test.Column(D_COLUMN));
			return test.Call("+", test.Call("-", std::move(a), std::move(b)), std::move(d));
		});
		vector<unique_ptr<Expression>> children;
		children.push_back(std::move(lambda));
		children.push_back(test.Column(C_COLUMN));
		children.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(7)));
		auto function = test.Bind("invoke", std::move(children));
		REQUIRE(function->GetReturnType() == LogicalType::INTEGER);
		REQUIRE(test.Execute(*function) == "103");
	}
	SECTION("list_reduce") {
		// list_reduce(l, lambda acc, x: acc * c + x)
		auto lambda = BoundLambdaExpression::Build([&](LambdaBuilder &builder) {
			auto acc = builder.AddParameter(Identifier("acc"), LogicalType::INTEGER);
			auto x = builder.AddParameter(Identifier("x"), LogicalType::INTEGER);
			auto c = builder.AddCapture(test.Column(C_COLUMN));
			return test.Call("+", test.Call("*", std::move(acc), std::move(c)), std::move(x));
		});
		REQUIRE(test.Execute(*test.BindList("list_reduce", test.Column(LIST_COLUMN), std::move(lambda))) == "123");
	}
	SECTION("list_reduce with an initial value and an index") {
		// list_reduce(l, lambda acc, x, i: acc + x * i, 1000::BIGINT)
		auto lambda = BoundLambdaExpression::Build([&](LambdaBuilder &builder) {
			auto acc = builder.AddParameter(Identifier("acc"), LogicalType::BIGINT);
			auto x = builder.AddParameter(Identifier("x"), LogicalType::INTEGER);
			auto i = builder.AddParameter(Identifier("i"), LogicalType::BIGINT);
			return test.Call("+", std::move(acc), test.Call("*", std::move(x), std::move(i)));
		});
		vector<unique_ptr<Expression>> children;
		children.push_back(test.Column(LIST_COLUMN));
		children.push_back(std::move(lambda));
		children.push_back(make_uniq<BoundConstantExpression>(Value::BIGINT(1000)));
		REQUIRE(test.Execute(*test.Bind("list_reduce", std::move(children))) == "1014");
	}
}

TEST_CASE("LambdaBuilder abandons the lambda if the callback returns no body", "[lambda_builder]") {
	LambdaBuilderTest test;
	auto lambda = BoundLambdaExpression::Build([&](LambdaBuilder &builder) -> unique_ptr<Expression> {
		builder.AddParameter(Identifier("x"), LogicalType::INTEGER);
		builder.AddCapture(test.Column(C_COLUMN));
		return nullptr;
	});
	REQUIRE(!lambda);
}

TEST_CASE("Functions verify the parameter types of the lambda they are bound to", "[lambda_builder]") {
	LambdaBuilderTest test;
	SECTION("the element of list_transform") {
		auto lambda = BoundLambdaExpression::Build(
		    [&](LambdaBuilder &builder) { return builder.AddParameter(Identifier("x"), LogicalType::VARCHAR); });
		REQUIRE_THROWS_WITH(test.BindList("list_transform", test.Column(LIST_COLUMN), std::move(lambda)),
		                    Catch::Contains("refers to parameter 0 as VARCHAR") && Catch::Contains("provides INTEGER"));
	}
	SECTION("the index of list_filter") {
		auto lambda = BoundLambdaExpression::Build([&](LambdaBuilder &builder) {
			builder.AddParameter(Identifier("x"), LogicalType::INTEGER);
			auto i = builder.AddParameter(Identifier("i"), LogicalType::INTEGER);
			return test.Call(">", std::move(i), make_uniq<BoundConstantExpression>(Value::INTEGER(1)));
		});
		REQUIRE_THROWS_WITH(test.BindList("list_filter", test.Column(LIST_COLUMN), std::move(lambda)),
		                    Catch::Contains("refers to parameter 1 as INTEGER") && Catch::Contains("provides BIGINT"));
	}
	SECTION("a parameter that only a lambda in the body refers to") {
		// list_transform(l, lambda x: list_transform(other, lambda y: x)), with x declared as BIGINT
		auto lambda = BoundLambdaExpression::Build([&](LambdaBuilder &outer) {
			auto x = outer.AddParameter(Identifier("x"), LogicalType::BIGINT);
			auto inner_lambda = BoundLambdaExpression::Build([&](LambdaBuilder &inner) {
				inner.AddParameter(Identifier("y"), LogicalType::INTEGER);
				return inner.AddCapture(std::move(x));
			});
			return test.BindList("list_transform", outer.AddCapture(test.Column(OTHER_LIST_COLUMN)),
			                     std::move(inner_lambda));
		});
		REQUIRE_THROWS_WITH(test.BindList("list_transform", test.Column(LIST_COLUMN), std::move(lambda)),
		                    Catch::Contains("refers to parameter 0 as BIGINT") && Catch::Contains("provides INTEGER"));
	}
	SECTION("an argument of invoke") {
		auto lambda = BoundLambdaExpression::Build([&](LambdaBuilder &builder) {
			auto a = builder.AddParameter(Identifier("a"), LogicalType::INTEGER);
			auto b = builder.AddParameter(Identifier("b"), LogicalType::BIGINT);
			return test.Call("+", std::move(a), std::move(b));
		});
		vector<unique_ptr<Expression>> children;
		children.push_back(std::move(lambda));
		children.push_back(test.Column(C_COLUMN));
		children.push_back(test.Column(D_COLUMN));
		REQUIRE_THROWS_WITH(test.Bind("invoke", std::move(children)),
		                    Catch::Contains("refers to parameter 1 as BIGINT") && Catch::Contains("provides INTEGER"));
	}
	SECTION("the accumulator of list_reduce") {
		// the body returns an INTEGER, which is the type of the accumulator
		auto lambda = BoundLambdaExpression::Build([&](LambdaBuilder &builder) {
			auto acc = builder.AddParameter(Identifier("acc"), LogicalType::SMALLINT);
			auto x = builder.AddParameter(Identifier("x"), LogicalType::INTEGER);
			return test.Call("+", std::move(acc), std::move(x));
		});
		REQUIRE_THROWS_WITH(test.BindList("list_reduce", test.Column(LIST_COLUMN), std::move(lambda)),
		                    Catch::Contains("refers to parameter 0 as SMALLINT") &&
		                        Catch::Contains("provides INTEGER"));
	}
	SECTION("more parameters than the function provides") {
		auto lambda = BoundLambdaExpression::Build([&](LambdaBuilder &builder) {
			auto x = builder.AddParameter(Identifier("x"), LogicalType::INTEGER);
			builder.AddParameter(Identifier("i"), LogicalType::BIGINT);
			builder.AddParameter(Identifier("j"), LogicalType::BIGINT);
			return x;
		});
		REQUIRE_THROWS_WITH(test.BindList("list_transform", test.Column(LIST_COLUMN), std::move(lambda)),
		                    Catch::Contains("A lambda with 3 parameters"));
	}
}

TEST_CASE("A lambda is instantiated with arguments for its parameters", "[lambda_builder]") {
	LambdaBuilderTest test;
	// lambda a, b: list_transform(other, lambda y: y + a) || [a - b + d]
	auto build_lambda = [&]() {
		return BoundLambdaExpression::Build([&](LambdaBuilder &builder) {
			auto a = builder.AddParameter(Identifier("a"), LogicalType::INTEGER);
			auto b = builder.AddParameter(Identifier("b"), LogicalType::INTEGER);
			auto d = builder.AddCapture(test.Column(D_COLUMN));
			auto inner_lambda = BoundLambdaExpression::Build([&](LambdaBuilder &inner) {
				auto y = inner.AddParameter(Identifier("y"), LogicalType::INTEGER);
				return test.Call("+", std::move(y), inner.AddCapture(a->Copy()));
			});
			auto list = test.BindList("list_transform", builder.AddCapture(test.Column(OTHER_LIST_COLUMN)),
			                          std::move(inner_lambda));
			vector<unique_ptr<Expression>> values;
			values.push_back(test.Call("+", test.Call("-", std::move(a), std::move(b)), std::move(d)));
			return test.Call("list_concat", std::move(list), test.Bind("list_value", std::move(values)));
		});
	};
	auto lambda = build_lambda();
	REQUIRE(lambda->Captures().size() == 2);
	REQUIRE(HasFreeLambdaRef(*lambda->LambdaExpr()));

	auto c_plus_d = test.Call("+", test.Column(C_COLUMN), test.Column(D_COLUMN));
	BoundConstantExpression seven(Value::INTEGER(7));
	SECTION("the result has no reference to the lambda, and gives the result of invoke") {
		auto body = lambda->Instantiate({*c_plus_d, seven});
		REQUIRE(!HasFreeLambdaRef(*body));
		REQUIRE(test.Execute(*body) == "[120, 130, 203]");
		// the lambda is as it was
		REQUIRE(lambda->ParameterCount() == 2);
		REQUIRE(HasFreeLambdaRef(*lambda->LambdaExpr()));

		vector<unique_ptr<Expression>> children;
		children.push_back(std::move(lambda));
		children.push_back(std::move(c_plus_d));
		children.push_back(seven.Copy());
		REQUIRE(test.Execute(*test.Bind("invoke", std::move(children))) == "[120, 130, 203]");
	}
	SECTION("the lambda in the body captures the argument") {
		auto body = lambda->Instantiate({*c_plus_d, seven});
		auto &list_transform = body->Cast<BoundFunctionExpression>().GetChildren()[0];
		auto &inner_lambda = list_transform->Cast<BoundFunctionExpression>().GetChildren()[1];
		auto &captures = inner_lambda->Cast<BoundLambdaExpression>().Captures();
		REQUIRE(captures.size() == 1);
		REQUIRE(Expression::Equals(*captures[0], *c_plus_d));
	}
	SECTION("the number and the types of the arguments have to match") {
		REQUIRE_THROWS_WITH(lambda->Instantiate({seven}), Catch::Contains("is instantiated with 1 arguments"));
		BoundConstantExpression text(Value("7"));
		REQUIRE_THROWS_WITH(lambda->Instantiate({*c_plus_d, text}),
		                    Catch::Contains("refers to parameter 1 as INTEGER"));
	}
}

TEST_CASE("The rewriter inlines an invoke, unless that changes how often a capture is evaluated", "[lambda_builder]") {
	LambdaBuilderTest test;
	// invoke(lambda a: capture + a, c), or invoke(lambda a: capture + (capture + a), c)
	auto build_invoke = [&](unique_ptr<Expression> captured, bool use_twice) {
		auto lambda = BoundLambdaExpression::Build([&](LambdaBuilder &builder) {
			auto a = builder.AddParameter(Identifier("a"), LogicalType::INTEGER);
			auto capture = builder.AddCapture(std::move(captured));
			auto capture_copy = capture->Copy();
			auto result = test.Call("+", std::move(capture), std::move(a));
			if (use_twice) {
				result = test.Call("+", std::move(capture_copy), std::move(result));
			}
			return result;
		});
		vector<unique_ptr<Expression>> children;
		children.push_back(std::move(lambda));
		children.push_back(test.Column(C_COLUMN));
		return unique_ptr<Expression>(test.Bind("invoke", std::move(children)));
	};
	auto is_invoke = [](const Expression &expr) {
		return expr.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION &&
		       expr.Cast<BoundFunctionExpression>().Function().GetName().GetIdentifierName() == "invoke";
	};
	auto product = [&]() {
		return test.Call("*", test.Column(C_COLUMN), test.Column(D_COLUMN));
	};
	SECTION("a capture that is used once") {
		auto rewritten = Rewrite(test.context, build_invoke(product(), false));
		REQUIRE(!is_invoke(*rewritten));
		REQUIRE(!HasFreeLambdaRef(*rewritten));
		REQUIRE(test.Execute(*rewritten) == "1010");
	}
	SECTION("a column that is used twice") {
		auto rewritten = Rewrite(test.context, build_invoke(test.Column(D_COLUMN), true));
		REQUIRE(!is_invoke(*rewritten));
		REQUIRE(!HasFreeLambdaRef(*rewritten));
		REQUIRE(test.Execute(*rewritten) == "210");
	}
	SECTION("a computed capture that is used twice stays in the invoke") {
		auto rewritten = Rewrite(test.context, build_invoke(product(), true));
		REQUIRE(is_invoke(*rewritten));
		REQUIRE(test.Execute(*rewritten) == "2010");
	}
	SECTION("a volatile capture stays in the invoke") {
		auto random = BoundCastExpression::AddCastToType(test.context, test.Bind("random", {}), LogicalType::INTEGER);
		REQUIRE(random->IsVolatile());
		auto rewritten = Rewrite(test.context, build_invoke(std::move(random), false));
		REQUIRE(is_invoke(*rewritten));
		auto result = test.Execute(*rewritten);
		REQUIRE((result == "10" || result == "11"));
	}
}

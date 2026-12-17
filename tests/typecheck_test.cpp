#include "lexer.hpp"
#include "parser.hpp"
#include "typecheck.hpp"

#include <gtest/gtest.h>

#include <algorithm>

namespace bminor {
namespace {

struct Analysis {
    SourceFile source;
    std::vector<Diagnostic> diagnostics;
    std::vector<Token> tokens = tokenize(source, diagnostics);
    Program program = parse(tokens, diagnostics);
    SymbolTable symbols = resolveNames(program, diagnostics);

    explicit Analysis(std::string text) : source{"test.bminor", std::move(text)} {
        checkTypes(program, symbols, diagnostics, tokens);
        sortByLocation(diagnostics);
    }

    std::vector<int> errorLines() const {
        std::vector<int> lines;
        for (const Diagnostic& diagnostic : diagnostics) {
            if (diagnostic.severity == Severity::Error) {
                lines.push_back(diagnostic.location.line);
            }
        }
        return lines;
    }
};

TEST(TypeCheck, AnnotatesExpressionsAndInfersVariableTypes) {
    const Analysis analysis(R"(number: auto = -(1 + 3);
values: array [2] integer = {4, 5};
matrix: array [1] array [2] integer = {{1, 2}};
first: function integer (items: array [] integer) = {
    return items[0];
}
main: function integer () = {
    total: auto = first(values);
    for (; total < 8; total++) {
        if (!(total == 6) && "a" != "b") total = total + matrix[0][1];
    }
    while (total < 9) total++;
    print total, 'x', true;
    return total;
}
)");
    EXPECT_TRUE(analysis.errorLines().empty());

    ASSERT_FALSE(analysis.program.declarations.empty());
    const auto* declaration = dynamic_cast<const VarDecl*>(analysis.program.declarations[0].get());
    ASSERT_NE(declaration, nullptr);
    EXPECT_EQ(declaration->declaredType->kind, Type::Kind::Auto);
    const auto* unary = dynamic_cast<const UnaryExpr*>(declaration->initializer.get());
    ASSERT_NE(unary, nullptr);
    ASSERT_TRUE(unary->type);
    EXPECT_EQ(unary->type->kind, Type::Kind::Integer);
    const auto* binary = dynamic_cast<const BinaryExpr*>(unary->operand.get());
    ASSERT_NE(binary, nullptr);
    ASSERT_TRUE(binary->type);
    EXPECT_EQ(binary->type->kind, Type::Kind::Integer);
    ASSERT_TRUE(binary->left->type);
    ASSERT_TRUE(binary->right->type);
    EXPECT_EQ(binary->left->type->kind, Type::Kind::Integer);
    EXPECT_EQ(binary->right->type->kind, Type::Kind::Integer);

    const Symbol* total = analysis.symbols.symbolAt(analysis.source.text.find("total:"));
    ASSERT_NE(total, nullptr);
    ASSERT_TRUE(total->effectiveType());
    EXPECT_EQ(total->effectiveType()->kind, Type::Kind::Integer);
}

TEST(TypeCheck, RejectsImplicitConversionsAndInapplicableOperators) {
    const Analysis analysis(R"(numbers: array [2] integer = {1, 2};
main: function integer () = {
    value: integer = 0;
    value = 'a';
    print true + false;
    print 1 && 2;
    print 'a' < 'b';
    print 1 == true;
    print numbers == numbers;
    print 'a' == 'b', true != false, "a" == "b", 1 <= 2;
    return false;
}
)");
    EXPECT_EQ(analysis.errorLines(), (std::vector<int>{4, 5, 6, 7, 8, 9, 11}));
}

TEST(TypeCheck, ChecksCallsArrayIndicesAndControlConditions) {
    const Analysis analysis(R"(emit: function void (letter: char);
main: function integer () = {
    items: array [1] integer = {1};
    emit('a', 'b');
    emit(65);
    items[true] = 1;
    items[0] = 'a';
    if (1) print items[0];
    while ('a') print items[0];
    for (; "a";) print items[0];
    items(0);
    return items[0];
}
)");
    EXPECT_EQ(analysis.errorLines(), (std::vector<int>{4, 5, 6, 7, 8, 9, 10, 11}));
}

TEST(TypeCheck, ChecksDeclarationInitializersAndReturnValues) {
    const Analysis analysis(R"(invalid: void;
count: auto;
numbers: array [2] integer = {1, true};
size: array [1] integer = {1, 2};
noValue: function integer () = { return; }
hasValue: function void () = { return 1; }
)");
    const auto errors = analysis.errorLines();
    for (int line = 1; line <= 6; ++line) {
        EXPECT_NE(std::find(errors.begin(), errors.end(), line), errors.end()) << line;
    }
}

TEST(TypeCheck, RequiresConstantGlobalInitializers) {
    const Analysis analysis(R"(make: function integer () = { return 7; }
base: integer = (2 + 3) * -4;
valid: array [2] integer = {1 + 2, 3};
called: integer = make();
copied: auto = base;
nested: array [1] array [2] integer = {{1, make()}};
main: function integer () = {
    local: integer = make() + base;
    return local + valid[0] + called + copied + nested[0][0];
}
)");
    EXPECT_EQ(analysis.errorLines(), (std::vector<int>{4, 5, 6}));
    for (const Diagnostic& diagnostic : analysis.diagnostics) {
        if (diagnostic.severity == Severity::Error) {
            EXPECT_NE(diagnostic.message.find("must be constant"), std::string::npos);
        }
    }
}

TEST(TypeCheck, ReportsTheFullSpanOfAnInvalidExpression) {
    const Analysis analysis(R"(consume: function void (flag: boolean);
main: function integer () = {
    consume((12 +
             345));
    return 12 < 345;
}
)");
    ASSERT_EQ(analysis.diagnostics.size(), 2u);
    const auto& argument = analysis.diagnostics[0];
    const auto& returnValue = analysis.diagnostics[1];
    EXPECT_EQ(argument.location.line, 3);
    EXPECT_EQ(argument.location.column, 13);
    EXPECT_EQ(analysis.source.text.substr(argument.location.offset, argument.length),
              "(12 +\n             345)");
    EXPECT_EQ(returnValue.location.line, 5);
    EXPECT_EQ(returnValue.location.column, 12);
    EXPECT_EQ(analysis.source.text.substr(returnValue.location.offset, returnValue.length),
              "12 < 345");
}

TEST(TypeCheck, DoesNotRepeatQuotedLiteralErrors) {
    const Analysis analysis(R"(letter: char = 'ab';
message: string = "unfinished
main: function integer () = {
    print letter, message;
    return false;
}
)");
    EXPECT_EQ(analysis.errorLines(), (std::vector<int>{1, 2, 5}));
    ASSERT_EQ(analysis.diagnostics.size(), 3u);
    EXPECT_EQ(analysis.diagnostics[0].length, 4u);
    EXPECT_NE(analysis.diagnostics[0].message.find("character literal"), std::string::npos);
    EXPECT_NE(analysis.diagnostics[1].message.find("unterminated string"), std::string::npos);
    EXPECT_NE(analysis.diagnostics[2].message.find("return value"), std::string::npos);
}

TEST(TypeCheck, DoesNotRepeatLexicalErrorsForMissingOperands) {
    const Analysis analysis(R"(x: integer = @;
identity: function integer (value: integer) = { return value; }
main: function integer () = {
    print x + @;
    print identity(@);
    return @;
}
)");
    EXPECT_EQ(analysis.errorLines(), (std::vector<int>{1, 4, 5, 6}));
    ASSERT_EQ(analysis.diagnostics.size(), 4u);
    for (const Diagnostic& diagnostic : analysis.diagnostics) {
        EXPECT_EQ(diagnostic.message, "unexpected character '@'");
        EXPECT_EQ(diagnostic.length, 1u);
    }
    ASSERT_FALSE(analysis.program.declarations.empty());
    const auto* global = dynamic_cast<const VarDecl*>(analysis.program.declarations.front().get());
    ASSERT_NE(global, nullptr);
    EXPECT_TRUE(global->hasInvalidInitializer);
}

TEST(TypeCheck, PreservesDeclarationsWithInvalidOperandsBeforeOperators) {
    for (const char* initializer : {"@ + 1", "@ - 1", "@ * 1", "1 + @ * 2", "(@ ^ 1)", "@ == 1",
                                    "@ && true", "@[0]", "@(1)", "@++", "@ = 1"}) {
        SCOPED_TRACE(initializer);
        const Analysis analysis("x: integer = " + std::string(initializer) +
                                ";\nmain: function integer () = { return x; }");
        ASSERT_EQ(analysis.diagnostics.size(), 1u);
        EXPECT_EQ(analysis.diagnostics.front().message, "unexpected character '@'");
        ASSERT_FALSE(analysis.program.declarations.empty());
        const auto* declaration =
            dynamic_cast<const VarDecl*>(analysis.program.declarations.front().get());
        ASSERT_NE(declaration, nullptr);
        EXPECT_TRUE(declaration->hasInvalidInitializer);
        const Symbol* x = analysis.symbols.symbolAt(0);
        ASSERT_NE(x, nullptr);
        EXPECT_EQ(analysis.symbols.symbolAt(analysis.source.text.rfind('x')), x);
    }
}

TEST(TypeCheck, ResolvesOtherOperandsAfterAnInvalidOperand) {
    const Analysis analysis(R"(x: integer = @ + missing;
main: function integer () = { return x; }
)");
    ASSERT_EQ(analysis.diagnostics.size(), 2u);
    EXPECT_EQ(analysis.diagnostics[0].message, "unexpected character '@'");
    EXPECT_EQ(analysis.diagnostics[1].message, "undefined symbol 'missing'");
}

TEST(TypeCheck, PreservesDeclarationsWithInvalidInfixOperators) {
    struct Case {
        const char* initializer;
        const char* invalidCharacter;
    };
    for (const auto& sample :
         {Case{"true & false", "&"}, Case{"true | false", "|"}, Case{"true & !false", "&"},
          Case{"true | -1", "|"}, Case{"true | false && true", "|"}, Case{"true &", "&"},
          Case{"true |", "|"}, Case{"true @ false", "@"}}) {
        SCOPED_TRACE(sample.initializer);
        const Analysis analysis("flag: boolean = " + std::string(sample.initializer) +
                                ";\nmain: function boolean () = { return flag; }");
        ASSERT_EQ(analysis.diagnostics.size(), 1u);
        EXPECT_EQ(analysis.diagnostics.front().message,
                  "unexpected character '" + std::string(sample.invalidCharacter) + "'");
        EXPECT_EQ(analysis.diagnostics.front().length, 1u);
        ASSERT_FALSE(analysis.program.declarations.empty());
        const auto* declaration =
            dynamic_cast<const VarDecl*>(analysis.program.declarations.front().get());
        ASSERT_NE(declaration, nullptr);
        EXPECT_TRUE(declaration->hasInvalidInitializer);
        const Symbol* flag = analysis.symbols.symbolAt(0);
        ASSERT_NE(flag, nullptr);
        EXPECT_EQ(analysis.symbols.symbolAt(analysis.source.text.rfind("flag")), flag);
    }
}

TEST(TypeCheck, ChecksBothOperandsOfAnInvalidOperatorForIndependentErrors) {
    const Analysis analysis(R"(flag: boolean = left & right;
main: function boolean () = { return flag; }
)");
    ASSERT_EQ(analysis.diagnostics.size(), 3u);
    EXPECT_EQ(analysis.diagnostics[0].message, "undefined symbol 'left'");
    EXPECT_EQ(analysis.diagnostics[1].message, "unexpected character '&'");
    EXPECT_EQ(analysis.diagnostics[2].message, "undefined symbol 'right'");
}

TEST(TypeCheck, ContinuesPastStrayLogicalOperatorInPrefixPosition) {
    const Analysis analysis(R"(first: boolean = & true;
second: boolean = | !false;
main: function boolean () = { return first && second; }
)");
    ASSERT_EQ(analysis.diagnostics.size(), 2u);
    EXPECT_EQ(analysis.diagnostics[0].message, "unexpected character '&'");
    EXPECT_EQ(analysis.diagnostics[1].message, "unexpected character '|'");
}

TEST(TypeCheck, ContinuesAfterEarlierErrorsWithoutDependentTypeErrors) {
    const Analysis analysis(R"(main: function integer () = {
    broken: integer = ; @
    print missing + 1;
    local: boolean = 2;
    return 0;
}
)");
    EXPECT_EQ(analysis.errorLines(), (std::vector<int>{2, 2, 3, 4}));
    const auto missing = std::find_if(
        analysis.diagnostics.begin(), analysis.diagnostics.end(), [](const Diagnostic& diagnostic) {
            return diagnostic.message.find("undefined symbol") != std::string::npos;
        });
    ASSERT_NE(missing, analysis.diagnostics.end());
    EXPECT_EQ(missing->location.file, "test.bminor");
    EXPECT_EQ(missing->location.column, 11);
    EXPECT_EQ(missing->length, 7u);

    const auto mismatch = std::find_if(
        analysis.diagnostics.begin(), analysis.diagnostics.end(), [](const Diagnostic& diagnostic) {
            return diagnostic.location.line == 4 && diagnostic.severity == Severity::Error;
        });
    ASSERT_NE(mismatch, analysis.diagnostics.end());
    EXPECT_EQ(mismatch->location.file, "test.bminor");
    EXPECT_EQ(mismatch->location.column, 22);
    EXPECT_EQ(mismatch->length, 1u);
}

TEST(TypeCheck, UsesValidSignatureAfterAnOutOfRangePrototypeExtent) {
    const Analysis analysis(R"(f: function integer (a: array [9999999999999999999999] integer);
f: function integer (a: array [2] integer) = { return a[0]; }
main: function integer () = {
    items: array [1] integer = {1};
    return f(items);
}
)");
    EXPECT_EQ(analysis.errorLines(), (std::vector<int>{1, 5}));
    const Symbol* function = analysis.symbols.symbolAt(0);
    ASSERT_NE(function, nullptr);
    ASSERT_TRUE(function->signature);
    EXPECT_EQ(function->signature->parameterTypes.front()->size, 2);
}

} // namespace
} // namespace bminor

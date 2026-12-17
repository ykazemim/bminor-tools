#include "lexer.hpp"
#include "parser.hpp"
#include "symbols.hpp"

#include <gtest/gtest.h>

#include <sstream>

namespace bminor {
namespace {

struct Analysis {
    SourceFile source;
    std::vector<Diagnostic> diagnostics;
    Program program = parse(tokenize(source, diagnostics), diagnostics);
    SymbolTable table = resolveNames(program, diagnostics);

    explicit Analysis(std::string text) : source{"test.bminor", std::move(text)} {
        sortByLocation(diagnostics);
    }

    const Symbol* symbolAt(std::string_view text) const {
        return table.symbolAt(source.text.find(text));
    }

    std::vector<std::string> messages(Severity severity) const {
        std::vector<std::string> messages;
        for (const Diagnostic& diagnostic : diagnostics) {
            if (diagnostic.severity == severity) {
                messages.push_back(diagnostic.message);
            }
        }
        return messages;
    }
};

TEST(Symbols, ResolvesNestedScopesAndListsOnlyVisibleNames) {
    const Analysis analysis(R"(value: integer = 1;
main: function integer (arg: integer) = {
    print value;
    {
        print value, arg;
        value: boolean = true;
        print value, arg;
        later: char = 'a';
        print later;
    }
    return value;
}
)");
    const auto& table = analysis.table;
    const Symbol* global = analysis.symbolAt("value: integer");
    const Symbol* local = analysis.symbolAt("value: boolean");
    const Symbol* parameter = analysis.symbolAt("arg: integer");
    ASSERT_NE(global, nullptr);
    ASSERT_NE(local, nullptr);
    ASSERT_NE(parameter, nullptr);
    EXPECT_EQ(parameter->kind, SymbolKind::Parameter);
    EXPECT_TRUE(parameter->isInitialized);
    EXPECT_EQ(table.scopes()[local->scope].parent, parameter->scope);
    ASSERT_EQ(global->references.size(), 3u);
    ASSERT_EQ(local->references.size(), 1u);
    ASSERT_EQ(parameter->references.size(), 2u);
    const auto beforeShadow = global->references[1].offset;
    const auto afterShadow = local->references[0].offset;
    EXPECT_EQ(table.lookup("value", beforeShadow), global);
    EXPECT_EQ(table.lookup("value", afterShadow), local);
    EXPECT_EQ(table.symbolAt(afterShadow + 2), local);
    EXPECT_EQ(table.lookup("value", global->references.back().offset), global);
    EXPECT_EQ(table.lookup("arg", analysis.source.text.size()), nullptr);
    EXPECT_EQ(table.lookup("later", global->references.back().offset), nullptr);
    const auto visible = table.visibleSymbols(afterShadow);
    EXPECT_EQ(visible, (std::vector<const Symbol*>{local, parameter, analysis.symbolAt("main:")}));
    EXPECT_EQ(analysis.messages(Severity::Warning),
              (std::vector<std::string>{"'value' shadows an outer declaration"}));
    EXPECT_TRUE(analysis.messages(Severity::Error).empty());
}

TEST(Symbols, LinksPrototypesDefinitionsAndRecursiveCalls) {
    const Analysis analysis(R"(compute: function integer (values: array [] integer);
external: function integer ();
main: function integer () = {
    data: array [1] integer;
    return compute(data) + external();
}
compute: function integer (items: array [] integer) = {
    return compute(items);
}
compute: function integer (anotherName: array [] integer);
)");
    ASSERT_TRUE(analysis.diagnostics.empty());
    const Symbol* function = analysis.symbolAt("compute:");
    ASSERT_NE(function, nullptr);
    ASSERT_TRUE(function->signature);
    ASSERT_TRUE(function->definition);
    ASSERT_EQ(function->signature->parameterTypes.size(), 1u);
    EXPECT_EQ(function->signature->parameterTypes[0]->kind, Type::Kind::Array);
    EXPECT_EQ(function->signature->returnType->kind, Type::Kind::Integer);
    ASSERT_EQ(function->declarations.size(), 3u);
    EXPECT_EQ(function->definition->line, 7);
    EXPECT_EQ(function->references.size(), 2u);
    EXPECT_EQ(analysis.symbolAt("compute(items)"), function);
    EXPECT_FALSE(analysis.symbolAt("external:")->definition);
}

TEST(Symbols, RejectsReferencesBeforeTheirFirstDeclaration) {
    const Analysis analysis(R"(main: function integer () = {
    print lateGlobal, local;
    local: integer = 1;
    print local;
    return later();
}
lateGlobal: integer = 1;
later: function integer ();
later: function integer () = { return lateGlobal; }
)");
    EXPECT_EQ(analysis.messages(Severity::Error),
              (std::vector<std::string>{"undefined symbol 'lateGlobal'", "undefined symbol 'local'",
                                        "undefined symbol 'later'"}));
    EXPECT_EQ(analysis.table.lookup("later", analysis.source.text.find("return later")), nullptr);
    EXPECT_EQ(analysis.symbolAt("later()"), nullptr);
    ASSERT_EQ(analysis.symbolAt("lateGlobal:")->references.size(), 1u);
}

TEST(Symbols, ReportsDuplicateAndConflictingDeclarationsAndKeepsResolving) {
    const Analysis analysis(R"(f: function integer (n: integer);
f: function integer (n: boolean);
f: function integer (n: integer) = { return n; }
f: function integer (n: integer) = { return n; }
f: integer = 3;
main: function integer (arg: integer, arg: integer) = {
    arg: integer = 1;
    nested: function integer ();
    if (true) hidden: integer = 0;
    missingName;
    return f(arg);
}
)");
    EXPECT_EQ(analysis.messages(Severity::Error),
              (std::vector<std::string>{
                  "conflicting declaration of function 'f'", "duplicate definition of function 'f'",
                  "duplicate declaration of 'f'", "duplicate declaration of 'arg'",
                  "duplicate declaration of 'arg'", "function declarations must be at global scope",
                  "declarations in control statements require a block",
                  "undefined symbol 'missingName'"}));
    EXPECT_EQ(analysis.symbolAt("f(arg)"), analysis.symbolAt("f:"));
    ASSERT_EQ(analysis.diagnostics.back().length, 11u);
}

TEST(Symbols, TracksReadsWritesAndDefiniteInitialization) {
    const Analysis analysis(R"(main: function integer (flag: boolean) = {
    writeOnly: integer;
    writeOnly = 2;
    self: integer = self;
    maybe: integer;
    if (flag) maybe = 1;
    print maybe;
    either: integer;
    if (flag) either = 1; else either = 2;
    print either;
    loop: integer;
    while (flag) loop = 3;
    print loop;
    for (loop = 1; flag; loop++) print loop;
    print loop;
    afterReturn: integer;
    if (flag) return 0; else afterReturn = 1;
    return afterReturn;
}
)");
    EXPECT_EQ(analysis.messages(Severity::Warning),
              (std::vector<std::string>{"'self' may be used before initialization",
                                        "'maybe' may be used before initialization",
                                        "'loop' may be used before initialization"}));
    EXPECT_EQ(analysis.messages(Severity::Info),
              (std::vector<std::string>{"unused variable 'writeOnly'"}));
    EXPECT_TRUE(analysis.messages(Severity::Error).empty());
    const Symbol* assigned = analysis.symbolAt("writeOnly:");
    ASSERT_NE(assigned, nullptr);
    EXPECT_TRUE(assigned->isInitialized);
    EXPECT_FALSE(assigned->isUsed);
    EXPECT_EQ(assigned->references.size(), 1u);
}

TEST(Symbols, TracksShortCircuitPathsAndLoopExecutionOrder) {
    const Analysis analysis(R"(main: function integer (flag: boolean) = {
    selected: boolean;
    if (flag && (selected = true)) print selected;
    print selected;
    step: integer;
    for (; flag; step++) step = 1;
    print step;
    fromCondition: boolean;
    while (fromCondition = flag) {}
    print fromCondition;
    return 0;
}
)");
    EXPECT_EQ(analysis.messages(Severity::Warning),
              (std::vector<std::string>{"'selected' may be used before initialization",
                                        "'step' may be used before initialization"}));
    EXPECT_TRUE(analysis.messages(Severity::Error).empty());
}

TEST(Symbols, DoesNotCountUnreachableAssignmentsAsInitialization) {
    const Analysis analysis(R"(main: function integer () = {
    x: integer;
    print x;
    if (false) x = 1;
    return 0;
}
)");
    const Symbol* x = analysis.symbolAt("x:");
    ASSERT_NE(x, nullptr);
    EXPECT_FALSE(x->isInitialized);
    EXPECT_EQ(x->references.size(), 2u);
    EXPECT_EQ(analysis.messages(Severity::Warning),
              (std::vector<std::string>{"'x' may be used before initialization"}));
}

TEST(Symbols, ResolvesReferencesAfterMalformedInitializer) {
    const Analysis analysis(R"(main: function integer () = {
    x: integer = ;
    print x, missing;
    return 0;
}
)");
    const Symbol* x = analysis.symbolAt("x:");
    EXPECT_EQ(
        analysis.messages(Severity::Error),
        (std::vector<std::string>{"expected expression, got ';'", "undefined symbol 'missing'"}));
    EXPECT_TRUE(analysis.messages(Severity::Warning).empty());
    ASSERT_NE(x, nullptr);
    EXPECT_FALSE(x->isInitialized);
    EXPECT_EQ(analysis.symbolAt("x, missing"), x);
}

TEST(Symbols, KeepsWorkingAfterLexerAndParserErrors) {
    const Analysis analysis(R"(main: function integer () = {
    @;
    broken: integer = ;
    keep: integer = 1;
    print keep, broken, missing;
)");
    ASSERT_EQ(analysis.diagnostics.size(), 4u);
    EXPECT_EQ(analysis.messages(Severity::Error),
              (std::vector<std::string>{"unexpected character '@'", "expected expression, got ';'",
                                        "undefined symbol 'missing'",
                                        "expected '}' at end of block, got end of file"}));
    EXPECT_EQ(analysis.diagnostics.front().length, 1u);
    EXPECT_EQ(analysis.diagnostics.back().length, 0u);
    const auto eof = analysis.source.text.size();
    EXPECT_NE(analysis.table.lookup("keep", eof), nullptr);
    EXPECT_EQ(analysis.table.lookup("missing", eof), nullptr);
    EXPECT_EQ(analysis.symbolAt("keep:")->references.size(), 1u);
}

TEST(Diagnostics, WritesAllFieldsAndEscapesJsonStrings) {
    std::ostringstream out;
    writeDiagnosticsJson(out, {{{"a\"b.bminor", 2, 3, 4}, "a\\b\nc\t", Severity::Warning, 5}});
    EXPECT_EQ(out.str(), "[\n  {\"severity\":\"warning\",\"message\":\"a\\\\b\\u000ac\\u0009\","
                         "\"file\":\"a\\\"b.bminor\",\"line\":2,\"column\":3,\"length\":5}\n]\n");
}

} // namespace
} // namespace bminor

#include "intellisense.hpp"
#include "lexer.hpp"
#include "parser.hpp"
#include "typecheck.hpp"

#include <gtest/gtest.h>

#include <algorithm>

namespace bminor {
namespace {

struct Analysis {
    std::size_t cursor;
    SourceFile source;
    std::vector<Diagnostic> diagnostics;
    std::vector<Token> tokens = tokenize(source, diagnostics);
    Program program = parse(tokens, diagnostics);
    SymbolTable symbols = resolveNames(program, diagnostics);

    explicit Analysis(std::string markedText)
        : cursor(markedText.find('|')), source{"test.bminor", markedText.erase(cursor, 1)} {
        checkTypes(program, symbols, diagnostics, tokens);
    }

    std::vector<CompletionItem> suggestions() const { return complete(tokens, symbols, cursor); }
    const Symbol* hoveredSymbol() const { return hover(tokens, symbols, cursor); }
};

TEST(IntelliSense, CompletesVisibleNamesFromPartialCode) {
    const Analysis analysis(R"(itemGlobal: integer = 1;
itemShared: char = 'b';
main: function integer (itemArgument: integer) = {
    {
        itemSibling: integer = 1;
    }
    itemOuter: auto = true;
    {
        itemGlobal: boolean = false;
        ite|
        itemLater: integer = 2;
    }
    return itemArgument;
}
)");
    const auto items = analysis.suggestions();
    std::vector<std::string> names;
    for (const auto& item : items) {
        names.push_back(item.name);
    }
    std::sort(names.begin(), names.end());
    EXPECT_EQ(names,
              (std::vector<std::string>{"itemArgument", "itemGlobal", "itemOuter", "itemShared"}));

    const auto shadow = std::find_if(items.begin(), items.end(), [](const CompletionItem& item) {
        return item.name == "itemGlobal";
    });
    ASSERT_NE(shadow, items.end());
    EXPECT_EQ(shadow->kind, "variable");
    EXPECT_EQ(shadow->type, "boolean");

    const auto inferred = std::find_if(items.begin(), items.end(), [](const CompletionItem& item) {
        return item.name == "itemOuter";
    });
    ASSERT_NE(inferred, items.end());
    EXPECT_EQ(inferred->type, "boolean");
}

TEST(IntelliSense, ListsVariablesParametersAndFunctionsWithoutAPrefix) {
    const Analysis analysis(R"(global: integer = 1;
helper: function void ();
main: function integer (arg: integer) = {
    local: integer = arg;
    |
    return local;
}
)");
    const auto items = analysis.suggestions();
    std::vector<std::string> names;
    for (const auto& item : items) {
        names.push_back(item.name);
    }
    std::sort(names.begin(), names.end());
    EXPECT_EQ(names, (std::vector<std::string>{"arg", "global", "helper", "local", "main"}));
}

TEST(IntelliSense, RetainsLocalDeclarationsWhenDelimitersAreMissing) {
    const Analysis analysis(R"(main: function integer (value: integer = {
    result: integer = value
    res|
}
)");
    const auto items = analysis.suggestions();
    ASSERT_EQ(items.size(), 1u);
    EXPECT_EQ(items.front().name, "result");
    EXPECT_EQ(items.front().type, "integer");

    const Analysis afterBody(R"(main: function integer (value: integer = { return value; }
helper: fun|
)");
    const auto topLevelItems = afterBody.suggestions();
    ASSERT_EQ(topLevelItems.size(), 1u);
    EXPECT_EQ(topLevelItems.front().name, "function");
}

TEST(IntelliSense, CompletesLocalsAfterMissingFunctionBodyEquals) {
    const Analysis analysis(R"(main: function integer (value: integer) {
    result: integer = value;
    res|
}
)");
    const auto items = analysis.suggestions();
    ASSERT_EQ(items.size(), 1u);
    EXPECT_EQ(items.front().name, "result");
    EXPECT_EQ(items.front().type, "integer");
    EXPECT_EQ(std::count_if(analysis.diagnostics.begin(), analysis.diagnostics.end(),
                            [](const Diagnostic& diagnostic) {
                                return diagnostic.message.find("'=' before function body") !=
                                       std::string::npos;
                            }),
              1);
}

TEST(IntelliSense, RanksTheExpectedArgumentTypeAfterANestedCall) {
    const Analysis analysis(R"(choose: function integer (index: integer, flag: boolean);
fallback: function integer (a: integer, b: integer);
main: function integer () = {
    sampleCount: integer = 1;
    sampleFlag: boolean = true;
    return choose(fallback(1, 2), sample|)");
    const auto items = analysis.suggestions();
    ASSERT_FALSE(items.empty());
    EXPECT_EQ(items.front().name, "sampleFlag");
    EXPECT_EQ(items.front().type, "boolean");
}

TEST(IntelliSense, UsesTheInnermostCallForArgumentRanking) {
    const Analysis analysis(R"(choose: function integer (index: integer, flag: boolean);
test: function boolean (letter: char);
main: function integer () = {
    candidateBoolean: boolean = true;
    candidateChar: char = 'a';
    return choose(1, test(candidate|)");
    const auto items = analysis.suggestions();
    ASSERT_FALSE(items.empty());
    EXPECT_EQ(items.front().name, "candidateChar");
}

TEST(IntelliSense, RanksArgumentsOfAGroupedCalleeAfterAControlHeader) {
    const Analysis analysis(R"(emit: function void (value: char);
main: function integer () = {
    candidateBoolean: boolean = true;
    candidateChar: char = 'a';
    if (true) (emit)(candidate|)");
    const auto items = analysis.suggestions();
    ASSERT_FALSE(items.empty());
    EXPECT_EQ(items.front().name, "candidateChar");
}

TEST(IntelliSense, SuggestsOnlyMatchingTypeNamesInTypePositions) {
    for (const char* source : {"value: bo|", "values: array [] bo|", "f: function bo|",
                               "f: function void (param: bo|"}) {
        SCOPED_TRACE(source);
        const Analysis analysis(source);
        const auto items = analysis.suggestions();
        ASSERT_EQ(items.size(), 1u);
        EXPECT_EQ(items.front().name, "boolean");
        EXPECT_EQ(items.front().kind, "type");
    }
}

TEST(IntelliSense, HoversTheBoundDeclarationInsideAnIdentifier) {
    const Analysis analysis(R"(shared: integer = 1;
main: function integer () = {
    shared: boolean = true;
    print sha|red;
    return 1;
}
)");
    const Symbol* bound = analysis.hoveredSymbol();
    ASSERT_NE(bound, nullptr);
    EXPECT_EQ(bound->name, "shared");
    EXPECT_EQ(bound->kind, SymbolKind::Variable);
    ASSERT_TRUE(bound->type);
    EXPECT_EQ(bound->type->kind, Type::Kind::Boolean);
    ASSERT_FALSE(bound->declarations.empty());
    EXPECT_EQ(bound->declarations.front().line, 3);
    EXPECT_EQ(hover(analysis.tokens, analysis.symbols, analysis.cursor + 3), nullptr);
}

TEST(IntelliSense, HoversAPrototypeAndLeavesUnresolvedNamesUnbound) {
    const Analysis analysis(R"(convert: function integer (flag: boolean);
main: function integer () = { return conv|ert(true); }
convert: function integer (flag: boolean) = { if (flag) return 1; return 0; }
)");
    const Symbol* bound = analysis.hoveredSymbol();
    ASSERT_NE(bound, nullptr);
    EXPECT_EQ(bound->kind, SymbolKind::Function);
    ASSERT_TRUE(bound->signature);
    ASSERT_EQ(bound->signature->parameterTypes.size(), 1u);
    EXPECT_EQ(bound->signature->parameterTypes.front()->kind, Type::Kind::Boolean);
    EXPECT_EQ(bound->signature->returnType->kind, Type::Kind::Integer);
    EXPECT_EQ(hover(analysis.tokens, analysis.symbols, 0), bound);

    const Analysis unresolved(R"(main: function integer () = { return la|ter; }
later: integer = 1;
)");
    EXPECT_EQ(unresolved.hoveredSymbol(), nullptr);
}

TEST(IntelliSense, HoversAnIdentifierBeforeAMissingSemicolon) {
    const Analysis analysis(R"(value: integer = 1;
main: function integer () = { return val|ue }
)");
    const Symbol* bound = analysis.hoveredSymbol();
    ASSERT_NE(bound, nullptr);
    EXPECT_EQ(bound->name, "value");
    EXPECT_EQ(bound->declarations.front().line, 1);
}

TEST(IntelliSense, ConvertsOneBasedCursorCoordinatesAcrossCrLf) {
    constexpr std::string_view text = "abc\r\ndef\r\n";
    EXPECT_EQ(cursorOffset(text, 1, 1), 0u);
    EXPECT_EQ(cursorOffset(text, 1, 4), 3u);
    EXPECT_EQ(cursorOffset(text, 2, 2), 6u);
    EXPECT_EQ(cursorOffset(text, 3, 1), text.size());
    EXPECT_EQ(cursorOffset(text, 1, 0), std::nullopt);
    EXPECT_EQ(cursorOffset(text, 2, 6), std::nullopt);
    EXPECT_EQ(cursorOffset(text, 4, 1), std::nullopt);
}

TEST(IntelliSense, CursorColumnsAgreeWithLexerForUtf8Text) {
    const SourceFile source{"test.bminor", "/* آزمایش */ name: integer;\r\n"};
    std::vector<Diagnostic> diagnostics;
    const auto tokens = tokenize(source, diagnostics);
    ASSERT_TRUE(diagnostics.empty());
    ASSERT_GE(tokens.size(), 2u);
    const Token& name = tokens[1];
    ASSERT_EQ(name.lexeme, "name");
    EXPECT_EQ(cursorOffset(source.text, name.location.line, name.location.column),
              name.location.offset);
}

TEST(IntelliSense, CursorCanReachAnIdentifierAfterAnInvalidContinuationByte) {
    const Analysis analysis("\x80|name: integer = 1;");
    EXPECT_EQ(cursorOffset(analysis.source.text, 1, 1), analysis.cursor);
    const Symbol* bound = analysis.hoveredSymbol();
    ASSERT_NE(bound, nullptr);
    EXPECT_EQ(bound->name, "name");
}

} // namespace
} // namespace bminor

#include "parser.hpp"

#include "lexer.hpp"

#include <algorithm>
#include <charconv>
#include <initializer_list>
#include <iterator>
#include <optional>
#include <string>
#include <string_view>

namespace bminor {

namespace {

struct ParseError {};

std::string describe(const Token& token) {
    return token.kind == TokenKind::EndOfFile ? "end of file" : "'" + token.lexeme + "'";
}

std::optional<Type::Kind> primitiveType(TokenKind kind) {
    switch (kind) {
    case TokenKind::KwInteger:
        return Type::Kind::Integer;
    case TokenKind::KwBoolean:
        return Type::Kind::Boolean;
    case TokenKind::KwChar:
        return Type::Kind::Char;
    case TokenKind::KwString:
        return Type::Kind::String;
    case TokenKind::KwVoid:
        return Type::Kind::Void;
    case TokenKind::KwAuto:
        return Type::Kind::Auto;
    default:
        return std::nullopt;
    }
}

bool isInvalidCharacter(const Token& token) {
    return token.kind == TokenKind::Invalid && token.literalError == Token::LiteralError::None;
}

bool isInvalidLogicalOperator(const Token& token) {
    return isInvalidCharacter(token) && (token.lexeme == "&" || token.lexeme == "|");
}

bool isStrayInvalid(const Token& token) {
    return isInvalidCharacter(token) && !isInvalidLogicalOperator(token);
}

bool startsExpression(TokenKind kind) {
    switch (kind) {
    case TokenKind::Identifier:
    case TokenKind::IntegerLiteral:
    case TokenKind::CharLiteral:
    case TokenKind::StringLiteral:
    case TokenKind::KwTrue:
    case TokenKind::KwFalse:
    case TokenKind::LeftParen:
    case TokenKind::Minus:
    case TokenKind::Bang:
        return true;
    default:
        return false;
    }
}

bool endsExpression(TokenKind kind) {
    switch (kind) {
    case TokenKind::Semicolon:
    case TokenKind::Comma:
    case TokenKind::RightParen:
    case TokenKind::RightBracket:
    case TokenKind::RightBrace:
    case TokenKind::EndOfFile:
        return true;
    default:
        return false;
    }
}

bool canFollowOperand(TokenKind kind) {
    if (isOperator(kind)) {
        return kind != TokenKind::Bang;
    }
    return kind == TokenKind::LeftParen || kind == TokenKind::LeftBracket || endsExpression(kind);
}

class Parser {
public:
    Parser(const std::vector<Token>& tokens, std::vector<Diagnostic>& diagnostics)
        : diagnostics_(diagnostics) {
        std::copy_if(tokens.begin(), tokens.end(), std::back_inserter(tokens_),
                     [](const Token& token) { return token.kind != TokenKind::Comment; });
        if (tokens_.empty() || tokens_.back().kind != TokenKind::EndOfFile) {
            tokens_.push_back({TokenKind::EndOfFile, "", {}});
        }
    }

    Program parseProgram() {
        Program program;
        while (!atEnd()) {
            try {
                program.declarations.push_back(declaration());
            } catch (const ParseError&) {
                synchronizeDeclaration();
            }
        }
        return program;
    }

private:
    using Operand = ExprPtr (Parser::*)();

    DeclPtr declaration() {
        const Token& name = expect(TokenKind::Identifier, "declaration");
        expect(TokenKind::Colon, "':' after name");
        if (match(TokenKind::KwFunction)) {
            return functionDeclaration(name);
        }
        return variableDeclaration(name);
    }

    DeclPtr functionDeclaration(const Token& name) {
        TypePtr returnType = type();
        const auto parameterBegin =
            expect(TokenKind::LeftParen, "'(' after return type").location.offset + 1;
        std::vector<Param> params;
        if (!check(TokenKind::RightParen) && !atFunctionSignatureEnd()) {
            do {
                params.push_back(parameter());
            } while (match(TokenKind::Comma));
        }
        const auto parameterEnd = peek().location.offset;
        if (atFunctionSignatureEnd()) {
            reportExpected("')' after parameters");
        } else {
            expect(TokenKind::RightParen, "')' after parameters");
        }

        std::unique_ptr<BlockStmt> body;
        if (!match(TokenKind::Semicolon)) {
            if (check(TokenKind::LeftBrace)) {
                reportExpected("'=' before function body");
            } else {
                expect(TokenKind::Assign, "'=' or ';' after function signature");
            }
            body = block();
        }
        return std::make_unique<FuncDecl>(name.location, name.lexeme, std::move(returnType),
                                          std::move(params), std::move(body), parameterBegin,
                                          parameterEnd);
    }

    bool atFunctionSignatureEnd() const {
        return check(TokenKind::Assign) || check(TokenKind::Semicolon) ||
               check(TokenKind::LeftBrace);
    }

    DeclPtr variableDeclaration(const Token& name) {
        auto variable = std::make_unique<VarDecl>(name.location, name.lexeme, type(), nullptr);
        if (match(TokenKind::Assign)) {
            const auto recoveredBeforeInitializer = recoveredExpressions_;
            try {
                variable->initializer = initializer();
                variable->hasInvalidInitializer =
                    recoveredExpressions_ != recoveredBeforeInitializer;
            } catch (const ParseError&) {
                if (!check(TokenKind::Semicolon)) {
                    throw;
                }
                variable->hasInvalidInitializer = true;
            }
        }
        expectStatementEnd("';' after declaration");
        return variable;
    }

    Param parameter() {
        const Token& name = expect(TokenKind::Identifier, "parameter name");
        expect(TokenKind::Colon, "':' after parameter name");
        TypePtr declaredType = type();
        return Param{name.lexeme, std::move(declaredType), name.location};
    }

    TypePtr type() {
        if (match(TokenKind::KwArray)) {
            expect(TokenKind::LeftBracket, "'[' after 'array'");
            std::optional<std::int64_t> size;
            bool hasInvalidSize = false;
            if (check(TokenKind::IntegerLiteral)) {
                const auto value = integerValue(advance());
                size = value.value_or(0);
                hasInvalidSize = !value;
            }
            expect(TokenKind::RightBracket, "']' after array size");
            TypePtr element = type();
            return std::make_shared<const Type>(
                Type{Type::Kind::Array, std::move(element), size, hasInvalidSize});
        }

        const std::optional<Type::Kind> kind = primitiveType(peek().kind);
        if (!kind) {
            unexpected("type");
        }
        advance();
        return std::make_shared<const Type>(Type{*kind, nullptr, std::nullopt});
    }

    ExprPtr initializer() {
        if (!match(TokenKind::LeftBrace)) {
            return expression();
        }
        const SourceLocation location = previous().location;
        std::vector<ExprPtr> elements;
        do {
            elements.push_back(initializer());
        } while (match(TokenKind::Comma));
        expect(TokenKind::RightBrace, "'}' after array elements");
        return withRange(std::make_unique<ArrayLiteral>(location, std::move(elements)), location);
    }

    StmtPtr statement() {
        switch (peek().kind) {
        case TokenKind::LeftBrace:
            return block();
        case TokenKind::KwIf:
            return ifStatement();
        case TokenKind::KwFor:
            return forStatement();
        case TokenKind::KwWhile:
            return whileStatement();
        case TokenKind::KwReturn:
            return returnStatement();
        case TokenKind::KwPrint:
            return printStatement();
        default:
            break;
        }
        if (atDeclarationStart()) {
            return std::make_unique<DeclStmt>(declaration());
        }
        return expressionStatement();
    }

    std::unique_ptr<BlockStmt> block() {
        const SourceLocation location = expect(TokenKind::LeftBrace, "'{'").location;
        std::vector<StmtPtr> statements;
        while (!check(TokenKind::RightBrace) && !atEnd()) {
            const std::size_t start = current_;
            try {
                statements.push_back(statement());
            } catch (const ParseError&) {
                synchronize();
                if (current_ == start) {
                    advance();
                }
            }
        }
        const auto endOffset = peek().location.offset;
        if (!match(TokenKind::RightBrace)) {
            report(peek(), "expected '}' at end of block, got " + describe(peek()));
        }
        return std::make_unique<BlockStmt>(location, std::move(statements), endOffset);
    }

    StmtPtr ifStatement() {
        const SourceLocation location = advance().location;
        expect(TokenKind::LeftParen, "'(' after 'if'");
        ExprPtr condition = expression();
        expect(TokenKind::RightParen, "')' after condition");
        StmtPtr thenBranch = statement();
        StmtPtr elseBranch;
        if (match(TokenKind::KwElse)) {
            elseBranch = statement();
        }
        return std::make_unique<IfStmt>(location, std::move(condition), std::move(thenBranch),
                                        std::move(elseBranch));
    }

    StmtPtr forStatement() {
        const SourceLocation location = advance().location;
        expect(TokenKind::LeftParen, "'(' after 'for'");
        ExprPtr init = optionalExpression(TokenKind::Semicolon);
        expect(TokenKind::Semicolon, "';' after loop initializer");
        ExprPtr condition = optionalExpression(TokenKind::Semicolon);
        expect(TokenKind::Semicolon, "';' after loop condition");
        ExprPtr step = optionalExpression(TokenKind::RightParen);
        expect(TokenKind::RightParen, "')' after loop step");
        StmtPtr body = statement();
        return std::make_unique<ForStmt>(location, std::move(init), std::move(condition),
                                         std::move(step), std::move(body));
    }

    StmtPtr whileStatement() {
        const SourceLocation location = advance().location;
        expect(TokenKind::LeftParen, "'(' after 'while'");
        ExprPtr condition = expression();
        expect(TokenKind::RightParen, "')' after condition");
        StmtPtr body = statement();
        return std::make_unique<WhileStmt>(location, std::move(condition), std::move(body));
    }

    StmtPtr returnStatement() {
        const SourceLocation location = advance().location;
        ExprPtr value = optionalExpression(TokenKind::Semicolon);
        expectStatementEnd("';' after return value");
        return std::make_unique<ReturnStmt>(location, std::move(value));
    }

    StmtPtr printStatement() {
        const SourceLocation location = advance().location;
        std::vector<ExprPtr> arguments;
        if (!check(TokenKind::Semicolon) || hasStrayInvalid()) {
            arguments = expressionList();
        }
        expectStatementEnd("';' after print arguments");
        return std::make_unique<PrintStmt>(location, std::move(arguments));
    }

    StmtPtr expressionStatement() {
        ExprPtr expr = expression();
        expectStatementEnd("';' after expression");
        return std::make_unique<ExprStmt>(std::move(expr));
    }

    ExprPtr optionalExpression(TokenKind terminator) {
        return check(terminator) && !hasStrayInvalid() ? nullptr : expression();
    }

    std::vector<ExprPtr> expressionList() {
        std::vector<ExprPtr> expressions;
        do {
            expressions.push_back(expression());
        } while (match(TokenKind::Comma));
        return expressions;
    }

    ExprPtr expression() { return assignment(); }

    ExprPtr assignment() {
        ExprPtr target = logicalOr();
        // A stray character between operands on the same line has no known precedence.
        while (hasStrayInvalid() && startsExpression(peek().kind) && !atDeclarationStart() &&
               previous().location.line == peek().location.line) {
            const auto location = consumeStrayInvalid();
            const auto start = target->rangeStart;
            ExprPtr right = logicalOr();
            target = withRange(std::make_unique<BinaryExpr>(TokenKind::Invalid, std::move(target),
                                                            std::move(right), location),
                               start);
        }
        if (!match(TokenKind::Assign)) {
            return target;
        }
        const Token& equals = previous();
        ExprPtr value = assignment();
        if (!isAssignable(*target) && !dynamic_cast<const InvalidExpr*>(target.get())) {
            report(equals, "invalid assignment target");
        }
        const auto start = target->rangeStart;
        return withRange(std::make_unique<AssignExpr>(std::move(target), std::move(value)), start);
    }

    ExprPtr logicalOr() { return leftAssociative(&Parser::logicalAnd, {TokenKind::OrOr}, "|"); }

    ExprPtr logicalAnd() { return leftAssociative(&Parser::comparison, {TokenKind::AndAnd}, "&"); }

    ExprPtr comparison() {
        return leftAssociative(&Parser::additive,
                               {TokenKind::Less, TokenKind::LessEqual, TokenKind::Greater,
                                TokenKind::GreaterEqual, TokenKind::Equal, TokenKind::NotEqual});
    }

    ExprPtr additive() {
        return leftAssociative(&Parser::multiplicative, {TokenKind::Plus, TokenKind::Minus});
    }

    ExprPtr multiplicative() {
        return leftAssociative(&Parser::power,
                               {TokenKind::Star, TokenKind::Slash, TokenKind::Percent});
    }

    ExprPtr power() {
        ExprPtr base = unary();
        if (!match(TokenKind::Caret)) {
            return base;
        }
        const auto location = previous().location;
        ExprPtr exponent = power();
        const auto start = base->rangeStart;
        return withRange(std::make_unique<BinaryExpr>(TokenKind::Caret, std::move(base),
                                                      std::move(exponent), location),
                         start);
    }

    ExprPtr unary() {
        if (isInvalidLogicalOperator(peek()) && startsExpression(peek(1).kind)) {
            advance();
        }
        if (atMissingOperand() || !match({TokenKind::Minus, TokenKind::Bang})) {
            return postfix();
        }
        const Token& op = previous();
        ExprPtr operand = unary();
        return withRange(std::make_unique<UnaryExpr>(op.location, op.kind, std::move(operand)),
                         op.location);
    }

    ExprPtr postfix() {
        const auto start = atMissingOperand() ? tokens_[current_].location : peek().location;
        ExprPtr expr = withRange(primary(), start);
        while (true) {
            if (match(TokenKind::LeftBracket)) {
                ExprPtr index = expression();
                expect(TokenKind::RightBracket, "']' after index");
                expr = std::make_unique<IndexExpr>(std::move(expr), std::move(index));
            } else if (match(TokenKind::LeftParen)) {
                std::vector<ExprPtr> arguments;
                if (!check(TokenKind::RightParen) || hasStrayInvalid()) {
                    arguments = expressionList();
                }
                expect(TokenKind::RightParen, "')' after arguments");
                expr = std::make_unique<CallExpr>(std::move(expr), std::move(arguments));
            } else if (match({TokenKind::PlusPlus, TokenKind::MinusMinus})) {
                const Token& op = previous();
                expr = std::make_unique<PostfixExpr>(op.kind, std::move(expr), op.location);
            } else {
                return expr;
            }
            expr = withRange(std::move(expr), start);
        }
    }

    ExprPtr primary() {
        if (atMissingOperand()) {
            // Keep the lexically invalid operand so parsing can continue with its operator.
            return std::make_unique<InvalidExpr>(consumeStrayInvalid());
        }
        const Token& token = peek();
        switch (token.kind) {
        case TokenKind::IntegerLiteral: {
            advance();
            const auto value = integerValue(token);
            return std::make_unique<IntegerLiteral>(token.location, value.value_or(0),
                                                    value.has_value());
        }
        case TokenKind::CharLiteral:
            advance();
            return std::make_unique<CharLiteral>(token.location, unescape(unquote(token)).front());
        case TokenKind::StringLiteral:
            advance();
            return std::make_unique<StringLiteral>(token.location, unescape(unquote(token)));
        case TokenKind::KwTrue:
        case TokenKind::KwFalse:
            advance();
            return std::make_unique<BooleanLiteral>(token.location,
                                                    token.kind == TokenKind::KwTrue);
        case TokenKind::Identifier:
            advance();
            return std::make_unique<Identifier>(token.location, token.lexeme);
        case TokenKind::Invalid:
            if (isInvalidCharacter(token)) {
                ++recoveredExpressions_;
            }
            advance();
            return std::make_unique<InvalidExpr>(token.location);
        case TokenKind::LeftParen: {
            advance();
            ExprPtr expr = expression();
            expect(TokenKind::RightParen, "')' after expression");
            return expr;
        }
        default:
            unexpected("expression");
        }
    }

    ExprPtr leftAssociative(Operand operand, std::initializer_list<TokenKind> operators,
                            std::string_view invalidOperator = {}) {
        ExprPtr left = (this->*operand)();
        const auto start = left->rangeStart;
        while (const Token* op = matchBinaryOperator(operators, invalidOperator)) {
            ExprPtr right =
                op->kind == TokenKind::Invalid && !hasStrayInvalid() && endsExpression(peek().kind)
                    ? withRange(std::make_unique<InvalidExpr>(op->location), op->location)
                    : (this->*operand)();
            left = withRange(std::make_unique<BinaryExpr>(op->kind, std::move(left),
                                                          std::move(right), op->location),
                             start);
        }
        return left;
    }

    const Token* matchBinaryOperator(std::initializer_list<TokenKind> operators,
                                     std::string_view invalidOperator) {
        if (!invalidOperator.empty() && isInvalidLogicalOperator(peek()) &&
            peek().lexeme == invalidOperator) {
            ++recoveredExpressions_;
            return &advance();
        }
        return match(operators) ? &previous() : nullptr;
    }

    ExprPtr withRange(ExprPtr expression, SourceLocation start) const {
        expression->rangeStart = start;
        expression->endOffset = previous().location.offset + previous().lexeme.size();
        return expression;
    }

    std::optional<std::int64_t> integerValue(const Token& token) {
        std::int64_t value = 0;
        const char* first = token.lexeme.data();
        const auto result = std::from_chars(first, first + token.lexeme.size(), value);
        if (result.ec != std::errc()) {
            report(token, "integer literal " + token.lexeme + " is out of range");
            return std::nullopt;
        }
        return value;
    }

    static std::string_view unquote(const Token& token) {
        return std::string_view(token.lexeme).substr(1, token.lexeme.size() - 2);
    }

    void synchronize() {
        while (!atEnd()) {
            if (match(TokenKind::Semicolon)) {
                return;
            }
            if (atStatementBoundary()) {
                return;
            }
            advance();
        }
    }

    bool atStatementBoundary() const {
        switch (peek().kind) {
        case TokenKind::LeftBrace:
        case TokenKind::RightBrace:
        case TokenKind::KwIf:
        case TokenKind::KwFor:
        case TokenKind::KwWhile:
        case TokenKind::KwReturn:
        case TokenKind::KwPrint:
            return true;
        default:
            return atDeclarationStart();
        }
    }

    void synchronizeDeclaration() {
        int depth = 0;
        while (!atEnd()) {
            if (depth == 0 && atDeclarationStart()) {
                return;
            }
            if (check(TokenKind::LeftBrace)) {
                ++depth;
            } else if (check(TokenKind::RightBrace) && depth > 0) {
                --depth;
            }
            advance();
        }
    }

    bool atDeclarationStart() const {
        return check(TokenKind::Identifier) && peek(1).kind == TokenKind::Colon;
    }

    bool hasStrayInvalid() const { return isStrayInvalid(tokens_[current_]); }

    bool atMissingOperand() const {
        return hasStrayInvalid() &&
               (canFollowOperand(peek().kind) || isInvalidLogicalOperator(peek()));
    }

    SourceLocation consumeStrayInvalid() {
        const auto location = tokens_[current_].location;
        current_ = nextSignificant(current_);
        previous_ = current_ - 1;
        ++recoveredExpressions_;
        return location;
    }

    std::size_t nextSignificant(std::size_t index) const {
        while (isStrayInvalid(tokens_[index])) {
            ++index;
        }
        return index;
    }

    const Token& peek(std::size_t ahead = 0) const {
        auto index = nextSignificant(current_);
        while (ahead > 0 && tokens_[index].kind != TokenKind::EndOfFile) {
            index = nextSignificant(index + 1);
            --ahead;
        }
        return tokens_[index];
    }

    const Token& previous() const { return tokens_[previous_]; }

    bool atEnd() const { return check(TokenKind::EndOfFile); }

    bool check(TokenKind kind) const { return peek().kind == kind; }

    const Token& advance() {
        const auto index = nextSignificant(current_);
        const Token& token = tokens_[index];
        if (token.kind != TokenKind::EndOfFile) {
            previous_ = index;
            current_ = index + 1;
        }
        return token;
    }

    bool match(TokenKind kind) {
        if (!check(kind)) {
            return false;
        }
        advance();
        return true;
    }

    bool match(std::initializer_list<TokenKind> kinds) {
        return std::any_of(kinds.begin(), kinds.end(),
                           [this](TokenKind kind) { return match(kind); });
    }

    const Token& expect(TokenKind kind, std::string_view expected) {
        if (!check(kind)) {
            unexpected(expected);
        }
        return advance();
    }

    void expectStatementEnd(std::string_view expected) {
        if (match(TokenKind::Semicolon)) {
            return;
        }
        const bool nextLine = peek().location.line > previous().location.line;
        if (atEnd() || atStatementBoundary() || check(TokenKind::KwElse) ||
            (nextLine && check(TokenKind::Identifier))) {
            if (previous().literalError != Token::LiteralError::Unterminated) {
                reportExpected(expected);
            }
        } else {
            unexpected(expected);
        }
    }

    [[noreturn]] void unexpected(std::string_view expected) {
        reportExpected(expected);
        throw ParseError{};
    }

    void reportExpected(std::string_view expected) {
        report(peek(), "expected " + std::string(expected) + ", got " + describe(peek()));
    }

    void report(const Token& token, std::string message) {
        diagnostics_.push_back(
            {token.location, std::move(message), Severity::Error, token.lexeme.size()});
    }

    std::vector<Token> tokens_;
    std::size_t current_ = 0;
    std::size_t previous_ = 0;
    std::size_t recoveredExpressions_ = 0;
    std::vector<Diagnostic>& diagnostics_;
};

} // namespace

Program parse(const std::vector<Token>& tokens, std::vector<Diagnostic>& diagnostics) {
    return Parser(tokens, diagnostics).parseProgram();
}

} // namespace bminor

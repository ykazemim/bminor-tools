#include "intellisense.hpp"

#include "typecheck.hpp"

#include <algorithm>
#include <iterator>

namespace bminor {

namespace {

using Tokens = std::vector<const Token*>;

enum class FrameKind { Group, Call, Parameters, ControlHeader, ForHeader, Index, Block };

struct Frame {
    FrameKind kind;
    TokenKind closing;
    const FunctionSignature* signature = nullptr;
    std::size_t argument = 0;
};

enum class TypeContext { None, Variable, Parameter, Return, Element };

bool isUtf8Continuation(char value) { return (static_cast<unsigned char>(value) & 0xC0) == 0x80; }

bool hasPrefix(std::string_view text, std::string_view prefix) {
    return text.substr(0, prefix.size()) == prefix;
}

std::size_t tokenEnd(const Token& token) { return token.location.offset + token.lexeme.size(); }

const Token* previousToken(const std::vector<Token>& tokens, std::size_t offset) {
    const auto it = std::upper_bound(
        tokens.begin(), tokens.end(), offset,
        [](std::size_t position, const Token& token) { return position < token.location.offset; });
    return it != tokens.begin() ? &*std::prev(it) : nullptr;
}

bool followsExpression(TokenKind kind) {
    switch (kind) {
    case TokenKind::Identifier:
    case TokenKind::IntegerLiteral:
    case TokenKind::CharLiteral:
    case TokenKind::StringLiteral:
    case TokenKind::KwTrue:
    case TokenKind::KwFalse:
    case TokenKind::RightBracket:
    case TokenKind::RightParen:
    case TokenKind::PlusPlus:
    case TokenKind::MinusMinus:
        return true;
    default:
        return false;
    }
}

const Token* callName(const Tokens& tokens, const std::vector<bool>& expressionEnds,
                      std::size_t open) {
    const std::size_t end = open;
    while (open > 0 && tokens[open - 1]->kind == TokenKind::RightParen) {
        --open;
    }
    if (open == 0 || tokens[open - 1]->kind != TokenKind::Identifier) {
        return nullptr;
    }
    const Token* name = tokens[open - 1];
    const std::size_t parentheses = end - open;
    if (parentheses == 0) {
        return name;
    }
    if (open <= parentheses) {
        return nullptr;
    }
    for (std::size_t index = open - 1 - parentheses; index < open - 1; ++index) {
        if (tokens[index]->kind != TokenKind::LeftParen) {
            return nullptr;
        }
    }
    // A completed call with a single identifier argument is not a grouped callee.
    const std::size_t group = open - 1 - parentheses;
    return group > 0 && expressionEnds[group - 1] ? nullptr : name;
}

std::optional<std::size_t> arrayPrefix(const Tokens& tokens, std::size_t end) {
    if (end < 3 || tokens[end - 1]->kind != TokenKind::RightBracket) {
        return std::nullopt;
    }
    std::size_t bracket = end - 2;
    if (tokens[bracket]->kind == TokenKind::IntegerLiteral) {
        --bracket;
    }
    if (bracket > 0 && tokens[bracket]->kind == TokenKind::LeftBracket &&
        tokens[bracket - 1]->kind == TokenKind::KwArray) {
        return bracket - 1;
    }
    return std::nullopt;
}

bool followsFunctionReturnType(const Tokens& tokens, std::size_t open) {
    if (open == 0 || !isTypeName(tokens[open - 1]->kind)) {
        return false;
    }
    --open;
    while (const auto prefix = arrayPrefix(tokens, open)) {
        open = *prefix;
    }
    return open >= 2 && tokens[open - 1]->kind == TokenKind::KwFunction &&
           tokens[open - 2]->kind == TokenKind::Colon;
}

std::optional<FrameKind> closeFrame(std::vector<Frame>& frames, TokenKind closing) {
    const auto frame = std::find_if(frames.rbegin(), frames.rend(), [closing](const Frame& item) {
        return item.closing == closing || item.kind == FrameKind::Block;
    });
    if (frame != frames.rend() && frame->closing == closing) {
        const FrameKind kind = frame->kind;
        frames.erase(std::prev(frame.base()), frames.end());
        return kind;
    }
    return std::nullopt;
}

std::vector<Frame> scanFrames(const Tokens& tokens, const SymbolTable& symbols) {
    std::vector<Frame> frames;
    std::vector<bool> expressionEnds(tokens.size());
    for (std::size_t index = 0; index < tokens.size(); ++index) {
        const TokenKind previous = index > 0 ? tokens[index - 1]->kind : TokenKind::EndOfFile;
        const TokenKind kind = tokens[index]->kind;
        expressionEnds[index] = followsExpression(kind);
        switch (kind) {
        case TokenKind::LeftParen: {
            Frame frame{FrameKind::Group, TokenKind::RightParen};
            if (previous == TokenKind::KwFor) {
                frame.kind = FrameKind::ForHeader;
            } else if (previous == TokenKind::KwIf || previous == TokenKind::KwWhile) {
                frame.kind = FrameKind::ControlHeader;
            } else if (followsFunctionReturnType(tokens, index)) {
                frame.kind = FrameKind::Parameters;
            } else if (index > 0 && expressionEnds[index - 1]) {
                frame.kind = FrameKind::Call;
                if (const Token* name = callName(tokens, expressionEnds, index)) {
                    const Symbol* symbol = symbols.symbolAt(name->location.offset);
                    if (!symbol) {
                        // An unfinished call may have no identifier occurrence in the recovered
                        // AST.
                        symbol = symbols.lookup(name->lexeme, name->location.offset);
                    }
                    if (symbol && symbol->signature) {
                        frame.signature = &*symbol->signature;
                    }
                }
            }
            frames.push_back(frame);
            break;
        }
        case TokenKind::LeftBracket:
            frames.push_back({FrameKind::Index, TokenKind::RightBracket});
            break;
        case TokenKind::LeftBrace:
            if (!frames.empty() && frames.back().kind == FrameKind::Parameters) {
                frames.pop_back();
            }
            frames.push_back({FrameKind::Block, TokenKind::RightBrace});
            break;
        case TokenKind::RightParen: {
            const auto closed = closeFrame(frames, kind);
            expressionEnds[index] = closed == FrameKind::Group || closed == FrameKind::Call;
            break;
        }
        case TokenKind::RightBracket:
        case TokenKind::RightBrace:
            closeFrame(frames, kind);
            break;
        case TokenKind::Comma:
            if (!frames.empty() && frames.back().kind == FrameKind::Call) {
                ++frames.back().argument;
            }
            break;
        case TokenKind::Semicolon:
            // Recover at a statement boundary without discarding its enclosing scope.
            while (!frames.empty() && frames.back().kind != FrameKind::Block &&
                   frames.back().kind != FrameKind::ForHeader) {
                frames.pop_back();
            }
            break;
        default:
            break;
        }
    }
    return frames;
}

const Type* expectedArgument(const std::vector<Frame>& frames) {
    for (auto it = frames.rbegin(); it != frames.rend(); ++it) {
        if (it->kind == FrameKind::Call && it->signature &&
            it->argument < it->signature->parameterTypes.size()) {
            return it->signature->parameterTypes[it->argument].get();
        }
        if (it->kind != FrameKind::Group) {
            break;
        }
    }
    return nullptr;
}

TypeContext typeContext(const Tokens& tokens, const std::vector<Frame>& frames) {
    if (tokens.size() < 2) {
        return TypeContext::None;
    }
    const TokenKind last = tokens.back()->kind;
    const TokenKind before = tokens[tokens.size() - 2]->kind;
    if (last == TokenKind::Colon && before == TokenKind::Identifier) {
        return !frames.empty() && frames.back().kind == FrameKind::Parameters
                   ? TypeContext::Parameter
                   : TypeContext::Variable;
    }
    if (last == TokenKind::KwFunction && before == TokenKind::Colon) {
        return TypeContext::Return;
    }
    return arrayPrefix(tokens, tokens.size()) ? TypeContext::Element : TypeContext::None;
}

std::vector<CompletionItem> completeTypes(TypeContext context, std::string_view prefix,
                                          bool global) {
    std::vector<CompletionItem> result;
    const auto add = [&](std::string_view name) {
        if (hasPrefix(name, prefix)) {
            result.push_back({std::string(name), "type", std::string(name)});
        }
    };
    if (context != TypeContext::Return) {
        add("array");
    }
    if (context == TypeContext::Variable) {
        add("auto");
    }
    add("boolean");
    add("char");
    if (context == TypeContext::Variable && global) {
        add("function");
    }
    add("integer");
    add("string");
    if (context == TypeContext::Return) {
        add("void");
    }
    return result;
}

bool insideIgnoredToken(const Token& token, std::size_t offset) {
    switch (token.kind) {
    case TokenKind::Comment:
        return offset < tokenEnd(token) || hasPrefix(token.lexeme, "//");
    case TokenKind::CharLiteral:
    case TokenKind::StringLiteral:
        return offset < tokenEnd(token);
    case TokenKind::Invalid:
        return token.literalError == Token::LiteralError::Unterminated ||
               (token.literalError == Token::LiteralError::Malformed && offset < tokenEnd(token)) ||
               hasPrefix(token.lexeme, "/*");
    default:
        return false;
    }
}

std::string typeName(const TypePtr& type) { return type ? toString(*type) : "?"; }

} // namespace

std::string_view symbolKindName(SymbolKind kind) {
    switch (kind) {
    case SymbolKind::Variable:
        return "variable";
    case SymbolKind::Function:
        return "function";
    case SymbolKind::Parameter:
        return "parameter";
    }
    return "";
}

std::string symbolTypeName(const Symbol& symbol) {
    if (!symbol.signature) {
        return typeName(symbol.effectiveType());
    }
    const auto& signature = *symbol.signature;
    std::string result = "function " + typeName(signature.returnType) + " (";
    for (std::size_t index = 0; index < signature.parameterTypes.size(); ++index) {
        if (index != 0) {
            result += ", ";
        }
        result += typeName(signature.parameterTypes[index]);
    }
    return result + ')';
}

std::optional<std::size_t> cursorOffset(std::string_view text, int line, int column) {
    if (line < 1 || column < 1) {
        return std::nullopt;
    }
    std::size_t offset = 0;
    for (int row = 1; row < line; ++row) {
        const auto newline = text.find('\n', offset);
        if (newline == std::string_view::npos) {
            return std::nullopt;
        }
        offset = newline + 1;
    }
    const auto newline = text.find('\n', offset);
    std::size_t end = newline == std::string_view::npos ? text.size() : newline;
    if (newline != std::string_view::npos && end > offset && text[end - 1] == '\r') {
        --end;
    }
    while (offset < end && isUtf8Continuation(text[offset])) {
        ++offset;
    }
    while (column > 1 && offset < end) {
        ++offset;
        while (offset < end && isUtf8Continuation(text[offset])) {
            ++offset;
        }
        --column;
    }
    return column == 1 ? std::optional<std::size_t>(offset) : std::nullopt;
}

std::vector<CompletionItem> complete(const std::vector<Token>& tokens, const SymbolTable& symbols,
                                     std::size_t offset) {
    Tokens preceding;
    std::string_view prefix;
    for (const Token& token : tokens) {
        if (token.location.offset >= offset) {
            break;
        }
        if (offset <= tokenEnd(token)) {
            if (insideIgnoredToken(token, offset)) {
                return {};
            }
            if (token.kind == TokenKind::Identifier || isKeyword(token.kind)) {
                prefix = std::string_view(token.lexeme).substr(0, offset - token.location.offset);
                break;
            }
        }
        if (token.kind != TokenKind::Comment && token.kind != TokenKind::Invalid) {
            preceding.push_back(&token);
        }
    }

    const auto frames = scanFrames(preceding, symbols);
    const TypeContext context = typeContext(preceding, frames);
    if (context != TypeContext::None) {
        return completeTypes(context, prefix, symbols.scopeAt(offset) == 0);
    }

    const Type* expected = expectedArgument(frames);
    const auto matchesArgument = [expected](const Symbol& symbol) {
        const TypePtr& type =
            symbol.signature ? symbol.signature->returnType : symbol.effectiveType();
        return expected && type && acceptsArgument(*expected, *type);
    };
    std::vector<CompletionItem> result;
    std::vector<CompletionItem> other;
    for (const Symbol* symbol : symbols.visibleSymbols(offset)) {
        if (hasPrefix(symbol->name, prefix)) {
            auto& items = matchesArgument(*symbol) ? result : other;
            items.push_back(
                {symbol->name, std::string(symbolKindName(symbol->kind)), symbolTypeName(*symbol)});
        }
    }
    result.insert(result.end(), std::make_move_iterator(other.begin()),
                  std::make_move_iterator(other.end()));
    return result;
}

const Symbol* hover(const std::vector<Token>& tokens, const SymbolTable& symbols,
                    std::size_t offset) {
    const Token* token = previousToken(tokens, offset);
    if (!token || token->kind != TokenKind::Identifier || offset >= tokenEnd(*token)) {
        return nullptr;
    }
    return symbols.symbolAt(offset);
}

} // namespace bminor

#pragma once

#include "ast.hpp"
#include "diagnostic.hpp"

#include <functional>
#include <map>

namespace bminor {

using ScopeId = std::size_t;
using SymbolId = std::size_t;

enum class SymbolKind { Variable, Function, Parameter };

struct FunctionSignature {
    TypePtr returnType;
    std::vector<TypePtr> parameterTypes;
};

struct Symbol {
    std::string name;
    SymbolKind kind;
    TypePtr type;
    ScopeId scope;
    std::vector<SourceLocation> declarations;
    std::optional<SourceLocation> definition;
    std::vector<SourceLocation> references;
    std::optional<FunctionSignature> signature;
    bool isInitialized = false;
    bool isUsed = false;
    TypePtr checkedType = nullptr;

    const TypePtr& effectiveType() const { return checkedType ? checkedType : type; }
};

struct Scope {
    std::optional<ScopeId> parent;
    std::size_t beginOffset;
    std::size_t endOffset;
    std::vector<ScopeId> children;
    std::map<std::string, SymbolId, std::less<>> names;
};

class SymbolTable {
public:
    const std::vector<Scope>& scopes() const { return scopes_; }
    const std::vector<Symbol>& symbols() const { return symbols_; }

    ScopeId scopeAt(std::size_t offset) const;
    const Symbol* lookup(std::string_view name, std::size_t offset) const;
    const Symbol* symbolAt(std::size_t offset) const;
    std::vector<const Symbol*> visibleSymbols(std::size_t offset) const;

private:
    friend class NameResolver;
    friend class TypeChecker;

    SymbolTable() = default;

    std::optional<SymbolId> lookup(std::string_view name, std::size_t offset, ScopeId scope) const;

    std::vector<Scope> scopes_;
    std::vector<Symbol> symbols_;
    std::map<std::size_t, SymbolId> occurrences_;
};

SymbolTable resolveNames(Program& program, std::vector<Diagnostic>& diagnostics);

} // namespace bminor

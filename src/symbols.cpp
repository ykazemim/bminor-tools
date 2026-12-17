#include "symbols.hpp"

#include <algorithm>
#include <limits>
#include <unordered_set>

namespace bminor {

namespace {

bool isDeclaredAt(const Symbol& symbol, std::size_t offset) {
    return symbol.declarations.front().offset + symbol.name.size() <= offset;
}

FunctionSignature signatureOf(const FuncDecl& function) {
    FunctionSignature signature{function.returnType, {}};
    for (const Param& parameter : function.params) {
        signature.parameterTypes.push_back(parameter.declaredType);
    }
    return signature;
}

bool signaturesMatch(const FunctionSignature& first, const FunctionSignature& second) {
    const auto matches = [](const TypePtr& left, const TypePtr& right) {
        constexpr bool ignoreInvalidArraySize = true;
        return sameType(left, right, ignoreInvalidArraySize);
    };
    return matches(first.returnType, second.returnType) &&
           std::equal(first.parameterTypes.begin(), first.parameterTypes.end(),
                      second.parameterTypes.begin(), second.parameterTypes.end(), matches);
}

bool hasInvalidArraySize(const FunctionSignature& signature) {
    return signature.returnType->hasInvalidArraySize() ||
           std::any_of(signature.parameterTypes.begin(), signature.parameterTypes.end(),
                       [](const TypePtr& type) { return type->hasInvalidArraySize(); });
}

struct Flow {
    std::unordered_set<SymbolId> initialized;
    bool reachable = true;
};

Flow join(Flow first, Flow second) {
    if (!first.reachable) {
        return second;
    }
    if (!second.reachable) {
        return first;
    }
    for (auto it = first.initialized.begin(); it != first.initialized.end();) {
        if (second.initialized.count(*it) == 0) {
            it = first.initialized.erase(it);
        } else {
            ++it;
        }
    }
    return first;
}

struct Branches {
    Flow whenTrue;
    Flow whenFalse;
};

} // namespace

ScopeId SymbolTable::scopeAt(std::size_t offset) const {
    ScopeId scope = 0;
    while (true) {
        const auto& children = scopes_[scope].children;
        const auto child = std::find_if(children.begin(), children.end(), [&](ScopeId id) {
            return scopes_[id].beginOffset <= offset && offset <= scopes_[id].endOffset;
        });
        if (child == children.end()) {
            return scope;
        }
        scope = *child;
    }
}

std::optional<SymbolId> SymbolTable::lookup(std::string_view name, std::size_t offset,
                                            ScopeId scope) const {
    for (std::optional<ScopeId> id = scope; id; id = scopes_[*id].parent) {
        const auto& names = scopes_[*id].names;
        const auto match = names.find(name);
        if (match != names.end() && isDeclaredAt(symbols_[match->second], offset)) {
            return match->second;
        }
    }
    return std::nullopt;
}

const Symbol* SymbolTable::lookup(std::string_view name, std::size_t offset) const {
    const auto id = lookup(name, offset, scopeAt(offset));
    return id ? &symbols_[*id] : nullptr;
}

const Symbol* SymbolTable::symbolAt(std::size_t offset) const {
    auto occurrence = occurrences_.upper_bound(offset);
    if (occurrence == occurrences_.begin()) {
        return nullptr;
    }
    --occurrence;
    const Symbol& symbol = symbols_[occurrence->second];
    return offset - occurrence->first < symbol.name.size() ? &symbol : nullptr;
}

std::vector<const Symbol*> SymbolTable::visibleSymbols(std::size_t offset) const {
    std::vector<const Symbol*> visible;
    std::unordered_set<std::string_view> seen;
    for (std::optional<ScopeId> id = scopeAt(offset); id; id = scopes_[*id].parent) {
        for (const auto& [name, symbolId] : scopes_[*id].names) {
            const Symbol& symbol = symbols_[symbolId];
            if (isDeclaredAt(symbol, offset) && seen.insert(name).second) {
                visible.push_back(&symbol);
            }
        }
    }
    return visible;
}

class NameResolver final : public RecursiveVisitor {
public:
    explicit NameResolver(std::vector<Diagnostic>& diagnostics) : diagnostics_(diagnostics) {
        table_.scopes_.push_back(
            {std::nullopt, 0, std::numeric_limits<std::size_t>::max(), {}, {}});
    }

    SymbolTable resolve(Program& program) {
        for (const auto& declaration : program.declarations) {
            if (const auto* function = dynamic_cast<const FuncDecl*>(declaration.get())) {
                declareFunction(*function);
            } else if (const auto* variable = dynamic_cast<const VarDecl*>(declaration.get())) {
                const auto id = declareVariable(variable->name, variable->declaredType,
                                                variable->location, SymbolKind::Variable, true);
                if (id && !variable->hasInvalidInitializer) {
                    table_.symbols_[*id].isInitialized = true;
                }
            }
        }
        traverse(program);
        for (Symbol& symbol : table_.symbols_) {
            std::sort(symbol.references.begin(), symbol.references.end(),
                      [](const SourceLocation& first, const SourceLocation& second) {
                          return first.offset < second.offset;
                      });
            if (symbol.kind == SymbolKind::Variable && !symbol.isUsed) {
                report(symbol.declarations.front(), symbol.name,
                       "unused variable '" + symbol.name + "'", Severity::Info);
            }
        }
        return std::move(table_);
    }

private:
    void visit(VarDecl& node) override {
        if (scope_ == 0) {
            RecursiveVisitor::visit(node);
            return;
        }
        const auto id = declareVariable(node.name, node.declaredType, node.location,
                                        SymbolKind::Variable, true);
        RecursiveVisitor::visit(node);
        const bool fixedArray = node.declaredType && node.declaredType->kind == Type::Kind::Array &&
                                node.declaredType->size;
        if (id && node.hasInvalidInitializer) {
            // Suppress initialization warnings caused by the initializer's syntax error.
            flow_.initialized.insert(*id);
        } else if (id && (node.initializer || fixedArray)) {
            initialize(*id);
        }
    }

    void visit(FuncDecl& node) override {
        if (scope_ != 0) {
            report(node.location, node.name, "function declarations must be at global scope");
            return;
        }

        flow_ = {};
        enterScope(node.parameterBegin, node.body ? node.body->endOffset : node.parameterEnd);
        for (const Param& parameter : node.params) {
            const auto id =
                declareVariable(parameter.name, parameter.declaredType, parameter.location,
                                SymbolKind::Parameter, node.body != nullptr);
            if (id) {
                initialize(*id);
            }
        }
        if (node.body) {
            RecursiveVisitor::visit(*node.body);
        }
        exitScope();
    }

    void visit(BlockStmt& node) override {
        enterScope(node.location.offset + 1, node.endOffset);
        RecursiveVisitor::visit(node);
        exitScope();
    }

    void visit(Identifier& node) override { reference(node, true); }

    void visit(AssignExpr& node) override {
        if (auto* target = dynamic_cast<Identifier*>(node.target.get())) {
            const auto id = reference(*target, false);
            traverse(node.value.get());
            if (id && table_.symbols_[*id].kind != SymbolKind::Function) {
                initialize(*id);
            }
        } else {
            RecursiveVisitor::visit(node);
        }
    }

    void visit(IfStmt& node) override {
        Branches paths = condition(node.condition.get());
        flow_ = std::move(paths.whenTrue);
        visitControlledStatement(node.thenBranch.get());
        Flow thenFlow = std::move(flow_);
        flow_ = std::move(paths.whenFalse);
        visitControlledStatement(node.elseBranch.get());
        flow_ = join(std::move(thenFlow), std::move(flow_));
    }

    void visit(ForStmt& node) override {
        traverse(node.init.get());
        Branches paths = condition(node.condition.get());
        flow_ = std::move(paths.whenTrue);
        visitControlledStatement(node.body.get());
        traverse(node.step.get());
        flow_ = std::move(paths.whenFalse);
    }

    void visit(WhileStmt& node) override {
        Branches paths = condition(node.condition.get());
        flow_ = std::move(paths.whenTrue);
        visitControlledStatement(node.body.get());
        flow_ = std::move(paths.whenFalse);
    }

    void visit(ReturnStmt& node) override {
        RecursiveVisitor::visit(node);
        flow_.reachable = false;
    }

    void visit(BinaryExpr& node) override {
        if (node.op == TokenKind::AndAnd || node.op == TokenKind::OrOr) {
            Branches paths = condition(&node);
            flow_ = join(std::move(paths.whenTrue), std::move(paths.whenFalse));
        } else {
            RecursiveVisitor::visit(node);
        }
    }

    Branches condition(Expr* expr) {
        if (auto* node = dynamic_cast<BinaryExpr*>(expr)) {
            if (node->op == TokenKind::AndAnd || node->op == TokenKind::OrOr) {
                Branches left = condition(node->left.get());
                if (node->op == TokenKind::AndAnd) {
                    flow_ = std::move(left.whenTrue);
                    Branches right = condition(node->right.get());
                    return {std::move(right.whenTrue),
                            join(std::move(left.whenFalse), std::move(right.whenFalse))};
                }
                flow_ = std::move(left.whenFalse);
                Branches right = condition(node->right.get());
                return {join(std::move(left.whenTrue), std::move(right.whenTrue)),
                        std::move(right.whenFalse)};
            }
        }
        if (auto* node = dynamic_cast<UnaryExpr*>(expr); node && node->op == TokenKind::Bang) {
            Branches operand = condition(node->operand.get());
            return {std::move(operand.whenFalse), std::move(operand.whenTrue)};
        }
        if (auto* literal = dynamic_cast<BooleanLiteral*>(expr); !expr || literal) {
            Flow unreachable = flow_;
            unreachable.reachable = false;
            return !literal || literal->value ? Branches{flow_, std::move(unreachable)}
                                              : Branches{std::move(unreachable), flow_};
        }
        traverse(expr);
        return {flow_, flow_};
    }

    void visitControlledStatement(Stmt* statement) {
        if (const auto* decl = dynamic_cast<const DeclStmt*>(statement)) {
            report(decl->location, decl->declaration->name,
                   "declarations in control statements require a block");
        } else {
            traverse(statement);
        }
    }

    std::optional<SymbolId> reference(const Identifier& identifier, bool read) {
        const auto id = table_.lookup(identifier.name, identifier.location.offset, scope_);
        if (!id) {
            report(identifier.location, identifier.name,
                   "undefined symbol '" + identifier.name + "'");
            return std::nullopt;
        }
        Symbol& symbol = table_.symbols_[*id];
        symbol.references.push_back(identifier.location);
        table_.occurrences_.emplace(identifier.location.offset, *id);
        if (read) {
            symbol.isUsed = true;
            if (symbol.scope != 0 && flow_.reachable && flow_.initialized.count(*id) == 0) {
                report(identifier.location, identifier.name,
                       "'" + identifier.name + "' may be used before initialization",
                       Severity::Warning);
            }
        }
        return id;
    }

    void initialize(SymbolId id) {
        if (flow_.reachable) {
            flow_.initialized.insert(id);
            table_.symbols_[id].isInitialized = true;
        }
    }

    std::optional<SymbolId> declareVariable(const std::string& name, const TypePtr& type,
                                            SourceLocation location, SymbolKind kind,
                                            bool warnShadow) {
        const Scope& scope = table_.scopes_[scope_];
        if (scope.names.count(name) != 0) {
            report(location, name, "duplicate declaration of '" + name + "'");
            return std::nullopt;
        }
        if (warnShadow && scope.parent && table_.lookup(name, location.offset, *scope.parent)) {
            report(location, name, "'" + name + "' shadows an outer declaration",
                   Severity::Warning);
        }
        return addSymbol({name, kind, type, scope_, {location}, location, {}, std::nullopt});
    }

    void declareFunction(const FuncDecl& node) {
        const auto& names = table_.scopes_[0].names;
        const auto existing = names.find(node.name);
        FunctionSignature signature = signatureOf(node);
        const std::optional<SourceLocation> definition =
            node.body ? std::optional<SourceLocation>{node.location} : std::nullopt;
        if (existing == names.end()) {
            addSymbol({node.name,
                       SymbolKind::Function,
                       node.returnType,
                       0,
                       {node.location},
                       definition,
                       {},
                       std::move(signature)});
            return;
        }

        Symbol& symbol = table_.symbols_[existing->second];
        if (!symbol.signature) {
            report(node.location, node.name, "duplicate declaration of '" + node.name + "'");
        } else if (!signaturesMatch(*symbol.signature, signature)) {
            report(node.location, node.name,
                   "conflicting declaration of function '" + node.name + "'");
        } else if (symbol.definition && definition) {
            report(node.location, node.name,
                   "duplicate definition of function '" + node.name + "'");
        } else {
            if (hasInvalidArraySize(*symbol.signature) && !hasInvalidArraySize(signature)) {
                symbol.type = signature.returnType;
                symbol.signature = std::move(signature);
            }
            symbol.declarations.push_back(node.location);
            table_.occurrences_.emplace(node.location.offset, existing->second);
            if (definition) {
                symbol.definition = definition;
            }
        }
    }

    SymbolId addSymbol(Symbol symbol) {
        const SymbolId id = table_.symbols_.size();
        table_.scopes_[scope_].names.emplace(symbol.name, id);
        table_.occurrences_.emplace(symbol.declarations.front().offset, id);
        table_.symbols_.push_back(std::move(symbol));
        return id;
    }

    void enterScope(std::size_t begin, std::size_t end) {
        const ScopeId child = table_.scopes_.size();
        table_.scopes_[scope_].children.push_back(child);
        table_.scopes_.push_back({scope_, begin, end, {}, {}});
        scope_ = child;
    }

    void exitScope() {
        const Scope& scope = table_.scopes_[scope_];
        for (const auto& entry : scope.names) {
            flow_.initialized.erase(entry.second);
        }
        scope_ = *scope.parent;
    }

    void report(SourceLocation location, std::string_view name, std::string message,
                Severity severity = Severity::Error) {
        diagnostics_.push_back({location, std::move(message), severity, name.size()});
    }

    SymbolTable table_;
    std::vector<Diagnostic>& diagnostics_;
    ScopeId scope_ = 0;
    Flow flow_;
};

SymbolTable resolveNames(Program& program, std::vector<Diagnostic>& diagnostics) {
    return NameResolver(diagnostics).resolve(program);
}

} // namespace bminor

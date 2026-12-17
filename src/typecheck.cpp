#include "typecheck.hpp"

#include <algorithm>

namespace bminor {

namespace {

using Kind = Type::Kind;

TypePtr makeType(Kind kind) {
    return std::make_shared<const Type>(Type{kind, nullptr, std::nullopt});
}

const TypePtr integerType = makeType(Kind::Integer);
const TypePtr booleanType = makeType(Kind::Boolean);
const TypePtr charType = makeType(Kind::Char);
const TypePtr stringType = makeType(Kind::String);
const TypePtr functionType = makeType(Kind::Function);
const TypePtr errorType = makeType(Kind::Error);

bool isScalar(Kind kind) {
    return kind == Kind::Integer || kind == Kind::Boolean || kind == Kind::Char ||
           kind == Kind::String;
}

std::string_view storageProblem(const Type& type, bool allowUnsized) {
    const Type* current = &type;
    while (current->kind == Kind::Array) {
        if (!current->size && !allowUnsized) {
            return "requires an array size";
        }
        if (current->size && *current->size <= 0) {
            return "requires a positive array size";
        }
        if (!current->element) {
            return "requires an array element type";
        }
        current = current->element.get();
        allowUnsized = false;
    }
    return isScalar(current->kind) ? "" : "requires a value type";
}

bool hasValidReturnType(const Type& type) { return isScalar(type.kind) || type.kind == Kind::Void; }

bool isConstantExpression(const Expr& expression) {
    if (const auto* unary = dynamic_cast<const UnaryExpr*>(&expression)) {
        return isConstantExpression(*unary->operand);
    }
    if (const auto* binary = dynamic_cast<const BinaryExpr*>(&expression)) {
        return isConstantExpression(*binary->left) && isConstantExpression(*binary->right);
    }
    if (const auto* array = dynamic_cast<const ArrayLiteral*>(&expression)) {
        return std::all_of(array->elements.begin(), array->elements.end(),
                           [](const ExprPtr& item) { return isConstantExpression(*item); });
    }
    return dynamic_cast<const IntegerLiteral*>(&expression) ||
           dynamic_cast<const BooleanLiteral*>(&expression) ||
           dynamic_cast<const CharLiteral*>(&expression) ||
           dynamic_cast<const StringLiteral*>(&expression);
}

std::string mismatch(std::string subject, const Type& actual, const Type& expected) {
    return subject + " has type " + toString(actual) + ", expected " + toString(expected);
}

std::string operatorName(TokenKind op) { return "operator '" + std::string(spelling(op)) + "'"; }

} // namespace

bool acceptsArgument(const Type& parameter, const Type& argument) {
    if (parameter.kind != argument.kind) {
        return false;
    }
    if (parameter.kind == Kind::Array) {
        return (!parameter.size || parameter.size == argument.size) &&
               sameType(parameter.element, argument.element);
    }
    return isScalar(parameter.kind);
}

class TypeChecker final : public RecursiveVisitor {
public:
    TypeChecker(SymbolTable& symbols, std::vector<Diagnostic>& diagnostics,
                const std::vector<Token>& tokens)
        : symbols_(symbols), diagnostics_(diagnostics), tokens_(tokens) {}

private:
    void visit(VarDecl& node) override {
        const bool infer = node.declaredType->kind == Kind::Auto;
        node.type = infer || checkStorage(*node.declaredType, node.location, node.name)
                        ? node.declaredType
                        : errorType;
        setEffectiveType(node.location, node.type);

        if (auto* array = dynamic_cast<ArrayLiteral*>(node.initializer.get());
            array && node.type->kind == Kind::Array) {
            typeArray(*array, node.type);
        } else {
            traverse(node.initializer.get());
        }

        if (infer) {
            node.type = inferType(node);
            setEffectiveType(node.location, node.type);
        } else if (node.initializer && !requireType(*node.initializer, node.type,
                                                    "initializer for '" + node.name + "'")) {
            return;
        }
        if (!returnType_ && node.initializer && node.type != errorType &&
            !isConstantExpression(*node.initializer)) {
            report(*node.initializer,
                   "initializer for global '" + node.name + "' must be constant");
        }
    }

    void visit(FuncDecl& node) override {
        const TypePtr previousReturnType = returnType_;
        returnType_ = node.returnType;
        node.type = functionType;
        if (!hasValidReturnType(*returnType_)) {
            report(node.location, node.name.size(),
                   "function '" + node.name + "' requires a scalar or void return type");
            returnType_ = errorType;
        }

        for (const Param& parameter : node.params) {
            const bool valid =
                checkStorage(*parameter.declaredType, parameter.location, parameter.name, true);
            setEffectiveType(parameter.location, valid ? parameter.declaredType : errorType);
        }

        RecursiveVisitor::visit(node);
        returnType_ = previousReturnType;
    }

    void visit(IfStmt& node) override {
        checkCondition(node.condition.get());
        traverse(node.thenBranch.get());
        traverse(node.elseBranch.get());
    }

    void visit(ForStmt& node) override {
        checkDiscarded(node.init.get());
        checkCondition(node.condition.get());
        checkDiscarded(node.step.get());
        traverse(node.body.get());
    }

    void visit(WhileStmt& node) override {
        checkCondition(node.condition.get());
        traverse(node.body.get());
    }

    void visit(ExprStmt& node) override { checkDiscarded(node.expression.get()); }

    void visit(ReturnStmt& node) override {
        RecursiveVisitor::visit(node);
        if (!returnType_ || returnType_ == errorType) {
            return;
        }
        if (node.value && node.value->type != errorType) {
            if (returnType_->kind == Kind::Void) {
                report(*node.value, "a void function cannot return a value");
            } else {
                requireType(*node.value, returnType_, "return value");
            }
        } else if (!node.value && returnType_->kind != Kind::Void) {
            report(node.location, 6, "return requires a value of type " + toString(*returnType_));
        }
    }

    void visit(PrintStmt& node) override {
        RecursiveVisitor::visit(node);
        for (const auto& argument : node.arguments) {
            const auto& type = argument->type;
            if (type->kind == Kind::Void || type->kind == Kind::Function) {
                report(*argument, "cannot print a " + toString(*type) + " expression");
            }
        }
    }

    void visit(IntegerLiteral& node) override {
        node.type = node.hasValidValue ? integerType : errorType;
    }
    void visit(BooleanLiteral& node) override { node.type = booleanType; }
    void visit(CharLiteral& node) override { node.type = charType; }
    void visit(StringLiteral& node) override { node.type = stringType; }
    void visit(InvalidExpr& node) override { node.type = errorType; }

    void visit(Identifier& node) override {
        node.type = errorType;
        const Symbol* symbol = symbols_.symbolAt(node.location.offset);
        if (!symbol) {
            return;
        }
        if (symbol->kind == SymbolKind::Function) {
            node.type = functionType;
        } else if (symbol->effectiveType()->kind == Kind::Auto) {
            report(node.location, node.name.size(),
                   "cannot infer type of '" + node.name + "' from its own initializer");
        } else {
            node.type = symbol->effectiveType();
        }
    }

    void visit(UnaryExpr& node) override {
        RecursiveVisitor::visit(node);
        const auto& expected = node.op == TokenKind::Bang ? booleanType : integerType;
        node.type = requireType(*node.operand, expected, "operand of " + operatorName(node.op))
                        ? expected
                        : errorType;
    }

    void visit(PostfixExpr& node) override {
        RecursiveVisitor::visit(node);
        node.type = errorType;
        if (requireType(*node.operand, integerType, "operand of " + operatorName(node.op))) {
            if (isAssignable(*node.operand)) {
                node.type = integerType;
            } else {
                report(node.operatorLocation, spelling(node.op).size(),
                       operatorName(node.op) + " requires an assignable operand");
            }
        }
    }

    void visit(BinaryExpr& node) override {
        RecursiveVisitor::visit(node);
        node.type = errorType;
        const TypePtr& left = node.left->type;
        const TypePtr& right = node.right->type;
        if (node.op == TokenKind::Invalid || left == errorType || right == errorType) {
            return;
        }

        TypePtr expected = integerType;
        TypePtr result = integerType;
        switch (node.op) {
        case TokenKind::AndAnd:
        case TokenKind::OrOr:
            expected = booleanType;
            result = booleanType;
            break;
        case TokenKind::Less:
        case TokenKind::LessEqual:
        case TokenKind::Greater:
        case TokenKind::GreaterEqual:
            result = booleanType;
            break;
        case TokenKind::Equal:
        case TokenKind::NotEqual:
            if (isScalar(left->kind) && sameType(left, right)) {
                node.type = booleanType;
            } else {
                report(node.operatorLocation, spelling(node.op).size(),
                       operatorName(node.op) + " requires matching scalar operands, got " +
                           toString(*left) + " and " + toString(*right));
            }
            return;
        default:
            break;
        }

        if (left->kind == expected->kind && right->kind == expected->kind) {
            node.type = result;
        } else {
            report(node.operatorLocation, spelling(node.op).size(),
                   operatorName(node.op) + " requires " + toString(*expected) + " operands, got " +
                       toString(*left) + " and " + toString(*right));
        }
    }

    void visit(AssignExpr& node) override {
        RecursiveVisitor::visit(node);
        node.type = errorType;
        const TypePtr& target = node.target->type;
        if (!isAssignable(*node.target) || target == errorType || node.value->type == errorType) {
            return;
        }
        if (target->kind == Kind::Function) {
            report(*node.target, "cannot assign to a function");
        } else if (requireType(*node.value, target, "assigned value")) {
            node.type = target;
        }
    }

    void visit(CallExpr& node) override {
        RecursiveVisitor::visit(node);
        node.type = errorType;
        const auto& calleeType = node.callee->type;
        if (calleeType == errorType) {
            return;
        }
        if (calleeType->kind != Kind::Function) {
            report(*node.callee, "cannot call an expression of type " + toString(*calleeType));
            return;
        }
        const Symbol* symbol = symbols_.symbolAt(node.callee->location.offset);
        const FunctionSignature& signature = *symbol->signature;
        bool valid = signature.parameterTypes.size() == node.arguments.size();
        if (!valid) {
            report(node.callee->location, symbol->name.size(),
                   "function '" + symbol->name + "' expects " +
                       std::to_string(signature.parameterTypes.size()) + " argument(s), got " +
                       std::to_string(node.arguments.size()));
        }

        const auto common = std::min(signature.parameterTypes.size(), node.arguments.size());
        for (std::size_t i = 0; i < common; ++i) {
            const Expr& argument = *node.arguments[i];
            const Type& expected = *signature.parameterTypes[i];
            if (argument.type == errorType || !storageProblem(expected, true).empty()) {
                valid = false;
            } else if (!acceptsArgument(expected, *argument.type)) {
                valid = false;
                report(argument,
                       mismatch("argument " + std::to_string(i + 1) + " to '" + symbol->name + "'",
                                *argument.type, expected));
            }
        }
        if (valid && hasValidReturnType(*signature.returnType)) {
            node.type = signature.returnType;
        }
    }

    void visit(IndexExpr& node) override {
        RecursiveVisitor::visit(node);
        node.type = errorType;
        const TypePtr& array = node.array->type;
        if (array == errorType || node.index->type == errorType) {
            return;
        }
        if (array->kind != Kind::Array) {
            report(*node.array, "cannot index an expression of type " + toString(*array));
        } else if (requireType(*node.index, integerType, "array index")) {
            node.type = array->element;
        }
    }

    void visit(ArrayLiteral& node) override { typeArray(node, nullptr); }

    void typeArray(ArrayLiteral& node, const TypePtr& expected) {
        const auto size = static_cast<std::int64_t>(node.elements.size());
        node.type = errorType;
        bool valid = true;
        if (expected && expected->size && *expected->size != size) {
            report(node, "array initializer has " + std::to_string(size) +
                             " element(s), expected " + std::to_string(*expected->size));
            valid = false;
        }

        TypePtr elementType = expected ? expected->element : nullptr;
        for (const auto& element : node.elements) {
            if (auto* array = dynamic_cast<ArrayLiteral*>(element.get());
                array && expected && elementType->kind == Kind::Array) {
                typeArray(*array, elementType);
            } else {
                traverse(element.get());
            }
            if (element->type == errorType) {
                valid = false;
            } else if (elementType) {
                if (!requireType(*element, elementType, "array initializer element")) {
                    valid = false;
                }
            } else if (!storageProblem(*element->type, false).empty()) {
                report(*element,
                       "array initializer element has invalid type " + toString(*element->type));
                valid = false;
            } else {
                elementType = element->type;
            }
        }
        if (valid && elementType) {
            node.type = std::make_shared<const Type>(Type{Kind::Array, elementType, size});
        }
    }

    TypePtr inferType(const VarDecl& node) {
        if (node.initializer) {
            const auto& inferred = node.initializer->type;
            if (inferred == errorType || storageProblem(*inferred, false).empty()) {
                return inferred;
            }
            report(node.location, node.name.size(),
                   "cannot infer 'auto' from an expression of type " + toString(*inferred));
        } else if (!node.hasInvalidInitializer) {
            report(node.location, node.name.size(),
                   "'auto' variable '" + node.name + "' requires an initializer");
        }
        return errorType;
    }

    bool checkStorage(const Type& type, SourceLocation location, const std::string& name,
                      bool allowUnsized = false) {
        if (type.hasInvalidArraySize()) {
            return false;
        }
        const auto problem = storageProblem(type, allowUnsized);
        if (problem.empty()) {
            return true;
        }
        report(location, name.size(),
               "'" + name + "' " + std::string(problem) + " (got " + toString(type) + ")");
        return false;
    }

    void checkCondition(Expr* condition) {
        if (condition) {
            traverse(condition);
            requireType(*condition, booleanType, "condition");
        }
    }

    void checkDiscarded(Expr* expression) {
        traverse(expression);
        if (expression && expression->type->kind == Kind::Function) {
            report(*expression, "a function name requires a call");
        }
    }

    bool requireType(const Expr& expression, const TypePtr& expected, std::string subject) {
        if (expression.type == errorType || expected == errorType) {
            return false;
        }
        if (sameType(expression.type, expected)) {
            return true;
        }
        report(expression, mismatch(std::move(subject), *expression.type, *expected));
        return false;
    }

    void setEffectiveType(SourceLocation location, const TypePtr& type) {
        const auto occurrence = symbols_.occurrences_.find(location.offset);
        if (occurrence != symbols_.occurrences_.end()) {
            symbols_.symbols_[occurrence->second].checkedType = type;
        }
    }

    void report(const Expr& expression, std::string message) {
        if (expression.endOffset > expression.rangeStart.offset) {
            diagnostics_.push_back({expression.rangeStart, std::move(message), Severity::Error,
                                    expression.endOffset - expression.rangeStart.offset});
        } else {
            report(expression.location, 1, std::move(message));
        }
    }

    void report(SourceLocation location, std::size_t fallbackLength, std::string message) {
        const auto token = std::lower_bound(tokens_.begin(), tokens_.end(), location.offset,
                                            [](const Token& candidate, std::size_t offset) {
                                                return candidate.location.offset < offset;
                                            });
        const auto length = token != tokens_.end() && token->location.offset == location.offset
                                ? token->lexeme.size()
                                : fallbackLength;
        diagnostics_.push_back({location, std::move(message), Severity::Error, length});
    }

    SymbolTable& symbols_;
    std::vector<Diagnostic>& diagnostics_;
    const std::vector<Token>& tokens_;
    TypePtr returnType_;
};

void checkTypes(Program& program, SymbolTable& symbols, std::vector<Diagnostic>& diagnostics,
                const std::vector<Token>& tokens) {
    TypeChecker(symbols, diagnostics, tokens).traverse(program);
}

} // namespace bminor

# Design

This document describes how the front end is organised and why it is built this way. The lexical rules are in [lexical.md](lexical.md) and the grammar is in [grammar.md](grammar.md).

## Pipeline

```mermaid
flowchart LR
    A[Source file] --> B[Lexer]
    B -- tokens --> C[Parser]
    C -- AST --> D[Highlighter]
    B -- tokens --> D
    C -- AST --> H[Name resolver]
    H -- symbol table --> I[Type checker]
    C -- AST --> I
    I -- typed symbols --> J[Completion and hover]
    B -- tokens --> J
    H -. diagnostics .-> K[(Check output)]
    I -. diagnostics .-> K
    D -- spans --> E[ANSI renderer]
    D -- spans --> F[HTML renderer]
    B -. diagnostics .-> G[(Diagnostics)]
    C -. diagnostics .-> G
    G -. diagnostics .-> K
    G -. error spans .-> D
```

Each stage is a free function that takes the previous stage's output and appends any problems it finds to a shared `std::vector<Diagnostic>`:

```cpp
std::vector<Token> tokenize(const SourceFile& source, std::vector<Diagnostic>& diagnostics);
Program parse(const std::vector<Token>& tokens, std::vector<Diagnostic>& diagnostics);
SymbolTable resolveNames(Program& program, std::vector<Diagnostic>& diagnostics);
void checkTypes(Program& program, SymbolTable& symbols, std::vector<Diagnostic>& diagnostics,
                const std::vector<Token>& tokens);
std::vector<HighlightSpan> highlight(const std::vector<Token>& tokens, Program& program,
                                     const std::vector<Diagnostic>& diagnostics);
std::string renderAnsi(std::string_view source, const std::vector<HighlightSpan>& spans);
std::string renderHtml(std::string_view source, const std::vector<HighlightSpan>& spans,
                       std::string_view title);
```

The `Lexer` and `Parser` classes are private to their `.cpp` files. Each pass can be tested on its own. `check`, `complete` and `hover` run the semantic passes after parsing. The `tokens`, `ast` and `highlight` commands use the Phase 1 pipeline.

## Modules

| File | Responsibility |
|---|---|
| `source.hpp` | `SourceFile` (name and text) and `SourceLocation` (file, line, column, offset) |
| `diagnostic.hpp/.cpp` | Structured diagnostics with text and JSON output |
| `token.hpp/.cpp` | `TokenKind`, `Token`, token categories and the token-stream format |
| `lexer.hpp/.cpp` | Hand-written DFA scanner and escape decoding |
| `ast.hpp/.cpp` | AST node hierarchy, `Visitor` and `RecursiveVisitor` |
| `parser.hpp/.cpp` | Recursive-descent parser with panic-mode recovery |
| `symbols.hpp/.cpp` | Scope tree, symbol table and name resolution |
| `typecheck.hpp/.cpp` | Expression type annotations and semantic checks |
| `intellisense.hpp/.cpp` | Cursor mapping, completion and hover |
| `ast_printer.hpp/.cpp` | Indented tree dump used by `bminor ast` and the tests |
| `highlighter.hpp/.cpp` | Maps tokens and AST information to highlight categories |
| `render.hpp/.cpp` | ANSI and HTML output |
| `main.cpp` | Command-line interface |

Everything except `main.cpp` is built into the `bminor_core` static library, which both the `bminor` executable and the test binary link against.

## Data structures

### Tokens and locations

A `Token` holds its kind, its lexeme as a `std::string`, and a `SourceLocation`. The location keeps the byte offset as well as the line and column. The offset lets the renderers copy the original text between tokens unchanged, and lets the highlighter match AST nodes to tokens.

`SourceLocation::file` is a `std::string_view` into the `SourceFile` that was lexed. A file name is the same for every token, so viewing it avoids a copy per token. The cost is a lifetime rule: the `SourceFile` must outlive its tokens and AST. Compilers such as Clang handle this the same way, through a source manager.

### AST

The AST is a class hierarchy with three abstract bases, `Decl`, `Stmt` and `Expr`, all derived from `Node`:

```
Node { location, type }
├── Decl { name }
│   ├── VarDecl      declaredType, initializer
│   └── FuncDecl     returnType, params, body
├── Stmt
│   ├── BlockStmt    statements
│   ├── DeclStmt     declaration
│   ├── ExprStmt     expression
│   ├── IfStmt       condition, thenBranch, elseBranch
│   ├── ForStmt      init, condition, step, body
│   ├── WhileStmt    condition, body
│   ├── ReturnStmt   value
│   └── PrintStmt    arguments
└── Expr
    ├── IntegerLiteral, BooleanLiteral, CharLiteral, StringLiteral, Identifier   (leaves)
    ├── UnaryExpr    op, operand
    ├── PostfixExpr  op, operand
    ├── BinaryExpr   op, left, right
    ├── AssignExpr   target, value
    ├── CallExpr     callee, arguments
    ├── IndexExpr    array, index
    └── ArrayLiteral elements
```

- **Ownership.** Children are owned through `std::unique_ptr`, so the tree is freed automatically and cannot be shared by accident. Optional children, such as a missing `else` or a function prototype's body, are null pointers.
- **Locations.** Every node stores the location of its first token. Nodes that start with a child (`BinaryExpr`, `CallExpr`, `AssignExpr`, ...) take the location from that child in their constructor, which keeps the rule consistent without the parser having to pass it around.
- **Type annotations.** `Node::type` is null after parsing. The type checker stores each expression's type there, including an error type for an invalid expression.
- **Declared types.** Types written in the source (`array [5] integer`) are a small value type, `Type`, shared through `std::shared_ptr<const Type>`. Phase 2 can point annotations at the same immutable objects instead of copying them.
- **Operators.** Operators are stored as `TokenKind` rather than as strings, so later phases can switch on them.
- **Parentheses.** They only group, so there is no node for them. `(a + b) * c` is simply a `BinaryExpr` whose left child is the `+` node.

### Visitors

Passes over the tree use the classic Visitor pattern: each node's `accept` calls the matching `Visitor::visit` overload. Adding a new pass therefore needs no changes to the nodes, which matters because the project adds passes in every phase: printing, highlighting, name resolution, type checking and control-flow construction. `RecursiveVisitor` provides a default traversal of every child, so a pass overrides only the nodes it cares about. The highlighter's pass is about 20 lines.

Visitors take nodes by non-const reference because the phase-2 analyzer writes `Node::type` while walking the tree.

## Parser

The parser is recursive descent with one method per grammar rule. [grammar.md](grammar.md) shows that the grammar is LL(1) apart from one two-token lookahead. All binary operator levels share `leftAssociative`, which takes the next-higher level as a member-function pointer. That keeps one small function per precedence level without repeating the same loop five times.

The parser skips comments and stray `INVALID` tokens. When stray characters occupy the place of an operand before a delimiter or an operator that follows an operand, the parser keeps an invalid expression and continues parsing. Malformed character and string literals also become invalid expressions. This preserves declarations and lets semantic analysis report independent errors. The original lexical diagnostic covers the invalid operand.

A single `&` or `|` between operands keeps the precedence of `&&` or `||` for recovery. A stray invalid character between two operands on the same line is also recovered as an invalid operator. The type checker visits the operands and propagates the invalid expression without applying an operator type rule.

## Error handling

Neither stage stops at the first error, and both always return a result. A program with errors still produces a token stream, a partial AST and highlighted output.

### Lexer

Bad input becomes an `INVALID` token plus a diagnostic, and scanning resumes right after it. The individual cases are listed in [lexical.md](lexical.md#lexical-errors).

### Parser: panic mode

When the parser meets a token that cannot continue the current rule, it reports `expected X, got Y` at that token and throws a `ParseError`. The exception unwinds to the nearest recovery point. Two loops catch it:

1. **The statement loop in `block()`.** `synchronize()` skips tokens until one of these synchronization points:
   - just after a `;`, which ends the broken statement;
   - before `}`, so the enclosing block can still close;
   - before `{`, `if`, `for`, `while`, `return` or `print`, which start a new statement;
   - before `IDENT ':'`, which starts a declaration.

   If no token was consumed at all, one is skipped, so the loop always makes progress.
2. **The declaration loop in `parseProgram()`.** `synchronizeDeclaration()` skips to the next `IDENT ':'` at brace depth zero. Counting braces means that when a function header is broken, its whole body is skipped, instead of its local declarations being mistaken for global ones.

Exceptions unwind syntax errors that need a synchronization point. When the parser can identify a boundary directly, it keeps the completed part of the tree.

The parser handles several errors without throwing:

- `invalid assignment target`, for example `1 = x`. The expression is complete, so the parser keeps it.
- A block that reaches end of file without `}`. The function is kept with the statements parsed so far.
- An integer literal that does not fit in 64 bits. The value becomes 0.
- A missing `)` at the end of the parameter list. The parser keeps the parameters when the next token marks the body or ends a prototype.
- A missing `=` immediately before a function body. The parser keeps the body for semantic analysis and IntelliSense.
- A missing semicolon after a complete declaration or statement at a recognizable boundary. The parser keeps the preceding declaration or statement for semantic analysis and IntelliSense.

For the example from the project brief:

```
1  x: integer = ;      error at 1:14: expected expression, got ';'   (keeps the declaration)
2  y: integer = 42;    parsed normally
5      if (y > 0 {     error at 5:15: expected ')' after condition, got '{'
6          return y;   the block from '{' is still parsed, as a statement
7      }
```

## Highlighting

Highlighting runs in two steps:

1. **Token classes.** Each token gets a default class from its kind: keyword, type name, operator, number, string, boolean, comment or error. Identifiers default to *variable*. Delimiters and whitespace get no class.
2. **AST information.** A `RecursiveVisitor` walks the AST and records the offsets of every function name: the name in each `FuncDecl` and the callee of each `CallExpr`. Tokens at those offsets become *function*. This is the part a token-only or regex highlighter cannot do. In `f(n) + n` all three identifiers are `IDENT` tokens, and only the tree shows that `f` is called.

Finally every token at a diagnostic's location becomes *error*, so lexical and syntax errors are underlined in red where they occur.

The output is a list of `HighlightSpan { offset, length, highlight }` in source order. The renderers know nothing about tokens or the AST. They copy the source text and wrap each span:

| Category | ANSI | HTML class | Color |
|---|---|---|---|
| Keyword | `1;34` | `kw` | bold blue |
| Type name | `36` | `type` | teal |
| Variable | none | `var` | default |
| Function | `33` | `fn` | yellow |
| Number, boolean | `38;5;208` | `num`, `bool` | orange |
| String, char | `32` | `str` | green |
| Operator | `37` | `op` | light gray |
| Comment | `3;90` | `comment` | dim gray, italic |
| Error | `4;31` | `error` | red underline |

All text outside spans is copied unchanged, including whitespace, so the output reproduces the source exactly. A test strips the escape codes and compares the result with the input. Multi-line tokens such as block comments are reset before each newline and reopened after it, which keeps colors correct in pagers like `less -R`. The HTML page is a single file with an embedded stylesheet and no JavaScript, and it escapes `& < > "`.

## Name resolution

`resolveNames(program, diagnostics)` in [symbols.hpp](../src/symbols.hpp) builds the symbol table from the parsed AST. It first collects global declarations and checks compatible function prototypes and definitions. It then walks initializers and function bodies, accepting references only after the first declaration of a name. A prototype makes a function visible before its body. Parameters share a scope with the outermost function block, and nested blocks create child scopes.

The result stores each declaration, its enclosing scope, its declared type, and its references in source order. Functions also keep their return and parameter types and the location of their definition when available. Later passes can use `symbolAt(offset)` to retrieve a binding or a declaration, `lookup(name, offset)` to resolve a name at a cursor position, and `visibleSymbols(offset)` to get the names available there. Offsets are zero-based byte offsets. Source locations borrow the file name from the input `SourceFile`, which must outlive the result.

The resolver distinguishes reads from direct assignments and uses definite initialization for local reads. It joins the paths of conditionals and short-circuit operators, excludes paths that return, and accounts for loops that can execute zero times. Globals, parameters, and fixed-size arrays start initialized. The analysis tracks variables as a whole and uses the declared type and control flow available in the AST.

## Type checking

`checkTypes` walks the recovered AST in declaration order and looks up the binding of each identifier in the symbol table. A declaration written with `auto` takes the type of its initializer. The AST retains the written type, and the symbol table exposes the effective type for queries.

Arithmetic and ordering require integer operands. Logical operators and control conditions require booleans. Equality requires matching scalar types. Function calls check arity and argument types, and return statements check the enclosing function's return type. Array subscripts must be integers, and an unsized array parameter accepts a sized array with the same element type.

Each failed expression carries an error type. Enclosing expressions propagate it when a check depends on the failed operand, so independent errors can still be reported. Return checking applies to explicit statements. Array indexing checks the index type. A global initializer must be constant. Literals, operations on constant operands, and arrays of constant elements are accepted.

The operator rules follow [§7.3](https://dthain.github.io/books/compiler/chapter7.pdf), with declarations and arrays described in [Appendix B](https://dthain.github.io/books/compiler/chapterB.pdf).

## IntelliSense

Completion uses the scope at the cursor and includes only names declared by that position. After filtering by the typed prefix, it ranks matches for the expected call parameter type first. Other ties retain scope order, innermost first, with names in alphabetical order within a scope. Declaration type positions offer type keywords.

The token stream retains context when syntax recovery drops a partial expression. Completion uses the surrounding delimiters to recognise an unfinished argument list and counts commas at that list's nesting level. Hover uses the resolver's occurrence map so a shadowed name points to the declaration that actually supplies its binding.

## Command-line interface

```
bminor tokens <file>                     token stream, one token per line with its location
bminor ast <file>                        indented AST dump
bminor highlight [--html] [-o out] <file> highlighted source
bminor check [--json] [-o out] <file>     lexical, syntax and semantic diagnostics
bminor complete --line N --column N [-o out] <file>
bminor hover --line N --column N [-o out] <file>
```

Diagnostics are sorted by source position. The default output is `file:line:column: severity: message` on standard error. `check --json` emits a JSON array to standard output or the `-o` file, with severity, message, file, one-based line and column, and the span length in bytes. Type errors on an entire expression use its full span. Errors specific to an operator point at that operator. The exit code is 0 when there were no errors, 1 when the source had errors, and 2 for usage or I/O errors.

Cursor commands emit JSON and return 0 for valid positions, even if the file has diagnostics. An invalid position returns 2. Read completion and hover coordinates as character columns and internal offsets as byte offsets.

## Testing

The test suite uses GoogleTest and runs through CTest:

- **Lexer:** every token category, longest match, keyword priority, locations (including UTF-8 columns), escapes, and every lexical error.
- **Parser:** expected AST dumps for declarations, statements, precedence, associativity, postfix chains and the dangling `else`. It also covers error recovery for each kind of syntax error and a stress test with random token soup.
- **Name resolution:** nested scopes, cursor visibility, prototypes, duplicate declarations, initialization across control flow and recovery from earlier errors.
- **Type checking:** expression annotations, strict type rules, function signatures, arrays and error propagation.
- **IntelliSense:** incomplete input, scoped and typed completion, hover bindings and source coordinates.
- **Highlighter and renderers:** AST-based function detection, every category, error marking, exact ANSI reproduction and valid HTML.
- **Examples:** every program in `examples/` must produce no diagnostics, and every program in `examples/errors/` must produce some without crashing.
- **CLI:** each command runs on the example programs.

CI runs the suite with GCC, and with Clang under AddressSanitizer and UndefinedBehaviorSanitizer, which catches memory errors the assertions alone would miss. It also checks formatting with `clang-format` and builds the Docker image.

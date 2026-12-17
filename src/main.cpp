#include "ast_printer.hpp"
#include "diagnostic.hpp"
#include "highlighter.hpp"
#include "intellisense.hpp"
#include "json.hpp"
#include "lexer.hpp"
#include "parser.hpp"
#include "render.hpp"
#include "symbols.hpp"
#include "typecheck.hpp"

#include <algorithm>
#include <charconv>
#include <cstdlib>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

constexpr std::string_view usage = R"(usage: bminor <command> [options] <file>

commands:
  tokens       print the token stream
  ast          print the abstract syntax tree
  highlight    print the source with syntax highlighting
  check        report lexical, syntax and semantic diagnostics
  complete     list completion suggestions as JSON
  hover        show the symbol at a source position as JSON

options:
  --html       emit a standalone HTML page instead of ANSI colors (highlight only)
  --json       write structured diagnostics to standard output (check only)
  --line <n>   cursor line, starting at 1 (complete and hover)
  --column <n> cursor column, starting at 1 (complete and hover)
  -o <file>    write the output to <file> instead of standard output
  -h, --help   show this help
)";

constexpr int exitSourceErrors = 1;
constexpr int exitUsageError = 2;

struct Options {
    std::string command;
    std::string input;
    std::string output;
    bool html = false;
    bool json = false;
    int line = 0;
    int column = 0;

    bool isQuery() const { return command == "complete" || command == "hover"; }
};

std::optional<int> positiveInteger(std::string_view text) {
    int value = 0;
    const auto end = text.data() + text.size();
    const auto [ptr, error] = std::from_chars(text.data(), end, value);
    if (error != std::errc{} || ptr != end || value <= 0) {
        return std::nullopt;
    }
    return value;
}

std::optional<Options> parseArguments(const std::vector<std::string_view>& args) {
    if (args.empty()) {
        return std::nullopt;
    }
    Options options;
    options.command = args.front();
    if (options.command != "tokens" && options.command != "ast" && options.command != "highlight" &&
        options.command != "check" && !options.isQuery()) {
        std::cerr << "bminor: unknown command '" << options.command << "'\n";
        return std::nullopt;
    }

    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string_view arg = args[i];
        if (arg == "--html" && options.command == "highlight") {
            options.html = true;
        } else if (arg == "--json" && options.command == "check") {
            options.json = true;
        } else if ((arg == "--line" || arg == "--column") && options.isQuery()) {
            int& coordinate = arg == "--line" ? options.line : options.column;
            const auto value = i + 1 < args.size() ? positiveInteger(args[++i]) : std::nullopt;
            if (coordinate != 0 || !value) {
                std::cerr << "bminor: specify " << arg << " once with a positive integer\n";
                return std::nullopt;
            }
            coordinate = *value;
        } else if (arg == "-o" && i + 1 < args.size()) {
            options.output = args[++i];
        } else if (!arg.empty() && arg.front() == '-') {
            std::cerr << "bminor: unexpected option '" << arg << "'\n";
            return std::nullopt;
        } else if (options.input.empty()) {
            options.input = arg;
        } else {
            std::cerr << "bminor: more than one input file\n";
            return std::nullopt;
        }
    }

    if (options.input.empty()) {
        std::cerr << "bminor: no input file\n";
        return std::nullopt;
    }
    if (options.isQuery() && (options.line == 0 || options.column == 0)) {
        std::cerr << "bminor: " << options.command << " requires --line and --column\n";
        return std::nullopt;
    }
    return options;
}

std::optional<std::string> readFile(const std::string& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        return std::nullopt;
    }
    std::string contents;
    char buffer[4096];
    do {
        file.read(buffer, sizeof(buffer));
        contents.append(buffer, static_cast<std::size_t>(file.gcount()));
    } while (file);
    if (!file.eof() || file.bad()) {
        return std::nullopt;
    }
    return contents;
}

bool writeOutput(const std::string& path, const std::string& text) {
    if (path.empty()) {
        std::cout << text << std::flush;
        return static_cast<bool>(std::cout);
    }
    std::ofstream file(path, std::ios::binary);
    file << text;
    file.close();
    return static_cast<bool>(file);
}

void writeSymbolFields(std::ostream& out, std::string_view name, std::string_view kind,
                       std::string_view type) {
    out << "\"name\":";
    bminor::writeJsonString(out, name);
    out << ",\"kind\":";
    bminor::writeJsonString(out, kind);
    out << ",\"type\":";
    bminor::writeJsonString(out, type);
}

void writeCompletion(std::ostream& out, const std::vector<bminor::CompletionItem>& items) {
    out << '[';
    bool first = true;
    for (const auto& item : items) {
        out << (first ? "\n  {" : ",\n  {");
        first = false;
        writeSymbolFields(out, item.name, item.kind, item.type);
        out << '}';
    }
    out << (first ? "" : "\n") << "]\n";
}

void writeLocation(std::ostream& out, const bminor::SourceLocation& location) {
    out << "{\"file\":";
    bminor::writeJsonString(out, location.file);
    out << ",\"line\":" << location.line << ",\"column\":" << location.column << '}';
}

void writeHover(std::ostream& out, const bminor::Symbol* symbol) {
    if (!symbol) {
        out << "null\n";
        return;
    }

    out << '{';
    writeSymbolFields(out, symbol->name, bminor::symbolKindName(symbol->kind),
                      bminor::symbolTypeName(*symbol));
    out << ",\"declaration\":";
    writeLocation(out, symbol->declarations.front());
    if (symbol->definition) {
        out << ",\"definition\":";
        writeLocation(out, *symbol->definition);
    }
    if (const auto& signature = symbol->signature) {
        out << ",\"signature\":{\"returnType\":";
        bminor::writeJsonString(out, bminor::toString(*signature->returnType));
        out << ",\"parameterTypes\":[";
        bool first = true;
        for (const auto& type : signature->parameterTypes) {
            if (!first) {
                out << ',';
            }
            first = false;
            bminor::writeJsonString(out, bminor::toString(*type));
        }
        out << "]}";
    }
    out << "}\n";
}

std::string run(const Options& options, const bminor::SourceFile& source,
                std::optional<std::size_t> cursor, std::vector<bminor::Diagnostic>& diagnostics) {
    const std::vector<bminor::Token> tokens = bminor::tokenize(source, diagnostics);
    std::ostringstream out;

    if (options.command == "tokens") {
        for (const bminor::Token& token : tokens) {
            const std::string location =
                std::to_string(token.location.line) + ':' + std::to_string(token.location.column);
            out << std::left << std::setw(8) << location << bminor::toString(token) << '\n';
        }
        return out.str();
    }

    bminor::Program program = bminor::parse(tokens, diagnostics);
    if (options.command == "ast") {
        bminor::printAst(out, program);
        return out.str();
    }
    if (options.command == "check" || cursor) {
        bminor::SymbolTable symbols = bminor::resolveNames(program, diagnostics);
        bminor::checkTypes(program, symbols, diagnostics, tokens);
        if (options.command == "complete") {
            writeCompletion(out, bminor::complete(tokens, symbols, *cursor));
        } else if (options.command == "hover") {
            writeHover(out, bminor::hover(tokens, symbols, *cursor));
        }
        return out.str();
    }

    const auto spans = bminor::highlight(tokens, program, diagnostics);
    return options.html ? bminor::renderHtml(source.text, spans, source.name)
                        : bminor::renderAnsi(source.text, spans);
}

} // namespace

int main(int argc, char* argv[]) {
    const std::vector<std::string_view> args(argv + 1, argv + argc);
    if (!args.empty() && (args.front() == "-h" || args.front() == "--help")) {
        std::cout << usage;
        return EXIT_SUCCESS;
    }

    const std::optional<Options> options = parseArguments(args);
    if (!options) {
        std::cerr << usage;
        return exitUsageError;
    }

    std::optional<std::string> text = readFile(options->input);
    if (!text) {
        std::cerr << "bminor: cannot read '" << options->input << "'\n";
        return exitUsageError;
    }

    const bminor::SourceFile source{options->input, std::move(*text)};
    std::optional<std::size_t> cursor;
    if (options->isQuery()) {
        cursor = bminor::cursorOffset(source.text, options->line, options->column);
        if (!cursor) {
            std::cerr << "bminor: cursor position is outside '" << source.name << "'\n";
            return exitUsageError;
        }
    }

    std::vector<bminor::Diagnostic> diagnostics;
    std::string output = run(*options, source, cursor, diagnostics);
    if (!cursor) {
        bminor::sortByLocation(diagnostics);
    }
    if (options->json) {
        std::ostringstream json;
        bminor::writeDiagnosticsJson(json, diagnostics);
        output = json.str();
    }

    if (!writeOutput(options->output, output)) {
        if (options->output.empty()) {
            std::cerr << "bminor: cannot write to standard output\n";
        } else {
            std::cerr << "bminor: cannot write '" << options->output << "'\n";
        }
        return exitUsageError;
    }

    if (cursor) {
        return EXIT_SUCCESS;
    }

    if (!options->json) {
        for (const bminor::Diagnostic& diagnostic : diagnostics) {
            std::cerr << diagnostic << '\n';
        }
    }
    const bool hasErrors = std::any_of(diagnostics.begin(), diagnostics.end(),
                                       [](const bminor::Diagnostic& diagnostic) {
                                           return diagnostic.severity == bminor::Severity::Error;
                                       });
    return hasErrors ? exitSourceErrors : EXIT_SUCCESS;
}

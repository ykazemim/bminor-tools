#pragma once

#include "symbols.hpp"

namespace bminor {

struct CompletionItem {
    std::string name;
    std::string kind;
    std::string type;
};

std::string_view symbolKindName(SymbolKind kind);
std::string symbolTypeName(const Symbol& symbol);

// Lines and UTF-8 character columns start at one. The returned offset is in bytes.
std::optional<std::size_t> cursorOffset(std::string_view text, int line, int column);

std::vector<CompletionItem> complete(const std::vector<Token>& tokens, const SymbolTable& symbols,
                                     std::size_t offset);
const Symbol* hover(const std::vector<Token>& tokens, const SymbolTable& symbols,
                    std::size_t offset);

} // namespace bminor

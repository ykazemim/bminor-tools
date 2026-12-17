#pragma once

#include "symbols.hpp"

namespace bminor {

bool acceptsArgument(const Type& parameter, const Type& argument);

void checkTypes(Program& program, SymbolTable& symbols, std::vector<Diagnostic>& diagnostics,
                const std::vector<Token>& tokens);

} // namespace bminor

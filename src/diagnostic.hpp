#pragma once

#include "source.hpp"

#include <ostream>
#include <string>
#include <vector>

namespace bminor {

enum class Severity { Error, Warning, Info };

struct Diagnostic {
    SourceLocation location;
    std::string message;
    Severity severity = Severity::Error;
    std::size_t length = 0;
};

std::ostream& operator<<(std::ostream& out, const Diagnostic& diagnostic);

void writeDiagnosticsJson(std::ostream& out, const std::vector<Diagnostic>& diagnostics);

void sortByLocation(std::vector<Diagnostic>& diagnostics);

} // namespace bminor

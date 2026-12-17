#include "diagnostic.hpp"

#include "json.hpp"

#include <algorithm>

namespace bminor {

namespace {

std::string_view severityName(Severity severity) {
    switch (severity) {
    case Severity::Error:
        return "error";
    case Severity::Warning:
        return "warning";
    case Severity::Info:
        return "info";
    }
    return "error";
}

} // namespace

std::ostream& operator<<(std::ostream& out, const Diagnostic& diagnostic) {
    const SourceLocation& location = diagnostic.location;
    return out << location.file << ':' << location.line << ':' << location.column << ": "
               << severityName(diagnostic.severity) << ": " << diagnostic.message;
}

void writeDiagnosticsJson(std::ostream& out, const std::vector<Diagnostic>& diagnostics) {
    out << '[';
    bool first = true;
    for (const Diagnostic& diagnostic : diagnostics) {
        out << (first ? "\n" : ",\n") << "  {\"severity\":";
        first = false;
        writeJsonString(out, severityName(diagnostic.severity));
        out << ",\"message\":";
        writeJsonString(out, diagnostic.message);
        out << ",\"file\":";
        writeJsonString(out, diagnostic.location.file);
        out << ",\"line\":" << diagnostic.location.line
            << ",\"column\":" << diagnostic.location.column << ",\"length\":" << diagnostic.length
            << '}';
    }
    out << (first ? "" : "\n") << "]\n";
}

void sortByLocation(std::vector<Diagnostic>& diagnostics) {
    std::stable_sort(diagnostics.begin(), diagnostics.end(),
                     [](const Diagnostic& a, const Diagnostic& b) {
                         return a.location.offset < b.location.offset;
                     });
}

} // namespace bminor

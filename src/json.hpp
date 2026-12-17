#pragma once

#include <ostream>
#include <string_view>

namespace bminor {

void writeJsonString(std::ostream& out, std::string_view value);

} // namespace bminor

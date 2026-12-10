#pragma once

// the window's search field:
//   timeout db            both words
//   "connection refused"  phrase
//   -debug                without
//   timeout | refused     either (one group)
//   status>=500           field condition like --where

#include "inspector.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace fastlog::inspect {

struct SearchTerm {
    enum class Kind : uint8_t { All, Any, Not, Field };
    Kind kind = Kind::All;
    std::string text; // for Field: as typed
    int group = -1; // only group 0 is used for now
};

struct ParsedSearch {
    std::vector<SearchTerm> terms;
    std::string error; // e.g. a second "|" group
};

ParsedSearch parse_search(std::string_view text, Options& o);

// for removing one term from the field
std::string join_search(const std::vector<SearchTerm>& terms);

std::string term_label(const SearchTerm& t);

} // namespace fastlog::inspect

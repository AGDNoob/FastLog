#pragma once

// The search field of the window: several words, all of which a line must
// contain, with a few additions:
//
//   timeout db            both words, anywhere in the line
//   "connection refused"  the phrase
//   -debug                lines without "debug"
//   timeout | refused     either of them (one such group)
//   status>=500           a field condition, as with --where
//
// parse_search() turns the text into the criteria of Options; the terms are
// also kept for showing them (as chips) and for removing one of them.

#include "inspector.hpp"

#include <string>
#include <string_view>
#include <vector>

namespace fastlog::inspect {

struct SearchTerm {
    enum class Kind : uint8_t { All, Any, Not, Field };
    Kind kind = Kind::All;
    std::string text; // the word or phrase; for Field the condition as typed
    int group = -1;   // Any: which "a | b" group (only group 0 is used)
};

struct ParsedSearch {
    std::vector<SearchTerm> terms;
    std::string error; // something that is not used, e.g. a second "|" group
};

// Fills o.search (the "|" group), o.all_of, o.exclude and o.where.
ParsedSearch parse_search(std::string_view text, Options& o);

// The search text for `terms` (to remove one term from the field).
std::string join_search(const std::vector<SearchTerm>& terms);

// How a term is shown: "timeout", "\"connection refused\"", "-debug",
// "status>=500".
std::string term_label(const SearchTerm& t);

} // namespace fastlog::inspect

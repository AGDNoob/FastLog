#pragma once

// Field conditions (--where): "status>=500", "user=alice", "msg~timeout",
// "latency_ms>250", "trace_id" (field present).
//
// A field is found in the line as key=value, key: value or "key": value
// (JSON), so the same condition works for logfmt, JSON lines and most
// key/value formats. Values may be quoted. Numbers compare as numbers
// (a unit after the number is ignored: "250ms" > 200); everything else
// compares as text, case-insensitively for = and !=.

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace fastlog::inspect {

struct FieldCond {
    enum class Op { Exists, Eq, Ne, Lt, Le, Gt, Ge, Contains, NotContains };
    std::string key;
    Op op = Op::Exists;
    std::string value;
    double number = 0;
    bool numeric = false; // value is a number
};

// Parses "key OP value". false + `error` if it isn't one.
bool parse_field_cond(const std::string& expr, FieldCond& out, std::string& error);

// The value of `key` in the line, or false if the line has no such field.
bool find_field(const char* p, size_t n, const std::string& key, std::string_view& value) noexcept;

bool eval_field(const FieldCond& c, const char* p, size_t n) noexcept;

// The fields of a line, in order: the members of a JSON object (from the
// first "{" on; nested objects and arrays as their text), or else its
// key=value pairs (logfmt). Empty if there are fewer than two.
std::vector<std::pair<std::string, std::string>> line_fields(std::string_view line);

// Leading number of `s` ("250ms" -> 250). false if `s` doesn't start with one.
bool leading_number(std::string_view s, double& v) noexcept;

} // namespace fastlog::inspect

#pragma once

// --where: "status>=500", "user=alice", "msg~timeout", "trace_id" (present).
// key=value, key: value or json "key": value. numbers compare as numbers
// ("250ms" > 200 works), the rest as text, = and != ignore case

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
    bool numeric = false;
};

bool parse_field_cond(const std::string& expr, FieldCond& out, std::string& error);

bool find_field(const char* p, size_t n, const std::string& key, std::string_view& value) noexcept;

bool eval_field(const FieldCond& c, const char* p, size_t n) noexcept;

// json members (from the first "{", nested stuff as text) or logfmt pairs.
// empty if fewer than two
std::vector<std::pair<std::string, std::string>> line_fields(std::string_view line);

// "250ms" -> 250
bool leading_number(std::string_view s, double& v) noexcept;

} // namespace fastlog::inspect

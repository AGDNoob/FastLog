#pragma once

// -f: like tail -f | grep with all the filters

#include "../analyzer.hpp"
#include "report.hpp"

#include <cstdint>
#include <functional>
#include <vector>

namespace fastlog::cli {

// checks 4x per second. shorter file = truncated/rotated, read from the start.
// only returns 2 if nothing could be opened, or 0 when tick() says stdin ended
// or after ctrl+c
int follow(const std::vector<InputEntry>& files, const inspect::Query& query, const Config& cfg, uint64_t tail,
           const std::function<bool()>& tick = {});

} // namespace fastlog::cli

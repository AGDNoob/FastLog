#pragma once

// -f / --follow: keeps watching files and prints selected lines as they are
// written, like `tail -f | grep`, but with all of FastLog's filters.

#include "../analyzer.hpp"
#include "report.hpp"

#include <cstdint>
#include <vector>

namespace fastlog::cli {

// Prints the last `tail` selected lines of each file, then every newly
// written selected line. Checks the files four times a second; a file that
// gets shorter (truncated or replaced by log rotation) is read again from
// the start. Runs until the process is stopped; returns only if no file
// could be opened (exit code 2).
int follow(const std::vector<InputEntry>& files, const inspect::Query& query, const Config& cfg, uint64_t tail);

} // namespace fastlog::cli

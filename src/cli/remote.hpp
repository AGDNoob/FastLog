#pragma once
// CLI with ssh:// paths: run the same command on the server, output comes back

#include <string>
#include <vector>

namespace fastlog::cli {

// all paths must be on the same server
int run_on_server(const std::vector<std::string>& args, const std::string& user, bool color);

// --agent: exit when the connection closes, half the cores unless -j
void agent_mode_started();

int remove_agent_main(const std::string& url, const std::string& user);

} // namespace fastlog::cli

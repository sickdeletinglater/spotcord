#pragma once

#include <string>
#include <vector>

namespace spotcord {

struct TokenSourceInfo {
    std::string id;
    std::string label;
    bool desktopClient = false;
};

// What one local storage folder yielded. `encrypted` is set when the folder
// holds token entries this app cannot read because the client sealed them,
// which is a different answer from "there is no token here".
struct TokenScan {
    std::vector<std::string> tokens;
    bool encrypted = false;
};

// Every place on this machine that could hold a Discord session token: the
// desktop clients first, then the browsers that are actually installed.
std::vector<TokenSourceInfo> listTokenSources();

// Token-shaped strings found in one source, de-duplicated and in file order.
TokenScan scanTokenSource(const std::string& id);

} // namespace spotcord

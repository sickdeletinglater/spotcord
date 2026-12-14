// Automatic token import reads Chromium's Local Storage and the Windows data
// protection API, neither of which this build has: on Linux and macOS the
// sources list is empty so the wizard asks for a token to be pasted instead.

#include "browsertoken.h"

namespace spotcord {

std::vector<TokenSourceInfo> listTokenSources()
{
    return {};
}

TokenScan scanTokenSource(const std::string&)
{
    return TokenScan{};
}

} // namespace spotcord

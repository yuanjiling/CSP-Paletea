#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace cspdp {

struct LocalNetAddress {
    std::string ip;
    std::string label;     // e.g. "Tailscale", "局域网", "本机"
    bool        isTailscale = false;
    bool        isLan       = false;
};

// Discovers active local IPv4 addresses sorted by best remote reachability:
//   1) Tailscale CGNAT (100.64.0.0/10)
//   2) Private LAN (192.168.x.x, 10.x.x.x, 172.16-31.x.x)
//   3) Loopback (127.0.0.1)
std::vector<LocalNetAddress> detectLocalShareableIPs();

// Picks the single best shareable IP for displaying/copying in the Room Banner
LocalNetAddress pickBestShareableIP();

// Parses smart input like "100.88.12.3:27750" or "192.168.1.5" into host + optional port
bool parseHostAndOptionalPort(const std::string& rawInput, std::string& outHost, uint16_t& inOutPort);

// Parses both direct addresses ("100.88.12.3:27750") and multi-room server addresses ("draw.example.com:27750/4829")
bool parseRoomAddress(const std::string& rawInput, std::string& outHost, uint16_t& inOutPort, std::string& outRoomId);

// Auto-locates a saved `.clip` file on disk matching a CSP document title (e.g. "角色立绘.clip" or "角色立绘")
// by searching Windows Recent (.lnk via IShellLinkW), CSPPaletea_Projects, Desktop/Documents/Downloads,
// and optional extra search directories. Returns true if an existing `.clip` file (<= 256MB) was found.
bool autoLocateClipFileByTitle(const std::string& docTitleUtf8,
                               std::wstring& outPath,
                               size_t& outBytes,
                               const std::vector<std::wstring>& extraDirs = {});

} // namespace cspdp

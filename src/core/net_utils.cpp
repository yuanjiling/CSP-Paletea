#include "csp_paletea/net_utils.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <objbase.h>
#include <algorithm>
#include <cctype>
#include <cwctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <unordered_set>

namespace cspdp {

namespace {

bool isCgnatIPv4(uint8_t a, uint8_t b) {
    // RFC 6598 CGNAT range: 100.64.0.0/10 (100.64.0.0 - 100.127.255.255)
    return (a == 100 && b >= 64 && b <= 127);
}

bool isBenchmarkProxyIPv4(uint8_t a, uint8_t b) {
    // RFC 2544 range: 198.18.0.0/15, widely used by Clash / Mihomo / sing-box FakeIP & TUN
    return (a == 198 && (b == 18 || b == 19));
}

bool isPrivateLanIPv4(uint8_t a, uint8_t b) {
    if (a == 192 && b == 168) return true;
    if (a == 10) return true;
    if (a == 172 && b >= 16 && b <= 31) return true;
    return false;
}

std::string toLowerAscii(std::string s) {
    for (char& ch : s) {
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    }
    return s;
}

bool containsAny(const std::string& haystack, std::initializer_list<const char*> needles) {
    for (const char* n : needles) {
        if (n && n[0] && haystack.find(n) != std::string::npos) return true;
    }
    return false;
}

std::string wideToUtf8Net(const wchar_t* ws) {
    if (!ws || !ws[0]) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, ws, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string out(static_cast<size_t>(n - 1), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, -1, out.data(), n - 1, nullptr, nullptr);
    return out;
}

bool parseIPv4Octets(const std::string& ip, uint8_t& a, uint8_t& b, uint8_t& c, uint8_t& d) {
    IN_ADDR addr{};
    if (inet_pton(AF_INET, ip.c_str(), &addr) != 1) return false;
    const uint32_t ipNet = addr.s_addr;
    a = static_cast<uint8_t>(ipNet & 0xFF);
    b = static_cast<uint8_t>((ipNet >> 8) & 0xFF);
    c = static_cast<uint8_t>((ipNet >> 16) & 0xFF);
    d = static_cast<uint8_t>((ipNet >> 24) & 0xFF);
    return true;
}

} // namespace

bool classifyLocalAdapterIPv4(const std::string& ip,
                              const std::string& friendlyNameUtf8,
                              const std::string& descriptionUtf8,
                              LocalNetAddress& outAddr,
                              int& outPriority) {
    uint8_t a = 0, b = 0, c = 0, d = 0;
    if (!parseIPv4Octets(ip, a, b, c, d)) return false;

    // Exclude unspecified, loopback, APIPA link-local, multicast/reserved, and proxy FakeIP TUN range
    if (a == 0 || a == 127 || (a == 169 && b == 254) || a >= 224 || isBenchmarkProxyIPv4(a, b)) {
        return false;
    }

    const std::string meta = toLowerAscii(friendlyNameUtf8 + " " + descriptionUtf8);

    // 1. Cloudflare WARP special handling:
    //    - Zero Trust / private WARP (100.64.0.0/10, e.g. 100.96.x.x) is routable inside team mesh -> allow
    //    - Consumer outbound WARP (e.g. 172.16.0.2) is NOT directly reachable by peers -> exclude
    if (containsAny(meta, {"cloudflare", "warp"})) {
        if (isCgnatIPv4(a, b)) {
            outAddr = LocalNetAddress{ip, "WARP 私网", false, true, false};
            outPriority = 20;
            return true;
        }
        return false;
    }

    // 2. Explicit overlay / virtual LAN VPN whitelist (highest priority)
    if (containsAny(meta, {"tailscale", "headscale"})) {
        outAddr = LocalNetAddress{ip, "Tailscale", true, true, false};
        outPriority = 10;
        return true;
    }
    if (containsAny(meta, {"zerotier"})) {
        outAddr = LocalNetAddress{ip, "ZeroTier", false, true, false};
        outPriority = 11;
        return true;
    }
    if (containsAny(meta, {"radmin"})) {
        outAddr = LocalNetAddress{ip, "Radmin VPN", false, true, false};
        outPriority = 12;
        return true;
    }
    if (containsAny(meta, {"easytier"})) {
        outAddr = LocalNetAddress{ip, "EasyTier", false, true, false};
        outPriority = 13;
        return true;
    }
    if (containsAny(meta, {"netbird"})) {
        outAddr = LocalNetAddress{ip, "NetBird", false, true, false};
        outPriority = 14;
        return true;
    }
    if (containsAny(meta, {"wireguard"})) {
        outAddr = LocalNetAddress{ip, "WireGuard", false, true, false};
        outPriority = 15;
        return true;
    }
    if (containsAny(meta, {"hamachi"})) {
        outAddr = LocalNetAddress{ip, "Hamachi", false, true, false};
        outPriority = 16;
        return true;
    }
    if (containsAny(meta, {"oraybox", "orayvpn", "pgyvpn", "pgy", "oray", "\xe8\x92\xb2\xe5\x85\xac\xe8\x8b\xb1"})) {
        outAddr = LocalNetAddress{ip, "蒲公英", false, true, false};
        outPriority = 17;
        return true;
    }
    if (containsAny(meta, {"nebula"})) {
        outAddr = LocalNetAddress{ip, "Nebula", false, true, false};
        outPriority = 18;
        return true;
    }
    if (containsAny(meta, {"openvpn", "tap-windows"})) {
        outAddr = LocalNetAddress{ip, "OpenVPN", false, true, false};
        outPriority = 19;
        return true;
    }

    // 3. Exclude outbound proxy TUN adapters & local VM/WSL/container virtual switches
    if (containsAny(meta, {
            "clash", "mihomo", "metacubex", "sing-box", "sing-tun", "singbox",
            "v2ray", "xray", "nekoray", "flclash", "hiddify", "shadowsocks", "surge", "loon",
            "vmware", "vmnet", "virtualbox", "vbox", "hyper-v", "vethernet", "wsl",
            "docker", "podman", "kube", "npcap", "loopback", "teredo", "isatap",
            "bluetooth", "\xe8\x93\x9d\xe7\x89\x99"
        })) {
        return false;
    }

    // 4. Subnet-based fallback for unnamed/renamed overlay VPN adapters
    if (isCgnatIPv4(a, b)) {
        outAddr = LocalNetAddress{ip, "Tailscale", true, true, false};
        outPriority = 25;
        return true;
    }
    if (a == 26) {
        outAddr = LocalNetAddress{ip, "Radmin VPN", false, true, false};
        outPriority = 26;
        return true;
    }
    if (a == 25) {
        outAddr = LocalNetAddress{ip, "Hamachi", false, true, false};
        outPriority = 27;
        return true;
    }

    // 5. Private LAN (prefer standard 192.168.x.x slightly ahead of 10.x / 172.16-31.x)
    if (isPrivateLanIPv4(a, b)) {
        outAddr = LocalNetAddress{ip, "局域网", false, false, true};
        outPriority = (a == 192 && b == 168) ? 50 : 51;
        return true;
    }

    return false;
}

std::vector<LocalNetAddress> detectLocalShareableIPs() {
    WSADATA wsa{};
    const bool wsaOk = (WSAStartup(MAKEWORD(2, 2), &wsa) == 0);

    struct RankedAddr {
        LocalNetAddress addr;
        int             priority = 100;
        size_t          order    = 0;
    };
    std::vector<RankedAddr> ranked;
    std::unordered_set<std::string> seenIps;
    size_t seq = 0;

    auto tryAdd = [&](const std::string& ip, const std::string& friendly, const std::string& desc) {
        if (ip.empty() || seenIps.count(ip)) return;
        LocalNetAddress cand;
        int prio = 100;
        if (classifyLocalAdapterIPv4(ip, friendly, desc, cand, prio)) {
            seenIps.insert(ip);
            ranked.push_back(RankedAddr{std::move(cand), prio, seq++});
        }
    };

    // Primary path: GetAdaptersAddresses (provides adapter FriendlyName + Description + OperStatus)
    bool usedAdaptersApi = false;
    ULONG bufLen = 16 * 1024;
    std::vector<uint8_t> buf(bufLen);
    ULONG ret = ERROR_BUFFER_OVERFLOW;
    const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    for (int attempt = 0; attempt < 3; ++attempt) {
        buf.resize(bufLen);
        ret = GetAdaptersAddresses(AF_INET, flags, nullptr,
                                   reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()), &bufLen);
        if (ret != ERROR_BUFFER_OVERFLOW) break;
    }
    if (ret == NO_ERROR) {
        usedAdaptersApi = true;
        for (const auto* ad = reinterpret_cast<const IP_ADAPTER_ADDRESSES*>(buf.data());
             ad != nullptr; ad = ad->Next) {
            if (ad->OperStatus != IfOperStatusUp) continue;
            if (ad->IfType == IF_TYPE_SOFTWARE_LOOPBACK) continue;

            const std::string friendly = wideToUtf8Net(ad->FriendlyName);
            const std::string desc     = wideToUtf8Net(ad->Description);

            for (const auto* ua = ad->FirstUnicastAddress; ua != nullptr; ua = ua->Next) {
                if (!ua->Address.lpSockaddr || ua->Address.lpSockaddr->sa_family != AF_INET) continue;
                const auto* sin = reinterpret_cast<const sockaddr_in*>(ua->Address.lpSockaddr);
                char ipBuf[INET_ADDRSTRLEN] = {};
                if (!inet_ntop(AF_INET, &sin->sin_addr, ipBuf, sizeof(ipBuf))) continue;
                tryAdd(ipBuf, friendly, desc);
            }
        }
    }

    // Fallback path: Winsock SIO_GET_INTERFACE_LIST if GetAdaptersAddresses failed
    if (!usedAdaptersApi) {
        SOCKET s = socket(AF_INET, SOCK_DGRAM, 0);
        if (s != INVALID_SOCKET) {
            INTERFACE_INFO ifList[32]{};
            DWORD bytesReturned = 0;
            if (WSAIoctl(s, SIO_GET_INTERFACE_LIST, nullptr, 0,
                         ifList, sizeof(ifList), &bytesReturned, nullptr, nullptr) == 0) {
                const size_t count = bytesReturned / sizeof(INTERFACE_INFO);
                for (size_t i = 0; i < count; ++i) {
                    if ((ifList[i].iiFlags & IFF_UP) == 0) continue;
                    if ((ifList[i].iiFlags & IFF_LOOPBACK) != 0) continue;
                    if (ifList[i].iiAddress.Address.sa_family != AF_INET) continue;

                    const auto& sin = ifList[i].iiAddress.AddressIn;
                    char ipBuf[INET_ADDRSTRLEN] = {};
                    if (!inet_ntop(AF_INET, &sin.sin_addr, ipBuf, sizeof(ipBuf))) continue;
                    tryAdd(ipBuf, "", "");
                }
            }
            closesocket(s);
        }
    }

    if (wsaOk) {
        WSACleanup();
    }

    std::sort(ranked.begin(), ranked.end(), [](const RankedAddr& lhs, const RankedAddr& rhs) {
        if (lhs.priority != rhs.priority) return lhs.priority < rhs.priority;
        return lhs.order < rhs.order;
    });

    std::vector<LocalNetAddress> out;
    out.reserve(ranked.size() + 1);
    for (auto& r : ranked) {
        out.push_back(std::move(r.addr));
    }
    out.push_back(LocalNetAddress{"127.0.0.1", "本机", false, false, false});
    return out;
}

LocalNetAddress pickBestShareableIP() {
    auto list = detectLocalShareableIPs();
    return list.empty() ? LocalNetAddress{"127.0.0.1", "本机", false, false, false} : list.front();
}

bool parseRoomAddress(const std::string& rawInput, std::string& outHost, uint16_t& inOutPort, std::string& outRoomId) {
    outRoomId.clear();
    // Trim whitespace
    size_t start = 0;
    while (start < rawInput.size() && std::isspace(static_cast<unsigned char>(rawInput[start]))) ++start;
    size_t end = rawInput.size();
    while (end > start && std::isspace(static_cast<unsigned char>(rawInput[end - 1]))) --end;
    if (start >= end) return false;

    std::string s = rawInput.substr(start, end - start);
    // Strip trailing "(Tailscale)" or "(局域网)" annotations if pasted directly from banner
    size_t spPos = s.find(' ');
    if (spPos != std::string::npos) {
        s = s.substr(0, spPos);
    }
    // Strip optional scheme prefix (e.g. paletea:// or tcp://)
    size_t schemePos = s.find("://");
    if (schemePos != std::string::npos) {
        s = s.substr(schemePos + 3);
    }

    // Split optional "/roomId" suffix
    size_t slashPos = s.find('/');
    if (slashPos != std::string::npos) {
        outRoomId = s.substr(slashPos + 1);
        while (!outRoomId.empty() && outRoomId.back() == '/') outRoomId.pop_back();
        s = s.substr(0, slashPos);
    }

    size_t colonPos = s.rfind(':');
    if (colonPos != std::string::npos && s.find(':') == colonPos) {
        std::string hostPart = s.substr(0, colonPos);
        std::string portPart = s.substr(colonPos + 1);
        int p = std::atoi(portPart.c_str());
        if (!hostPart.empty() && p > 0 && p <= 65535) {
            outHost   = hostPart;
            inOutPort = static_cast<uint16_t>(p);
            return true;
        }
    }

    outHost = s;
    return !outHost.empty();
}

bool parseHostAndOptionalPort(const std::string& rawInput, std::string& outHost, uint16_t& inOutPort) {
    std::string ignoredRoomId;
    return parseRoomAddress(rawInput, outHost, inOutPort, ignoredRoomId);
}

namespace {

std::wstring utf8ToWideNet(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

std::wstring toLowerW(std::wstring s) {
    for (auto& ch : s) ch = static_cast<wchar_t>(towlower(ch));
    return s;
}

std::wstring extractCleanClipStem(const std::string& docTitleUtf8) {
    std::wstring w = utf8ToWideNet(docTitleUtf8);
    // Strip trailing zoom/tab annotations like " (100%)" or " *"
    size_t spParen = w.find(L" (");
    if (spParen != std::wstring::npos) w.resize(spParen);
    while (!w.empty() && (w.back() == L' ' || w.back() == L'*' || w.back() == L'\t')) w.pop_back();
    size_t start = 0;
    while (start < w.size() && (w[start] == L' ' || w[start] == L'\t')) ++start;
    w = w.substr(start);
    if (w.empty()) return {};

    std::filesystem::path p(w);
    std::wstring fname = p.filename().wstring();
    std::wstring low = toLowerW(fname);
    if (low.size() > 5 && low.compare(low.size() - 5, 5, L".clip") == 0) {
        fname.resize(fname.size() - 5);
    }
    return fname;
}

bool resolveShortcutTarget(const std::wstring& lnkPath, std::wstring& outTarget) {
    IShellLinkW* psl = nullptr;
    HRESULT hr = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_IShellLinkW, reinterpret_cast<void**>(&psl));
    if (FAILED(hr) || !psl) return false;
    IPersistFile* ppf = nullptr;
    bool ok = false;
    if (SUCCEEDED(psl->QueryInterface(IID_IPersistFile, reinterpret_cast<void**>(&ppf))) && ppf) {
        if (SUCCEEDED(ppf->Load(lnkPath.c_str(), STGM_READ))) {
            wchar_t target[MAX_PATH] = {};
            WIN32_FIND_DATAW wfd{};
            if (SUCCEEDED(psl->GetPath(target, MAX_PATH, &wfd, SLGP_RAWPATH)) && target[0]) {
                outTarget = target;
                ok = true;
            }
        }
        ppf->Release();
    }
    psl->Release();
    return ok;
}

} // namespace

bool autoLocateClipFileByTitle(const std::string& docTitleUtf8,
                               std::wstring& outPath,
                               size_t& outBytes,
                               const std::vector<std::wstring>& extraDirs) {
    outPath.clear();
    outBytes = 0;
    const std::wstring stem = extractCleanClipStem(docTitleUtf8);
    if (stem.empty()) return false;
    const std::wstring stemLow = toLowerW(stem);

    namespace fs = std::filesystem;
    std::error_code ec;
    fs::path bestPath;
    size_t bestBytes = 0;
    fs::file_time_type bestTime{};
    bool found = false;

    auto considerCandidate = [&](const fs::path& p) {
        if (p.empty()) return;
        std::wstring extLow = toLowerW(p.extension().wstring());
        if (extLow != L".clip") return;
        if (!fs::is_regular_file(p, ec)) return;
        auto sz = fs::file_size(p, ec);
        if (ec || sz == 0 || sz > 256ULL * 1024ULL * 1024ULL) return;
        auto ft = fs::last_write_time(p, ec);
        if (!found || ft > bestTime) {
            bestPath  = p;
            bestBytes = static_cast<size_t>(sz);
            bestTime  = ft;
            found     = true;
        }
    };

    // 1. Check explicit extra directories (used by tests & custom locations)
    for (const auto& dir : extraDirs) {
        if (dir.empty() || !fs::exists(dir, ec)) continue;
        considerCandidate(fs::path(dir) / (stem + L".clip"));
    }

    // 2. Check Windows Shell Recent (.lnk) — catches .clip opened from ANY drive/folder!
    HRESULT comHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    const bool didComInit = (comHr == S_OK || comHr == S_FALSE);
    wchar_t recentDir[MAX_PATH] = {};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_RECENT, nullptr, 0, recentDir)) && recentDir[0]) {
        for (const auto& entry : fs::directory_iterator(recentDir, fs::directory_options::skip_permission_denied, ec)) {
            if (ec) break;
            std::wstring fnLow = toLowerW(entry.path().filename().wstring());
            if (fnLow.size() < 5 || fnLow.compare(fnLow.size() - 4, 4, L".lnk") != 0) continue;
            if (fnLow.find(stemLow) == std::wstring::npos) continue;
            std::wstring target;
            if (resolveShortcutTarget(entry.path().wstring(), target)) {
                fs::path tp(target);
                std::wstring tStemLow = toLowerW(tp.stem().wstring());
                if (tStemLow == stemLow) {
                    considerCandidate(tp);
                }
            }
        }
    }
    if (didComInit) CoUninitialize();

    // 3. Check standard user artwork folders (Documents, CSPPaletea_Projects, Desktop, Downloads)
    auto checkSpecialFolder = [&](int csidl, const wchar_t* sub) {
        wchar_t buf[MAX_PATH] = {};
        if (SUCCEEDED(SHGetFolderPathW(nullptr, csidl, nullptr, 0, buf)) && buf[0]) {
            fs::path base(buf);
            if (sub && sub[0]) base /= sub;
            considerCandidate(base / (stem + L".clip"));
        }
    };
    checkSpecialFolder(CSIDL_PERSONAL, L"CSPPaletea_Projects");
    checkSpecialFolder(CSIDL_PERSONAL, nullptr);
    checkSpecialFolder(CSIDL_DESKTOPDIRECTORY, nullptr);
    wchar_t profileBuf[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"USERPROFILE", profileBuf, MAX_PATH) > 0) {
        considerCandidate(fs::path(profileBuf) / L"Downloads" / (stem + L".clip"));
    }

    if (!found) return false;
    outPath  = bestPath.wstring();
    outBytes = bestBytes;
    return true;
}

} // namespace cspdp

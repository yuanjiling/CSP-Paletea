#include "csp_paletea/net_utils.h"

#include <winsock2.h>
#include <ws2tcpip.h>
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

namespace cspdp {

namespace {

bool isTailscaleIPv4(uint8_t a, uint8_t b) {
    // Tailscale uses RFC 6598 CGNAT range: 100.64.0.0/10 (100.64.0.0 - 100.127.255.255)
    return (a == 100 && b >= 64 && b <= 127);
}

bool isPrivateLanIPv4(uint8_t a, uint8_t b) {
    if (a == 192 && b == 168) return true;
    if (a == 10) return true;
    if (a == 172 && b >= 16 && b <= 31) return true;
    return false;
}

} // namespace

std::vector<LocalNetAddress> detectLocalShareableIPs() {
    WSADATA wsa{};
    const bool wsaOk = (WSAStartup(MAKEWORD(2, 2), &wsa) == 0);

    std::vector<LocalNetAddress> tailscaleList;
    std::vector<LocalNetAddress> lanList;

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
                const uint32_t ipNet = sin.sin_addr.s_addr;
                const uint8_t a = static_cast<uint8_t>(ipNet & 0xFF);
                const uint8_t b = static_cast<uint8_t>((ipNet >> 8) & 0xFF);
                if (a == 0 || a == 127 || (a == 169 && b == 254)) continue;

                char ipBuf[INET_ADDRSTRLEN] = {};
                if (!inet_ntop(AF_INET, &sin.sin_addr, ipBuf, sizeof(ipBuf))) continue;

                if (isTailscaleIPv4(a, b)) {
                    tailscaleList.push_back(LocalNetAddress{ipBuf, "Tailscale", true, false});
                } else if (isPrivateLanIPv4(a, b)) {
                    lanList.push_back(LocalNetAddress{ipBuf, "局域网", false, true});
                }
            }
        }
        closesocket(s);
    }

    if (wsaOk) {
        WSACleanup();
    }

    std::vector<LocalNetAddress> out;
    for (auto& x : tailscaleList) out.push_back(std::move(x));
    for (auto& x : lanList) out.push_back(std::move(x));
    out.push_back(LocalNetAddress{"127.0.0.1", "本机", false, false});
    return out;
}

LocalNetAddress pickBestShareableIP() {
    auto list = detectLocalShareableIPs();
    return list.empty() ? LocalNetAddress{"127.0.0.1", "本机", false, false} : list.front();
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

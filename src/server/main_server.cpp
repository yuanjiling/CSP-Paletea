// Cross-platform (Windows & Linux) Multi-Room Server for CSP-Paletea (CSP茶绘).
//
// Linux build example (zero external dependencies):
//   g++ -std=c++17 -O2 -pthread -Iinclude \
//     src/core/protocol.cpp src/core/canvas_engine.cpp \
//     src/core/room_server.cpp src/core/multi_room_server.cpp \
//     src/server/main_server.cpp -o csp-paletea-drawpile-server
//
// CLI flags:
//   --port <port>             TCP port to listen on (default: 27750)
//   --max-rooms <count>       Maximum concurrent rooms (default: 4)
//   --idle-minutes <minutes>  Auto-reap empty rooms after N minutes (default: 60, 0 = never)
//   --max-canvas <px>         Max canvas width/height (default: 8192)

#include "csp_paletea/multi_room_server.h"

#include <atomic>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <string>
#include <thread>

namespace {

std::atomic<bool> g_stopRequested{false};

void handleSignal(int) {
    g_stopRequested.store(true);
}

void printUsage(const char* executable, size_t defaultMaxRooms) {
    std::cout << "CSPPaleteaServer - Multi-room collaborative drawing server\n"
              << "Usage:\n"
              << "  " << executable << " [--port 27750] [--max-rooms " << defaultMaxRooms
              << "] [--idle-minutes 60] [--max-canvas 8192] [--interactive]\n";
}

bool promptNumber(const char* label, unsigned& value, unsigned maximum) {
    for (std::string input;;) {
        std::cout << label << " [" << value << "]: " << std::flush;
        if (!std::getline(std::cin, input)) return false;
        const size_t first = input.find_first_not_of(" \t\r");
        if (first == std::string::npos) return true;

        unsigned candidate = 0;
        const char* end = input.data() + input.find_last_not_of(" \t\r") + 1;
        const auto result = std::from_chars(input.data() + first, end, candidate);
        if (result.ec == std::errc{} && result.ptr == end && candidate >= 1 && candidate <= maximum) {
            value = candidate;
            return true;
        }
        std::cout << "Enter a whole number from 1 to " << maximum << ".\n";
    }
}

} // namespace

int main(int argc, char** argv) {
    cspdp::MultiRoomServerConfig cfg;
    cfg.port               = cspdp::kDefaultPort;
    cfg.idleTimeoutSeconds = 60 * 60;
    cfg.maxCanvasSize      = 8192;
    cfg.verboseLog         = true;
    bool interactive = false;

    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            printUsage(argv[0], cfg.maxRooms);
            return 0;
        } else if (arg == "--interactive") {
            interactive = true;
        } else if (arg == "--port" && i + 1 < argc) {
            int p = std::atoi(argv[++i]);
            if (p > 0 && p <= 65535) cfg.port = static_cast<uint16_t>(p);
        } else if (arg == "--max-rooms" && i + 1 < argc) {
            int m = std::atoi(argv[++i]);
            if (m > 0 && m <= 256) cfg.maxRooms = static_cast<size_t>(m);
        } else if (arg == "--idle-minutes" && i + 1 < argc) {
            int mins = std::atoi(argv[++i]);
            if (mins >= 0) cfg.idleTimeoutSeconds = static_cast<int64_t>(mins) * 60;
        } else if (arg == "--max-canvas" && i + 1 < argc) {
            int px = std::atoi(argv[++i]);
            if (px >= 256 && px <= 8192) cfg.maxCanvasSize = static_cast<uint16_t>(px);
        }
    }

    if (interactive) {
        std::cout << "CSP Paletea Drawpile Server\n";
        unsigned port = cfg.port;
        unsigned maxRooms = static_cast<unsigned>(cfg.maxRooms);
        if (!promptNumber("TCP port", port, 65535) ||
            !promptNumber("Maximum simultaneous rooms", maxRooms, 256)) return 0;
        cfg.port = static_cast<uint16_t>(port);
        cfg.maxRooms = maxRooms;
    }

    std::signal(SIGINT, handleSignal);
    std::signal(SIGTERM, handleSignal);

    cspdp::MultiRoomServer server;
    std::string err;
    if (!server.start(cfg, &err)) {
        std::cerr << "[CSPPaleteaServer] Failed to start: " << err << "\n";
        return 1;
    }

    std::cout << "[CSPPaleteaServer] Listening on 0.0.0.0:" << server.boundPort()
              << " (maxRooms=" << cfg.maxRooms
              << ", idleMinutes=" << (cfg.idleTimeoutSeconds / 60)
              << ", maxCanvas=" << cfg.maxCanvasSize << ")\n"
              << "[CSPPaleteaServer] Press Ctrl+C to stop.\n";

    while (!g_stopRequested.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    std::cout << "\n[CSPPaleteaServer] Shutting down...\n";
    server.stop();
    std::cout << "[CSPPaleteaServer] Stopped.\n";
    return 0;
}

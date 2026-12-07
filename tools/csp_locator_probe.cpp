// Offline read-only PE scanner that runs MMmmmoko's CustomAdjustmentLayer::Locate()
// against CLIPStudioPaint.exe to verify exact CSP 5.0.0 RVAs for RenderRows & NotifyChange.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "json/json.h"
#include "CustomAdjustmentLayer.h"

int main(int argc, char** argv) {
    std::string exePath = (argc > 1)
        ? argv[1]
        : "F:\\CSP\\CLIP STUDIO 1.5\\CLIP STUDIO PAINT\\CLIPStudioPaint.exe";

    std::ifstream ifs(exePath, std::ios::binary | std::ios::ate);
    if (!ifs) {
        std::cerr << "Failed to open: " << exePath << "\n";
        return 1;
    }
    const size_t fileSize = static_cast<size_t>(ifs.tellg());
    ifs.seekg(0);
    std::vector<uint8_t> raw(fileSize);
    ifs.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(fileSize));

    auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(raw.data());
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) {
        std::cerr << "Invalid DOS signature\n";
        return 2;
    }
    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(raw.data() + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) {
        std::cerr << "Invalid NT signature\n";
        return 3;
    }

    const uint32_t imageSize = nt->OptionalHeader.SizeOfImage;
    std::vector<uint8_t> image(imageSize, 0);
    const uint32_t hdrSize = std::min<uint32_t>(nt->OptionalHeader.SizeOfHeaders, static_cast<uint32_t>(fileSize));
    std::memcpy(image.data(), raw.data(), hdrSize);

    uint32_t textRva = 0, textSize = 0;
    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        if (sec->SizeOfRawData > 0 && sec->PointerToRawData + sec->SizeOfRawData <= fileSize &&
            sec->VirtualAddress + sec->SizeOfRawData <= imageSize) {
            std::memcpy(image.data() + sec->VirtualAddress, raw.data() + sec->PointerToRawData, sec->SizeOfRawData);
        }
        if (std::strncmp(reinterpret_cast<const char*>(sec->Name), ".text", 5) == 0) {
            textRva  = sec->VirtualAddress;
            textSize = sec->Misc.VirtualSize;
        }
    }

    const auto& excDir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    const uint32_t unwindRva  = excDir.VirtualAddress;
    const uint32_t unwindSize = excDir.Size;

    std::cout << "Loaded PE image: size=" << imageSize
              << " .text=0x" << std::hex << textRva << "+0x" << textSize
              << " .pdata=0x" << unwindRva << "+0x" << unwindSize << std::dec << "\n";

    Json::Value entries;
    std::ostringstream log;
    bool ok = CustomAdjustmentLayer::Locate(
        image.data(), imageSize, textRva, textSize, unwindRva, unwindSize, entries, log);

    std::cout << log.str();
    if (!ok) {
        std::cerr << "[FAIL] CustomAdjustmentLayer::Locate failed!\n";
        return 4;
    }

    std::cout << "=== VERIFIED CSP 5.0.0 CUSTOM ADJUSTMENT RVAs ===\n";
    for (const auto& name : entries.getMemberNames()) {
        std::cout << "  " << name << " = 0x" << std::hex << entries[name].asUInt64()
                  << " (" << std::dec << entries[name].asUInt64() << ")\n";
    }
    return 0;
}

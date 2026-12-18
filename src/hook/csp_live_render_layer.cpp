#include "csp_paletea/csp_direct_raster_bridge.h"
#include "csp_paletea/csp_live_render_layer.h"
#include "csp_paletea/csp_native_bridge.h"

#include "NativeCode.h"

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <set>
#include <sstream>
#include <string>
#include <tuple>
#include <vector>

namespace cspdp {

namespace {

void writeLiveLog(const std::string& msg) {
    wchar_t tmp[MAX_PATH] = {};
    if (GetTempPathW(MAX_PATH, tmp) == 0) return;
    std::filesystem::path p = std::filesystem::path(tmp) / L"CSPPaletea.log";
    std::ofstream ofs(p, std::ios::app);
    if (ofs) ofs << "[CspBootstrap] " << msg << "\n";
}

bool buildCleanPeImageFromDisk(std::vector<uint8_t>& outImage, uint32_t expectedImageSize) {
    wchar_t exePath[MAX_PATH] = {};
    if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) == 0) return false;
    std::ifstream ifs(exePath, std::ios::binary | std::ios::ate);
    if (!ifs) return false;
    auto fileSize = ifs.tellg();
    if (fileSize <= 0 || fileSize > 512LL * 1024LL * 1024LL) return false;
    std::vector<uint8_t> raw(static_cast<size_t>(fileSize));
    ifs.seekg(0, std::ios::beg);
    ifs.read(reinterpret_cast<char*>(raw.data()), fileSize);
    if (!ifs) return false;

    if (raw.size() < sizeof(IMAGE_DOS_HEADER)) return false;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(raw.data());
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 ||
        static_cast<size_t>(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS64) > raw.size()) return false;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(raw.data() + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;

    const uint32_t imgSz = std::max<uint32_t>(expectedImageSize, static_cast<uint32_t>(nt->OptionalHeader.SizeOfImage));
    outImage.assign(imgSz, 0);
    const uint32_t hdrSz = std::min<uint32_t>(nt->OptionalHeader.SizeOfHeaders, static_cast<uint32_t>(raw.size()));
    std::memcpy(outImage.data(), raw.data(), std::min(hdrSz, imgSz));

    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        if (sec->SizeOfRawData == 0 || sec->PointerToRawData == 0) continue;
        if (static_cast<uint64_t>(sec->PointerToRawData) + sec->SizeOfRawData > raw.size()) continue;
        if (sec->VirtualAddress >= imgSz) continue;
        const uint32_t copyLen = std::min<uint32_t>(sec->SizeOfRawData, imgSz - sec->VirtualAddress);
        std::memcpy(outImage.data() + sec->VirtualAddress, raw.data() + sec->PointerToRawData, copyLen);
    }
    return true;
}

} // namespace

bool CspLiveRenderLayer::scanPeImage(const uint8_t* scanBase, uint32_t scanSize,
                                     uint32_t textRva, uint32_t textSize,
                                     uint32_t unwindRva, uint32_t unwindSize,
                                     CspBootstrapResult& out, std::string& outLog) {
    out = CspBootstrapResult{};
    std::ostringstream log;

    if (!scanBase || textRva >= scanSize || textSize > scanSize - textRva ||
        unwindRva >= scanSize || !unwindSize || unwindSize > scanSize - unwindRva ||
        (unwindSize % sizeof(NativeCode::FunctionRange)) != 0) {
        outLog = "Invalid PE image ranges";
        return false;
    }

    const auto* funcs = reinterpret_cast<const NativeCode::FunctionRange*>(scanBase + unwindRva);
    const NativeCode::Code code(scanBase, scanSize, textRva, textSize, funcs,
                                unwindSize / sizeof(NativeCode::FunctionRange));

    auto matchesStr = [&](uint32_t at, const char* s) {
        const size_t n = std::strlen(s);
        return at && n < scanSize - at && scanBase[at + n] == 0 && std::memcmp(scanBase + at, s, n) == 0;
    };

    // 1. ControllerRoot (stable across CSP 2.x / 3.x / 4.x / 5.0 / 5.2.1+)
    {
        const auto roots = code.Find(
            "40 53 48 83 EC 20 48 83 3D ?? ?? ?? ?? 00 48 8B D9 74 36 E8 ?? ?? ?? ?? "
            "8B C8 E8 ?? ?? ?? ?? 85 C0 75 2E 48 8B CB");
        if (roots.size() == 1) {
            out.controllerRootRva = code.Relative(roots.front() + 6, 3, 8);
        }
        if (!out.controllerRootRva) {
            log << "ControllerRoot missing (matches=" << roots.size() << "); ";
        }
    }

    // 2. Dynamic Command Tokens + CommandLookup + CommandDispatch
    // Note: "layerrasternew" opens the modal "New Raster Layer..." confirmation dialog!
    // Always prefer the silent, no-dialog Layer Palette commands:
    //   1) "layernew"           (0x01720001 - silent New Raster Layer, matches Layer Palette button)
    //   2) "layerrasterclornew" (0x01720002 - silent New Color Raster Layer, CSP's built-in spelling)
    uint32_t invertTokenRva = 0;
    uint32_t layerNewSilentTokRva = 0;
    uint32_t rasterColorSilentTokRva = 0;
    std::vector<std::string> seenFolderCmdNames;
    for (uint32_t at : code.Find("4C 8D 05 ?? ?? ?? ?? 48 8D 15 ?? ?? ?? ?? 48 8D 0D ?? ?? ?? ?? E9 ?? ?? ?? ??")) {
        const uint32_t strRva = code.Relative(at, 3, 7);
        const uint32_t tokRva = code.Relative(at + 14, 3, 7);
        if (!strRva || !tokRva) continue;

        if (!invertTokenRva && matchesStr(strRva, "layeradjustmentinvertnew")) {
            invertTokenRva = tokRva;
        }
        if (!layerNewSilentTokRva && matchesStr(strRva, "layernew")) {
            layerNewSilentTokRva = tokRva;
        } else if (!rasterColorSilentTokRva &&
                   (matchesStr(strRva, "layerrasterclornew") || matchesStr(strRva, "layerrastercolornew"))) {
            rasterColorSilentTokRva = tokRva;
        } else if (!out.folderNewTokenRva && (matchesStr(strRva, "layerfoldernew") ||
                                              matchesStr(strRva, "newlayerfolder") ||
                                              matchesStr(strRva, "layernewfolder") ||
                                              matchesStr(strRva, "layerfoldercreate") ||
                                              matchesStr(strRva, "layerfoldermake"))) {
            out.folderNewTokenRva = tokRva;
        } else if (!out.layerDeleteTokenRva && (matchesStr(strRva, "layerdelete") || matchesStr(strRva, "deletelayer"))) {
            out.layerDeleteTokenRva = tokRva;
        } else if (!out.layerMoveUpTokenRva && (matchesStr(strRva, "layerorderup") || matchesStr(strRva, "layermoveup"))) {
            out.layerMoveUpTokenRva = tokRva;
        } else if (!out.layerMoveDnTokenRva && (matchesStr(strRva, "layerorderdown") || matchesStr(strRva, "layermovedown"))) {
            out.layerMoveDnTokenRva = tokRva;
        } else if (!out.layerSelectUpTokenRva && (matchesStr(strRva, "layerselectupperlayer") ||
                                                  matchesStr(strRva, "layerselectupper") ||
                                                  matchesStr(strRva, "layerselectup") ||
                                                  matchesStr(strRva, "selectupperlayer") ||
                                                  matchesStr(strRva, "layerup"))) {
            out.layerSelectUpTokenRva = tokRva;
        } else if (!out.layerSelectDnTokenRva && (matchesStr(strRva, "layerselectlowerlayer") ||
                                                  matchesStr(strRva, "layerselectlower") ||
                                                  matchesStr(strRva, "layerselectdown") ||
                                                  matchesStr(strRva, "selectlowerlayer") ||
                                                  matchesStr(strRva, "layerdown"))) {
            out.layerSelectDnTokenRva = tokRva;
        }

        if (!out.folderNewTokenRva && seenFolderCmdNames.size() < 12 && strRva < scanSize) {
            const char* sPtr = reinterpret_cast<const char*>(scanBase + strRva);
            const size_t maxLen = std::min<size_t>(64, scanSize - strRva);
            size_t slen = 0;
            while (slen < maxLen && sPtr[slen] >= 0x20 && sPtr[slen] < 0x7F) ++slen;
            if (slen >= 6 && slen < maxLen && sPtr[slen] == 0) {
                std::string cmdStr(sPtr, slen);
                if (cmdStr.find("folder") != std::string::npos || cmdStr.find("Folder") != std::string::npos) {
                    seenFolderCmdNames.push_back(std::move(cmdStr));
                }
            }
        }
    }
    out.rasterNewTokenRva = layerNewSilentTokRva ? layerNewSilentTokRva : rasterColorSilentTokRva;

    if (invertTokenRva) {
        uint32_t lookup = 0;
        uint32_t dispatch = 0;
        bool ambiguous = false;
        // 41 8B C7 on CSP <=5.0, 41 8B C4 on CSP 5.2.1+
        for (uint32_t at : code.Find("48 8D 0D ?? ?? ?? ?? E8 ?? ?? ?? ?? 8B C8 E8 ?? ?? ?? ?? 41 8B ?? E9 ?? ?? ?? ??")) {
            if (code.Relative(at, 3, 7) != invertTokenRva) continue;
            if (dispatch) {
                ambiguous = true;
                break;
            }
            lookup = code.Call(at + 7);
            dispatch = code.Call(at + 14);
        }
        if (!ambiguous && lookup && dispatch &&
            code.Match(dispatch, "33 D2 E9 ?? ?? ?? ??") &&
            code.Match(code.Relative(dispatch + 2, 1, 5),
                       "48 83 EC 28 48 8B 05 ?? ?? ?? ?? 48 85 C0 74 ?? "
                       "83 3D ?? ?? ?? ?? 00 7F ?? 85 C9 74 ?? 45 33 C9 44 8B C2 8B D1 48 8B C8 E8")) {
            out.commandLookupRva   = lookup;
            out.commandDispatchRva = dispatch;
        } else {
            log << "CommandDispatch validation failed; ";
        }
    } else {
        log << "InvertCommandToken missing; ";
    }

    // 3. GetLayer + SubmitUndo + NotifyChange (supports both CSP <=5.0 and CSP 5.2.1+ MSVC codegen)
    {
        struct SelectedPat {
            const char* pattern;
            uint32_t callOff;
        };
        const SelectedPat selPats[] = {
            // CSP 2.x - 5.0.x
            {"48 8D 54 24 60 48 8B 0E E8 ?? ?? ?? ?? 90 0F 28 44 24 60 66 0F 7F 45 40", 8},
            // CSP 5.2.1+
            {"48 8D 55 ?? 48 8B 0F E8 ?? ?? ?? ?? 90 0F 28 45 ?? 66 0F 7F 44 24 ??", 7},
        };
        struct EditCallPat {
            const char* pattern;
            uint32_t callOff;
        };
        const EditCallPat editCallPats[] = {
            // CSP 2.x - 5.0.x
            {"44 89 64 24 20 4C 8D 8D ?? ?? ?? ?? 4C 8D 44 24 78 48 8D 55 50 48 8D 4D A0 E8 ?? ?? ?? ?? 90", 25},
            // CSP 5.2.1+ (rbp-relative arg4)
            {"44 89 7C 24 20 4C 8D 4D ?? 4C 8D 45 ?? 48 8D 54 24 ?? 48 8D 4C 24 ?? E8 ?? ?? ?? ??", 23},
            // CSP 5.2.1+ (rsp-relative arg4)
            {"44 89 7C 24 20 4C 8D 4D ?? 4C 8D 44 24 ?? 48 8D 54 24 ?? 48 8D 4C 24 ?? E8 ?? ?? ?? ??", 24},
        };

        std::set<std::tuple<uint32_t, uint32_t, uint32_t>> triples;
        for (const auto& sp : selPats) {
            for (uint32_t at : code.Find(sp.pattern)) {
                const uint32_t getLayer = code.Call(at + sp.callOff);
                const auto layerGetter = code.Containing(getLayer);
                const auto settings = code.Containing(at);
                if (!layerGetter.begin || !settings.begin) continue;
                if (code.Find("48 8B 89 00 01 00 00 48 85 C9", layerGetter.begin, layerGetter.end).size() != 1) {
                    continue;
                }

                std::set<uint32_t> editTargets;
                for (const auto& ep : editCallPats) {
                    for (uint32_t ec : code.Find(ep.pattern, settings.begin, settings.end)) {
                        const uint32_t target = code.Call(ec + ep.callOff);
                        if (target) editTargets.insert(target);
                    }
                }
                for (uint32_t et : editTargets) {
                    const auto editFn = code.Containing(et);
                    if (!editFn.begin) continue;

                    auto makes = code.Find("48 8D 55 ?? 48 8D 4D ?? E8 ?? ?? ?? ?? 90 49 8B D7 48 8B 4D ?? E8",
                                           editFn.begin, editFn.end);
                    if (makes.empty()) {
                        makes = code.Find("48 8D 55 ?? 48 8D 4D ?? E8 ?? ?? ?? ?? 90 48 8B D7 48 8B 4D ?? E8",
                                          editFn.begin, editFn.end);
                    }
                    const auto commits = code.Find("48 8D 55 ?? 48 8B 0E E8 ?? ?? ?? ?? EB ??",
                                                   editFn.begin, editFn.end);
                    auto refreshes = code.Find("48 8D 55 ?? 48 8D 4D ?? E8 ?? ?? ?? ?? 90 BF FF FF FF FF",
                                               editFn.begin, editFn.end);
                    if (refreshes.empty()) {
                        refreshes = code.Find("48 8D 55 ?? 48 8D 4D ?? E8 ?? ?? ?? ?? 90 48 8B 5D ?? BF FF FF FF FF",
                                              editFn.begin, editFn.end);
                    }
                    if (makes.size() == 1 && commits.size() == 1 && refreshes.size() == 1) {
                        const uint32_t su = code.Call(commits.front() + 7);
                        const uint32_t nc = code.Call(refreshes.front() + 8);
                        if (su && nc) {
                            triples.emplace(getLayer, su, nc);
                        }
                    }
                }
            }
        }

        if (triples.size() == 1) {
            std::tie(out.getLayerRva, out.submitUndoRva, out.notifyChangeRva) = *triples.begin();
        } else {
            log << "EditTransaction triple ambiguous/missing (unique=" << triples.size() << "); ";
        }
    }

    if (!out.hasCore()) {
        outLog = log.str();
        return false;
    }

    // 4. Native Layer Renaming + Dynamic LayerObject struct layout offsets (CSP <=5.0 & 5.2.1+)
    {
        // 4a. LayerNameVtable (via MakeItem -> itemCtor -> labelCtor)
        const auto creates = code.Find(
            "48 8B 03 44 89 70 08 48 8B 0B 48 83 C1 10 48 8B D5 E8 ?? ?? ?? ?? 48 8B 0B "
            "48 83 C1 48 8B D6 E8 ?? ?? ?? ?? 48 8B C3");
        if (creates.size() == 1) {
            const auto makeItem = code.Containing(creates.front());
            if (makeItem.begin && code.Match(makeItem.begin,
                    "48 89 5C 24 10 48 89 6C 24 18 48 89 4C 24 08 56 57 41 56 48 83 EC 30 "
                    "41 8B F1 49 8B E8 44 8B F2 48 8B D9 33 FF 89 7C 24 20 B9 C0 00 00 00 "
                    "E8 ?? ?? ?? ?? 48 89 44 24 28 48 85 C0 74 0B 48 8B C8 E8")) {
                const uint32_t itemCtor = code.Call(makeItem.begin + 64);
                if (itemCtor && code.Match(itemCtor,
                        "48 89 4C 24 08 53 48 83 EC 20 48 8B D9 48 8D 05 ?? ?? ?? ?? 48 89 01 48 83 C1 10 E8")) {
                    const uint32_t labelCtor = code.Call(itemCtor + 27);
                    if (labelCtor && code.Match(labelCtor,
                            "40 53 48 83 EC 20 48 8D 05 ?? ?? ?? ?? 48 8B D9 48 89 01 33 C0 48 89 41 08 48 89 41 10 E8")) {
                        out.layerNameVtableRva = code.Relative(labelCtor + 6, 3, 7);
                    }
                }
            }
        }

        // 4b. MenuResizeLabel (CSP <=5.0 stringSet path, then CSP 5.2.1+ direct signature)
        const auto stringSets = code.Find(
            "48 8B FA 48 C7 C3 FF FF FF FF 48 FF C3 80 3C 1A 00 75 F7 8B D3 E8 ?? ?? ?? ?? 45 33 C9 4C 8B C0");
        if (stringSets.size() == 1) {
            const uint32_t rz = code.Call(stringSets.front() + 21);
            const auto rzBody = code.Containing(rz);
            if (rzBody.begin && rzBody.begin == rz &&
                code.Match(rz, "48 89 5C 24 18 55 56 57 41 56 41 57 48 83 EC 60 4C 63 F2 48 8B F9") &&
                code.Find("44 89 77 18 33 D2 66 42 89 14 70", rzBody.begin, rzBody.end).size() == 1) {
                out.menuResizeLabelRva = rz;
            }
        }
        if (!out.menuResizeLabelRva) {
            const auto rz52 = code.Find(
                "48 89 5C 24 18 55 56 57 41 54 41 55 41 56 41 57 48 83 EC 40 "
                "4C 63 EA 48 8B D9 45 33 E4 45 8D 7D 01 48 C7 C6 FF FF FF FF BD 08 00 00 00 44 3B 79 1C");
            if (rz52.size() == 1) {
                const auto rzBody = code.Containing(rz52.front());
                if (rzBody.begin && rzBody.begin == rz52.front() &&
                    code.Find("44 89 6B 18 66 46 89 24 68", rzBody.begin, rzBody.end).size() == 1) {
                    out.menuResizeLabelRva = rz52.front();
                }
            }
        }

        // 4c. Serialized LayerName & LayerFolder offsets (auto-detects +0x1BC vs +0x1C4 shift in CSP 5.2.1!)
        uint32_t layerNameTok = 0;
        bool layerNameTokAmbig = false;
        std::vector<uint32_t> layerFolderToks;
        for (uint32_t at : code.Find("48 8D 15 ?? ?? ?? ?? 48 8D 0D ?? ?? ?? ?? E8 ?? ?? ?? ?? 48 8D 0D")) {
            const uint32_t key = code.Relative(at, 3, 7);
            const uint32_t tok = code.Relative(at + 7, 3, 7);
            if (!key || !tok) continue;
            if (matchesStr(key, "LayerName")) {
                if (layerNameTok && layerNameTok != tok) layerNameTokAmbig = true;
                layerNameTok = tok;
            } else if (matchesStr(key, "LayerFolder")) {
                layerFolderToks.push_back(tok);
            }
        }

        uint32_t layerNameSite = 0;
        if (layerNameTok && !layerNameTokAmbig) {
            struct NameSitePat {
                const char* pat;
                uint32_t call1Off;
                uint32_t tokOff;
                uint32_t call2Off;
            };
            const NameSitePat namePats[] = {
                // CSP <=5.0
                {"48 8D 91 ?? ?? ?? ?? 48 8D 4C 24 ?? E8 ?? ?? ?? ?? 4C 8B C0 48 8D 15 ?? ?? ?? ?? 48 8B CE E8 ?? ?? ?? ??", 12, 20, 30},
                // CSP 5.2.1+
                {"48 8D 91 ?? ?? ?? ?? 48 8D 4D ?? E8 ?? ?? ?? ?? 4C 8B C0 48 8D 15 ?? ?? ?? ?? 48 8B CE E8 ?? ?? ?? ??", 11, 19, 29},
            };
            std::vector<uint32_t> sites;
            for (const auto& np : namePats) {
                for (uint32_t at : code.Find(np.pat)) {
                    if (code.Relative(at + np.tokOff, 3, 7) != layerNameTok) continue;
                    if (!code.Call(at + np.call1Off) || !code.Call(at + np.call2Off)) continue;
                    sites.push_back(at);
                }
            }
            if (sites.size() == 1) {
                layerNameSite = sites.front();
                int32_t disp = 0;
                std::memcpy(&disp, scanBase + layerNameSite + 3, sizeof(disp));
                if (disp > 0 && (disp % sizeof(void*)) == 0) {
                    out.layerNameOffset = static_cast<uint32_t>(disp);
                }
            }
        }

        // 4d. Learn LayerFolder / Parent / Children offsets dynamically from serializer + ChildCount + Parent getters
        uint32_t learnedFolderOff = 0;
        if (layerNameSite && !layerFolderToks.empty()) {
            const auto serFn = code.Containing(layerNameSite);
            if (serFn.begin) {
                struct FolderPat {
                    const char* pat;
                    uint32_t tokOff;
                };
                const FolderPat folderPats[] = {
                    {"8B 93 ?? ?? 00 00 48 8D 4C 24 ?? E8 ?? ?? ?? ?? 4C 8B C0 48 8D 15 ?? ?? ?? ??", 19},
                    {"8B 93 ?? ?? 00 00 48 8D 4D ?? E8 ?? ?? ?? ?? 4C 8B C0 48 8D 15 ?? ?? ?? ??", 18},
                };
                std::set<uint32_t> foundOffs;
                for (const auto& fp : folderPats) {
                    for (uint32_t at : code.Find(fp.pat, serFn.begin, serFn.end)) {
                        const uint32_t tok = code.Relative(at + fp.tokOff, 3, 7);
                        if (std::find(layerFolderToks.begin(), layerFolderToks.end(), tok) != layerFolderToks.end()) {
                            uint32_t disp = 0;
                            std::memcpy(&disp, scanBase + at + 2, sizeof(disp));
                            if (disp >= 0x180 && disp <= 0x260) {
                                foundOffs.insert(disp);
                            }
                        }
                    }
                }
                if (foundOffs.size() == 1) {
                    learnedFolderOff = *foundOffs.begin();
                }
            }
        }

        uint32_t learnedChildBeg = 0, learnedChildEnd = 0;
        {
            std::set<std::pair<uint32_t, uint32_t>> childPairs;
            for (uint32_t at : code.Find("48 8B 81 ?? ?? 00 00 48 2B 81 ?? ?? 00 00 48 C1 F8 04 C3")) {
                uint32_t endOff = 0, begOff = 0;
                std::memcpy(&endOff, scanBase + at + 3, sizeof(endOff));
                std::memcpy(&begOff, scanBase + at + 10, sizeof(begOff));
                if (endOff != begOff + 8) continue;
                if (learnedFolderOff) {
                    if (begOff == learnedFolderOff + 0x24) childPairs.emplace(begOff, endOff);
                } else if (begOff >= 0x1D0 && begOff <= 0x220) {
                    childPairs.emplace(begOff, endOff);
                }
            }
            if (childPairs.size() == 1) {
                learnedChildBeg = childPairs.begin()->first;
                learnedChildEnd = childPairs.begin()->second;
            }
        }

        uint32_t learnedParentPtr = 0, learnedParentCtrl = 0;
        {
            std::set<std::pair<uint32_t, uint32_t>> parentPairs;
            for (uint32_t at : code.Find(
                     "48 83 EC 18 45 33 D2 4C 8B C9 4C 89 12 4C 8B 81 ?? ?? 00 00 4C 89 42 08 4D 85 C0 74 1B")) {
                uint32_t ctrlOff = 0;
                std::memcpy(&ctrlOff, scanBase + at + 16, sizeof(ctrlOff));
                if (ctrlOff < 8) continue;
                if (learnedFolderOff) {
                    if (ctrlOff == learnedFolderOff + 0x0C) parentPairs.emplace(ctrlOff - 8, ctrlOff);
                } else if (ctrlOff >= 0x1B8 && ctrlOff <= 0x210) {
                    parentPairs.emplace(ctrlOff - 8, ctrlOff);
                }
            }
            if (parentPairs.size() == 1) {
                learnedParentPtr  = parentPairs.begin()->first;
                learnedParentCtrl = parentPairs.begin()->second;
            }
        }

        if (learnedFolderOff) {
            out.layerLayout.folderFlagsOffset   = learnedFolderOff;
            out.layerLayout.parentPtrOffset     = learnedParentPtr  ? learnedParentPtr  : (learnedFolderOff + 0x04);
            out.layerLayout.parentCtrlOffset    = learnedParentCtrl ? learnedParentCtrl : (learnedFolderOff + 0x0C);
            out.layerLayout.childrenBeginOffset = learnedChildBeg   ? learnedChildBeg   : (learnedFolderOff + 0x24);
            out.layerLayout.childrenEndOffset   = learnedChildEnd   ? learnedChildEnd   : (learnedFolderOff + 0x2C);
            out.layerLayoutLearned = true;
        } else if (learnedChildBeg && learnedChildEnd) {
            out.layerLayout.childrenBeginOffset = learnedChildBeg;
            out.layerLayout.childrenEndOffset   = learnedChildEnd;
            out.layerLayout.folderFlagsOffset   = learnedChildBeg - 0x24;
            out.layerLayout.parentPtrOffset     = learnedParentPtr  ? learnedParentPtr  : (learnedChildBeg - 0x20);
            out.layerLayout.parentCtrlOffset    = learnedParentCtrl ? learnedParentCtrl : (learnedChildBeg - 0x18);
            out.layerLayoutLearned = true;
        }
    }

    // 5. Hook-free CSP Viewport Transform functions (CSP <=5.0 & CSP 5.2.1+)
    {
        // Try CSP <=5.0 pattern first
        const auto vpSites50 = code.Find(
            "66 0F 73 D8 08 66 48 0F 7E C1 48 85 C9 74 07 8B C3 F0 0F C1 41 08 "
            "4C 8D 85 ?? ?? ?? ?? 48 8D 55 ?? 48 8D 4D ?? "
            "E8 ?? ?? ?? ?? "
            "0F 10 00 F2 0F 11 87 A0 02 00 00 66 0F 15 C0 F2 0F 11 87 A8 02 00 00");
        if (vpSites50.size() == 1) {
            const uint32_t site = vpSites50.front();
            out.winToCanvasRva = code.Call(site + 37);
            const auto navFn = code.Containing(site);
            if (navFn.begin && navFn.begin < site) {
                const auto pairs = code.Find(
                    "E8 ?? ?? ?? ?? 90 48 8D 95 ?? ?? ?? ?? 48 8B 4C 24 ?? E8 ?? ?? ?? ?? 33 D2",
                    navFn.begin, site);
                if (pairs.size() == 1) {
                    out.getViewFromDocRva = code.Call(pairs.front());
                    out.getViewRectRva    = code.Call(pairs.front() + 18);
                }
            }
        } else {
            // Try CSP 5.2.1+ pattern
            const auto vpSites52 = code.Find(
                "66 0F 73 D8 08 66 48 0F 7E C0 48 85 C0 74 04 F0 FF 40 08 "
                "4C 8D 45 ?? 48 8D 55 ?? 48 8D 4D ?? "
                "E8 ?? ?? ?? ?? "
                "F2 0F 10 40 08 48 8B 00 48 89 83 A0 02 00 00 F2 0F 11 83 A8 02 00 00");
            if (vpSites52.size() == 1) {
                const uint32_t site = vpSites52.front();
                out.winToCanvasRva = code.Call(site + 31);
                const auto navFn = code.Containing(site);
                if (navFn.begin && navFn.begin < site) {
                    const auto pairs = code.Find(
                        "E8 ?? ?? ?? ?? 90 48 8D 55 ?? 48 8B 4D ?? E8 ?? ?? ?? ?? 33 D2",
                        navFn.begin, site);
                    if (pairs.size() == 1) {
                        out.getViewFromDocRva = code.Call(pairs.front());
                        out.getViewRectRva    = code.Call(pairs.front() + 14);
                    }
                }
            }
        }

        if (out.winToCanvasRva && out.getViewFromDocRva && out.getViewRectRva) {
            const auto ctrlSites50 = code.Find(
                "48 8B 83 ?? ?? 00 00 45 33 ED 48 85 C0 0F 84 ?? ?? ?? ?? "
                "48 89 45 ?? 48 8B 8B ?? ?? 00 00 48 89 4D ?? "
                "48 85 C9 74 07 8B C6 F0 0F C1 41 08 "
                "4C 8D 45 ?? 48 8D 54 24 ?? 48 8B CB E8 ?? ?? ?? ?? 90");
            if (ctrlSites50.size() == 1) {
                const uint32_t ch = ctrlSites50.front();
                std::memcpy(&out.activeItemOffset, scanBase + ch + 3, sizeof(out.activeItemOffset));
                out.getCtrlForItemRva = code.Call(ch + 58);
            } else {
                const auto ctrlSites52 = code.Find(
                    "48 8B 83 ?? ?? 00 00 48 85 C0 0F 84 ?? ?? ?? ?? "
                    "48 89 45 ?? 48 8B 83 ?? ?? 00 00 48 89 45 ?? "
                    "48 85 C0 74 04 F0 FF 40 08 "
                    "4C 8D 45 ?? 48 8D 54 24 ?? 48 8B CB E8 ?? ?? ?? ?? 90");
                if (ctrlSites52.size() == 1) {
                    const uint32_t ch = ctrlSites52.front();
                    std::memcpy(&out.activeItemOffset, scanBase + ch + 3, sizeof(out.activeItemOffset));
                    out.getCtrlForItemRva = code.Call(ch + 52);
                }
            }
        }
    }

    // 6. O(1) native LayerObject_SelectThisLayer_Func across CSP 2.x/3.x/4.x/5.0/5.2.1+
    {
        auto selSites = code.Find(
            "48 89 5C 24 18 55 56 57 41 54 41 55 41 56 41 57 "
            "48 8D AC 24 E0 FE FF FF 48 81 EC 20 02 00 00 "
            "48 8B 05 ?? ?? ?? ?? "
            "48 33 C4 48 89 85 10 01 00 00 "
            "44 89 4C 24 28 41 8B D8 4C 8B F2 4C 8B F9 "
            "48 89 4C 24 60 48 89 54 24 68 "
            "48 8B 01 48 89 44 24 30 48 8B 49 08 48 89 4C 24 38");
        if (selSites.size() != 1) {
            selSites = code.Find(
                "48 89 5C 24 ?? 55 56 57 41 54 41 55 41 56 41 57 "
                "48 8D AC 24 ?? ?? FF FF 48 81 EC ?? ?? 00 00 "
                "48 8B 05 ?? ?? ?? ?? "
                "48 33 C4 48 89 85 ?? ?? 00 00 "
                "44 89 4C 24 ?? 41 8B D8 4C 8B F2 4C 8B F9 "
                "48 89 4C 24 ?? 48 89 54 24 ?? "
                "48 8B 01 48 89 44 24 ?? 48 8B 49 08 48 89 4C 24 ??");
        }
        if (selSites.size() != 1) {
            // CSP 5.2.1+
            selSites = code.Find(
                "48 89 5C 24 18 55 56 57 41 54 41 55 41 56 41 57 "
                "48 8D 6C 24 ?? 48 81 EC ?? ?? 00 00 "
                "48 8B 05 ?? ?? ?? ?? "
                "48 33 C4 48 89 45 ?? "
                "44 89 4C 24 ?? 41 8B F0 4C 8B FA 4C 8B E1 "
                "48 89 4C 24 ?? 48 89 54 24 ?? "
                "48 8B 01 48 89 44 24 ?? 48 8B 41 08 48 89 44 24 ??");
        }
        if (selSites.size() == 1) {
            out.selectLayerFuncRva = selSites.front();
        }
    }

    // 7. Direct native DeleteLayer_Func (takes shared_ptr<Document>* param1, bypasses UI focus/command router!)
    //    Uniquely identified by loading undo string resource 0x0F003D ("Delete Layer"), incrementing param1's
    //    shared_ptr refcount right after, and taking shared_ptr<Document>* in rcx (reads [rcx] and [rcx+8]).
    {
        std::set<uint32_t> deleteFuncs;
        for (uint32_t at : code.Find("4C 8B C0 BA 3D 00 0F 00 48 8D 4C 24 ?? E8 ?? ?? ?? ??")) {
            const auto fn = code.Containing(at);
            if (!fn.begin || fn.end <= at) continue;
            const uint32_t afterEnd = std::min<uint32_t>(fn.end, at + 0x48);
            const uint32_t prologEnd = std::min<uint32_t>(fn.end, fn.begin + 0x60);
            if (code.Find("48 85 C0 74 04 F0 FF 40 08", at, afterEnd).empty()) continue;
            if (code.Find("48 8B 01", fn.begin, prologEnd).empty()) continue;
            if (code.Find("48 8B 41 08", fn.begin, prologEnd).empty()) continue;
            deleteFuncs.insert(fn.begin);
        }
        if (deleteFuncs.size() == 1) {
            out.deleteLayerFuncRva = *deleteFuncs.begin();
        }
    }

    if (!out.folderNewTokenRva && !seenFolderCmdNames.empty()) {
        std::string joined;
        for (size_t i = 0; i < seenFolderCmdNames.size(); ++i) {
            if (i > 0) joined += ", ";
            joined += seenFolderCmdNames[i];
        }
        log << "folder-related tokens seen: " << joined << "; ";
    }

    outLog = log.str();
    return true;
}

CspLiveRenderLayer& CspLiveRenderLayer::instance() {
    static CspLiveRenderLayer inst;
    return inst;
}

bool CspLiveRenderLayer::initializeInCurrentProcess() {
    if (supported_.load(std::memory_order_acquire)) return true;

    HMODULE hostMod = GetModuleHandleW(nullptr);
    if (!hostMod) return false;

    auto* base = reinterpret_cast<const uint8_t*>(hostMod);
    auto* dos  = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return false;
    auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return false;

    const uint32_t imageSize = nt->OptionalHeader.SizeOfImage;
    uint32_t textRva = 0, textSize = 0;
    const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        if (std::strncmp(reinterpret_cast<const char*>(sec->Name), ".text", 5) == 0) {
            textRva  = sec->VirtualAddress;
            textSize = sec->Misc.VirtualSize;
            break;
        }
    }
    const auto& excDir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    if (!textRva || !excDir.VirtualAddress) return false;

    // Scan live memory first; if another mod (e.g. CSPMOD 3.x) patched any target in RAM,
    // fall back seamlessly to scanning the clean unpatched PE image on disk so all RVAs resolve 100%!
    CspBootstrapResult res{};
    std::string scanLog;
    bool located = scanPeImage(base, imageSize, textRva, textSize,
                               excDir.VirtualAddress, excDir.Size, res, scanLog);
    if (!located) {
        writeLiveLog("Live RAM scanPeImage() did not match (" + scanLog + ") — trying clean on-disk PE scan...");
        std::vector<uint8_t> cleanDiskImage;
        if (buildCleanPeImageFromDisk(cleanDiskImage, imageSize)) {
            std::string diskLog;
            located = scanPeImage(cleanDiskImage.data(),
                                  static_cast<uint32_t>(cleanDiskImage.size()),
                                  textRva, textSize,
                                  excDir.VirtualAddress, excDir.Size, res, diskLog);
            if (located) {
                writeLiveLog("Clean on-disk PE scanPeImage() SUCCEEDED!");
            } else {
                writeLiveLog("On-disk PE scanPeImage() also failed: " + diskLog);
                return false;
            }
        } else {
            writeLiveLog("buildCleanPeImageFromDisk() failed!");
            return false;
        }
    }

    const uintptr_t baseAddr = reinterpret_cast<uintptr_t>(base);
    auto ptrOf = [&](uint32_t rva) -> uintptr_t {
        return rva ? (baseAddr + static_cast<uintptr_t>(rva)) : 0;
    };

    using LookupFn   = uint32_t(*)(const void*);
    using DispatchFn = int(*)(uint32_t);

    const auto lookupFn       = reinterpret_cast<LookupFn>(ptrOf(res.commandLookupRva));
    const auto dispatchFn     = reinterpret_cast<DispatchFn>(ptrOf(res.commandDispatchRva));
    const auto getLayerFn     = reinterpret_cast<CspDirectRasterBridge::GetLayerFn>(ptrOf(res.getLayerRva));
    const auto notifyChangeFn = reinterpret_cast<CspDirectRasterBridge::NotifyChangeFn>(ptrOf(res.notifyChangeRva));
    const auto controllerRoot = reinterpret_cast<const void*>(ptrOf(res.controllerRootRva));

    if (res.layerLayoutLearned) {
        CspNativeBridge::instance().setLayerLayoutOffsets(res.layerLayout);
        std::ostringstream lo;
        lo << "Learned LayerObject layout offsets: folder=+0x" << std::hex << res.layerLayout.folderFlagsOffset
           << " parent=+0x" << res.layerLayout.parentPtrOffset << "/+0x" << res.layerLayout.parentCtrlOffset
           << " children=+0x" << res.layerLayout.childrenBeginOffset << "/+0x" << res.layerLayout.childrenEndOffset;
        writeLiveLog(lo.str());
    }

    CspDirectRasterBridge::instance().initCspPointers(controllerRoot, getLayerFn, notifyChangeFn);
    if (res.submitUndoRva) {
        CspDirectRasterBridge::instance().initUndoSuppressor(
            reinterpret_cast<void*>(ptrOf(res.submitUndoRva)));
    }

    if (res.rasterNewTokenRva)     writeLiveLog("Located dynamic layernew (no-dialog raster layer) command token!");
    if (res.folderNewTokenRva)     writeLiveLog("Located dynamic layerfoldernew command token!");
    if (res.layerDeleteTokenRva)   writeLiveLog("Located dynamic layerdelete command token!");
    if (res.layerMoveUpTokenRva)   writeLiveLog("Located dynamic layerorderup command token!");
    if (res.layerMoveDnTokenRva)   writeLiveLog("Located dynamic layerorderdown command token!");
    if (res.layerSelectUpTokenRva) writeLiveLog("Located dynamic layer-select-up command token!");
    if (res.layerSelectDnTokenRva) writeLiveLog("Located dynamic layer-select-down command token!");

    if (res.winToCanvasRva && res.getViewFromDocRva && res.getViewRectRva) {
        CspDirectRasterBridge::instance().initViewportBridge(
            reinterpret_cast<CspDirectRasterBridge::GetViewFromDocFn>(ptrOf(res.getViewFromDocRva)),
            reinterpret_cast<CspDirectRasterBridge::GetViewRectFn>(ptrOf(res.getViewRectRva)),
            reinterpret_cast<CspDirectRasterBridge::WindowPosToCanvasPosFn>(ptrOf(res.winToCanvasRva)),
            res.getCtrlForItemRva
                ? reinterpret_cast<CspDirectRasterBridge::GetControllerForItemFn>(ptrOf(res.getCtrlForItemRva))
                : nullptr,
            res.activeItemOffset);
        std::ostringstream vpOss;
        vpOss << "Located hook-free Viewport Bridge RVAs: GetView=0x" << std::hex << res.getViewFromDocRva
              << " GetViewRect=0x" << res.getViewRectRva
              << " WinToCanvas=0x" << res.winToCanvasRva
              << " GetCtrl=0x" << res.getCtrlForItemRva
              << " itemOff=+0x" << res.activeItemOffset;
        writeLiveLog(vpOss.str());
    } else {
        writeLiveLog("Viewport Bridge AOB not matched on this CSP build (falling back to estimated viewport)");
    }

    if (res.selectLayerFuncRva) {
        std::ostringstream selOss;
        selOss << "Located dynamic SelectThisLayer_Func via AOB! RVA=0x" << std::hex << res.selectLayerFuncRva;
        writeLiveLog(selOss.str());
    } else {
        writeLiveLog("SelectThisLayer_Func AOB not matched (will use CSPAddrTable or command-walk fallback)");
    }
    if (res.deleteLayerFuncRva) {
        std::ostringstream delOss;
        delOss << "Located dynamic DeleteLayer_Func via AOB! RVA=0x" << std::hex << res.deleteLayerFuncRva;
        writeLiveLog(delOss.str());
    }

    auto makeCmdFn = [lookupFn, dispatchFn, &ptrOf](uint32_t tokRva) -> std::function<bool()> {
        const void* tok = reinterpret_cast<const void*>(ptrOf(tokRva));
        if (!tok || !lookupFn || !dispatchFn) return nullptr;
        return [tok, lookupFn, dispatchFn]() -> bool {
            uint32_t cmd = lookupFn(tok);
            if (!cmd) return false;
            dispatchFn(cmd);
            return true;
        };
    };
    CspNativeBridge::instance().setDynamicFallbacks(
        ptrOf(res.controllerRootRva),
        makeCmdFn(res.rasterNewTokenRva),
        makeCmdFn(res.layerDeleteTokenRva),
        makeCmdFn(res.layerMoveUpTokenRva),
        makeCmdFn(res.layerMoveDnTokenRva),
        makeCmdFn(res.layerSelectUpTokenRva),
        makeCmdFn(res.layerSelectDnTokenRva),
        makeCmdFn(res.folderNewTokenRva),
        ptrOf(res.selectLayerFuncRva),
        ptrOf(res.deleteLayerFuncRva));

    if (res.menuResizeLabelRva && res.layerNameOffset && res.layerNameVtableRva) {
        CspDirectRasterBridge::instance().initLayerNaming(
            reinterpret_cast<CspDirectRasterBridge::MenuResizeLabelFn>(ptrOf(res.menuResizeLabelRva)),
            res.layerNameOffset,
            reinterpret_cast<const void*>(ptrOf(res.layerNameVtableRva)));
    } else {
        writeLiveLog("Native layer naming skipped (partial match)");
    }

    supported_.store(true, std::memory_order_release);
    writeLiveLog("Native CSP Multi-Layer Direct Sync Bootstrap READY!");
    return true;
}

void CspLiveRenderLayer::shutdown() {
    supported_.store(false, std::memory_order_release);
}

} // namespace cspdp

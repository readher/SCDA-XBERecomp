// Downloadable content signature check, switched off. Before a DLC map's ini under T:\$C\<id>\Maps is parsed, the
// map list asks sub_0004373B whether the file's HMAC-SHA1 (XCalculateSignatureBegin type 2, title key) matches the
// content's signature table; on a mismatch the map is marked bad (MapInfo +0xBC) and never named. Here every file
// passes, so unsigned content packages load.
#include <atomic>
#include <string>

#include "core/log.h"
#include "xdk/hle.h"

using namespace kernel;

// cdecl (const wchar_t* ini path, MapInfo*), returns 1 when the signature matches; 0x1D5814 and 0x1D5E51 test it,
// 0x1D5894 ignores it
X86_FUNC(sub_0004373B) {
    (void)base;
    static std::atomic<int> logged{0};
    if (logged.fetch_add(1, std::memory_order_relaxed) < 16) {
        std::string path;
        for (uint32_t p = R32(ctx.esp + 4); p && path.size() < 260; p += 2) {
            uint16_t c = *reinterpret_cast<const uint16_t*>(HostPtr(p));
            if (!c) break;
            path += c < 0x80 ? char(c) : '?';
        }
        LOGR("content signature: %s passed unchecked (MapInfo %08X)", path.c_str(), R32(ctx.esp + 8));
    }
    ctx.eax = 1;
    ctx.esp += 4;  // ret
}

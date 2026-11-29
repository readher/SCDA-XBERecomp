// Downloadable content signature check, switched off. Before a DLC map's ini under T:\$C\<id>\Maps is parsed, the
// map list asks sub_0004373B whether the file's HMAC-SHA1 (XCalculateSignatureBegin type 2, title key) matches the
// content's signature table; on a mismatch the map is marked bad (MapInfo +0xBC) and never named. Here every file
// passes, so unsigned content packages load.
#include "core/log.h"
#include "xdk/hle.h"

using namespace kernel;

// cdecl (const wchar_t* ini path, MapInfo*), returns 1 when the signature matches; callers at 0x1D5814, 0x1D5894
// and 0x1D5E51
X86_FUNC(sub_0004373B) {
    (void)base;
    LOG_FIRST(8, "content signature: accepted map ini for MapInfo %08X unchecked", R32(ctx.esp + 8));
    ctx.eax = 1;
    ctx.esp += 4;  // ret
}

// The game's fatal errors (appErrorf, GError) into the recomp log. FOutputDeviceXboxError::Serialize (sub_0003EEF0)
// copies the message to GErrorHist and hands it to the error device, which is not set up early on: an error there
// is otherwise only a crash with no text.
#include <string>

#include "core/log.h"
#include "xdk/hle.h"

using namespace kernel;

// thiscall (const wchar_t* message, EName event), ret 8
X86_EXTERN_FUNC(__imp__sub_0003EEF0);
X86_FUNC(sub_0003EEF0) {
    std::string text;
    for (uint32_t p = R32(ctx.esp + 4); p && text.size() < 1024; p += 2) {
        uint16_t c = R16(p);
        if (!c) break;
        text += c < 0x80 ? char(c) : '?';
    }
    LOGE("game error: %s", text.c_str());
    __imp__sub_0003EEF0(ctx, base);
}

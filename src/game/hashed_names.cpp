// Loading packages that store names as hashes. This build keeps no name strings, so UObject::SavePackage writes each
// FName as its u32 hash and no name table (see package_dump.cpp). ULinkerLoad's FName reader (sub_0007E03B) takes
// that form only while a savegame loads ([0x5B5AC4] and [0x5ED104] set); otherwise it reads a compact index into
// the linker's name map, which such a package does not have. Here a linker with an empty name map always reads the
// hash, so dumped packages load as plain packages too (LINEARSAVE, non-linear loading). Packages with a name table,
// every retail one, take the original path.
#include "core/log.h"
#include "xdk/hle.h"

using namespace kernel;

namespace {

// this is the linker's archive: name map (TArray: data, num, max) at this - 0x38, the reader (FArchive*) at
// this + 0x450, whose vtable +4 is Serialize(void*, int)
constexpr uint32_t kNameMapNum = 0x34, kReader = 0x450, kSerialize = 0x04;

}  // namespace

// FArchive& ULinkerLoad::operator<<(FName&), thiscall (FName*), ret 4
X86_EXTERN_FUNC(__imp__sub_0007E03B);
X86_FUNC(sub_0007E03B) {
    uint32_t ar = ctx.ecx;
    if (R32(ar - kNameMapNum) != 0) return __imp__sub_0007E03B(ctx, base);
    uint32_t name = R32(ctx.esp + 4);
    uint32_t reader = R32(ar + kReader);
    uint32_t esp = ctx.esp;
    ctx.ecx = reader;
    CallGuest(ctx, R32(R32(reader) + kSerialize), {name, 4});
    ctx.esp = esp;
    LOG_FIRST(64, "hashed names: archive %08X read %08X", ar, R32(name));
    ctx.eax = ar;
    ctx.esp += 8;  // ret 4
}

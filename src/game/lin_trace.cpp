// Read tracer for linear (.lin) loading. Off unless SCDA_LIN_TRACE is set: 1 coalesces contiguous reads, 2 logs
// every Serialize call. SCDA_LIN_TRACE_AT=<flat pos> also logs a guest stack scan for each read covering that pos. Writes <exe>/hdd/lin_trace.bin, fixed 48-byte records (12 x u32, little endian):
//   1 OPEN    reader, total size, name length, caller, then the UTF-8 name padded to 4 bytes after the record
//   2 READ    reader, flat pos, len, calls, first u32 read, depth, caller (guest return address; first call of a run)
//   3 BEGIN   reader, flat pos, object, name hash, class name hash, export index, serial size, package name hash, depth,
//             linker, loader
//   4 END     reader, flat pos, object, depth
// The linker's loader ([+0x450]) is a per-linker wrapper, so BEGIN/END take the reader and position of the last
// CompressedFileReader that served a read.
//   5 CLOSE   reader, flat pos
//   6 LAZY    reader, flat pos, lazy array, SavedPos, caller, owner object, owner name hash, owner class hash, mip
//             index, depth (TLazyArray::Load, sub_001DEEA1; owner = the object whose Mips TArray at +0xB8 holds it)
//   7 CREATE  reader, flat pos, linker, export index, object, name hash, class name hash, package name hash, depth
//             (ULinkerLoad::CreateExport, sub_0007ED9A, logged only when it constructs the object)
// Hooks: FFileManagerXbox::CreateFileReader (sub_0004023A) names each reader; CompressedFileReader::Serialize
// (sub_00040821, the flat position is this+0x48 and is bumped by len on entry) and its destructor (sub_00040B00);
// ULinkerLoad::Preload (sub_0007DF51, ecx = the linker's FArchive part, reader at +0x450, export map data at -0x20,
// 0x24-byte entries, serial size at +0x14). Preload recurses, so BEGIN/END nest and an export's bytes can be split.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "app/app.h"
#include "core/log.h"
#include "xdk/hle.h"

using namespace kernel;

namespace {

constexpr size_t kRec = 12;
enum : uint32_t { kOpen = 1, kRead = 2, kBegin = 3, kEnd = 4, kClose = 5, kLazy = 6, kCreate = 7 };
constexpr uint32_t kGObjObjects = 0x6012D4, kMips = 0xB8, kMipSize = 0x24, kMipLazy = 0xC;
constexpr uint32_t kCompressedVtbl = 0x4F6940, kPos = 0x48, kSize = 0x44;
constexpr uint32_t kReader = 0x450, kExportData = 0x20, kExportSize = 0x24, kSerialSize = 0x14;
constexpr uint32_t kObjLinker = 0x10, kObjIndex = 0x14, kObjOuter = 0x18, kObjFlags = 0x1C, kObjName = 0x20,
                   kObjClass = 0x24, kNeedLoad = 0x200;

struct Trace {
    std::mutex m;
    FILE* f = nullptr;
    int mode = -1;
    int depth = 0;
    std::vector<uint32_t> buf;
    uint32_t run[kRec] = {};  // pending coalesced READ
    uint32_t last = 0;        // last CompressedFileReader read from
    uint32_t reads = 0;
    std::chrono::steady_clock::time_point flushed;
    bool pending = false;

    bool On() {
        if (mode < 0) {
            const char* v = std::getenv("SCDA_LIN_TRACE");
            mode = v ? std::atoi(v) : 0;
            if (mode) {
                auto path = app::ExeDir() / "hdd" / "lin_trace.bin";
                f = _wfopen(path.c_str(), L"wb");
                if (!f) mode = 0;
                LOGR("lin trace: mode %d -> %s", mode, f ? "hdd/lin_trace.bin" : "open FAILED");
            }
        }
        return mode > 0;
    }
    void Put(std::initializer_list<uint32_t> v) {
        uint32_t r[kRec] = {};
        size_t i = 0;
        for (uint32_t x : v) r[i++] = x;
        buf.insert(buf.end(), r, r + kRec);
    }
    void FlushRun() {
        if (pending) buf.insert(buf.end(), run, run + kRec);
        pending = false;
    }
    void Write() {
        FlushRun();
        if (!buf.empty()) fwrite(buf.data(), 4, buf.size(), f);
        buf.clear();
        fflush(f);
        flushed = std::chrono::steady_clock::now();
    }
    void Read(uint32_t reader, uint32_t pos, uint32_t len, uint32_t first, uint32_t caller) {
        if (mode == 1 && pending && run[1] == reader && run[2] + run[3] == pos && run[6] == uint32_t(depth)) {
            run[3] += len;
            run[4]++;
            return;
        }
        FlushRun();
        uint32_t r[kRec] = {kRead, reader, pos, len, 1, first, uint32_t(depth), caller};
        std::copy(r, r + kRec, run);
        pending = true;
        if (mode == 2) FlushRun();
        if (buf.size() > (1u << 18) || (++reads % 4096 == 0 && std::chrono::steady_clock::now() - flushed > std::chrono::seconds(1)))
            Write();
    }
};

Trace g;

// Seek mode (SCDA_LIN_SEEK=<index file>): one .lin is served from a host copy of its flat stream through our own
// cursor, and ULinkerLoad::Preload moves that cursor to the export's offset from the index and back afterwards, so
// export data can sit anywhere in the stream (retail linear loading ignores Seek and reads blind). Reads outside any
// Preload (head, Havok trailer, package tables, CPU texture mips at EndLoad) stay sequential. Index file, text:
//   flat <host path of the flat stream>
//   lin <file name substring, matched case-insensitively against opened .lin names>
//   <package name hash hex> <export index> <flat offset>     one line per export with data
// An indexed export's own bytes must be contiguous (nested Preloads seek away and come back).
struct Seek {
    bool init = false, on = false;
    std::string lin;
    std::vector<uint8_t> flat;
    std::unordered_map<uint64_t, uint32_t> at;
    std::unordered_map<uint32_t, uint32_t> cursor;  // reader -> flat position
    uint32_t active = 0;                             // the open seek-mode reader, if any
    uint32_t hits = 0, misses = 0;

    void Init() {
        if (init) return;
        init = true;
        const char* v = std::getenv("SCDA_LIN_SEEK");
        if (!v || !*v) return;
        FILE* f = fopen(v, "r");
        if (!f) { LOGR("lin seek: cannot open index %s", v); return; }
        char line[1024];
        std::string flat_path;
        while (fgets(line, sizeof line, f)) {
            std::string s(line);
            while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) s.pop_back();
            if (s.rfind("flat ", 0) == 0) flat_path = s.substr(5);
            else if (s.rfind("lin ", 0) == 0) {
                lin = s.substr(4);
                for (auto& c : lin) c = char(tolower(uint8_t(c)));
            } else {
                unsigned pkg = 0, idx = 0, off = 0;
                if (sscanf(s.c_str(), "%x %u %u", &pkg, &idx, &off) == 3) at[(uint64_t(pkg) << 32) | idx] = off;
            }
        }
        fclose(f);
        FILE* ff = fopen(flat_path.c_str(), "rb");
        if (!ff) { LOGR("lin seek: cannot open flat %s", flat_path.c_str()); return; }
        fseek(ff, 0, SEEK_END);
        flat.resize(size_t(ftell(ff)));
        fseek(ff, 0, SEEK_SET);
        size_t got = fread(flat.data(), 1, flat.size(), ff);
        fclose(ff);
        on = got == flat.size() && !lin.empty();
        LOGR("lin seek: %s, %zu exports indexed, flat %zu bytes, lin '%s'", on ? "ON" : "FAILED", at.size(), flat.size(),
             lin.c_str());
    }
};

Seek gs;

uint32_t PackageName(uint32_t obj) {
    uint32_t p = obj;
    for (int i = 0; i < 64 && R32(p + kObjOuter); i++) p = R32(p + kObjOuter);
    return R32(p + kObjName);
}

std::string StackScan(uint32_t esp) {  // code-range words on the guest stack (return addresses plus some noise)
    std::string chain;
    int found = 0;
    for (uint32_t sp = esp; sp < esp + 0x2000 && found < 40; sp += 4) {
        uint32_t v = R32(sp);
        if (v > 0x11000 && v < 0x4F0000) {
            char buf[24];
            snprintf(buf, sizeof buf, " %X@+%X", v, sp - esp);
            chain += buf;
            found++;
        }
    }
    return chain;
}

}  // namespace

// FArchive* FFileManagerXbox::CreateFileReader(const wchar_t* name, DWORD flags, FOutputDevice* error), ret 0xC
X86_EXTERN_FUNC(__imp__sub_0004023A);
X86_FUNC(sub_0004023A) {
    uint32_t name = R32(ctx.esp + 4), caller = R32(ctx.esp);
    __imp__sub_0004023A(ctx, base);
    uint32_t reader = ctx.eax;
    if (!reader || R32(reader) != kCompressedVtbl) return;
    std::lock_guard l(g.m);
    std::string s;
    for (uint32_t p = name; p && s.size() < 512; p += 2) {
        uint16_t c = R16(p);
        if (!c) break;
        s += c < 0x80 ? char(c) : '?';
    }
    gs.Init();
    if (gs.on) {
        std::string low = s;
        for (auto& c : low) c = char(tolower(uint8_t(c)));
        if (low.find(gs.lin) != std::string::npos) {
            gs.cursor[reader] = 0;
            gs.active = reader;
            LOGR("lin seek: serving %s (reader %08X) from the host flat stream", s.c_str(), reader);
        }
    }
    if (!g.On()) return;
    g.FlushRun();
    g.Put({kOpen, reader, R32(reader + kSize), uint32_t(s.size()), caller});
    s.resize((s.size() + 3) & ~size_t(3), '\0');
    for (size_t i = 0; i < s.size(); i += 4) {
        uint32_t w;
        memcpy(&w, s.data() + i, 4);
        g.buf.push_back(w);
    }
    g.Write();
}

// void CompressedFileReader::Serialize(void* data, int len), ret 8
X86_EXTERN_FUNC(__imp__sub_00040821);
X86_FUNC(sub_00040821) {
    uint32_t reader = ctx.ecx, data = R32(ctx.esp + 4), len = R32(ctx.esp + 8), pos = R32(reader + kPos),
             caller = R32(ctx.esp);
    bool served = false;
    {
        std::lock_guard l(g.m);
        auto it = gs.cursor.find(reader);
        if (it != gs.cursor.end()) {
            pos = it->second;
            uint32_t n = pos < gs.flat.size() ? uint32_t(std::min<size_t>(len, gs.flat.size() - pos)) : 0;
            if (n) std::memcpy(g_base + data, gs.flat.data() + pos, n);
            if (n < len) {
                std::memset(g_base + data + n, 0, len - n);
                LOGR("lin seek: read past the end, @%u +%u", pos, len);
            }
            it->second = pos + len;
            W32(reader + kPos, pos + len);
            served = true;
        }
    }
    if (served) ctx.esp += 12;  // ret 8
    else __imp__sub_00040821(ctx, base);
    std::lock_guard l(g.m);
    if (!g.On()) return;
    g.last = reader;
    static const int64_t at = [] {
        const char* v = std::getenv("SCDA_LIN_TRACE_AT");
        return v ? std::strtoll(v, nullptr, 0) : -1;
    }();
    if (at >= 0 && int64_t(pos) <= at && at < int64_t(pos) + len && len)
        LOGR("lin trace: read @%u +%u covers %lld, chain%s", pos, len, (long long)at, StackScan(ctx.esp).c_str());
    uint32_t first = 0;
    for (uint32_t i = 0; i < len && i < 4; i++) first |= uint32_t(G<uint8_t>(data + i)) << (8 * i);
    g.Read(reader, pos, len, first, caller);
}

// CompressedFileReader scalar deleting destructor, ret 4
X86_EXTERN_FUNC(__imp__sub_00040B00);
X86_FUNC(sub_00040B00) {
    {
        std::lock_guard l(g.m);
        if (gs.cursor.erase(ctx.ecx)) {
            LOGR("lin seek: reader %08X closed at %u (preload seeks %u, exports not in the index %u)", ctx.ecx,
                 R32(ctx.ecx + kPos), gs.hits, gs.misses);
            if (gs.active == ctx.ecx) gs.active = 0;
        }
        if (g.On()) {
            g.FlushRun();
            g.Put({kClose, ctx.ecx, R32(ctx.ecx + kPos)});
            g.Write();
        }
    }
    __imp__sub_00040B00(ctx, base);
}

// void ULinkerLoad::Preload(UObject*), thiscall on the FArchive part, ret 4
X86_EXTERN_FUNC(__imp__sub_0007DF51);
X86_FUNC(sub_0007DF51) {
    uint32_t ar = ctx.ecx, obj = R32(ctx.esp + 4);
    bool loads = false;
    uint32_t loader = R32(ar + kReader), reader = 0;
    uint32_t seek_reader = 0, seek_saved = 0;
    {
        std::lock_guard l(g.m);
        if (gs.active && obj && R32(obj + kObjLinker) == ar - 0xAC && (R32(obj + kObjFlags) & kNeedLoad)) {
            auto it = gs.at.find((uint64_t(PackageName(obj)) << 32) | R32(obj + kObjIndex));
            if (it != gs.at.end()) {
                seek_reader = gs.active;
                seek_saved = gs.cursor[seek_reader];
                gs.cursor[seek_reader] = it->second;
                W32(seek_reader + kPos, it->second);
                gs.hits++;
            } else {
                gs.misses++;
            }
        }
        if (g.On() && obj && R32(obj + kObjLinker) == ar - 0xAC && (R32(obj + kObjFlags) & kNeedLoad)) {
            loads = true;
            uint32_t idx = R32(obj + kObjIndex);
            uint32_t exp = R32(ar - kExportData) + idx * kExportSize;
            uint32_t cls = R32(obj + kObjClass);
            reader = g.last;
            g.FlushRun();
            g.Put({kBegin, reader, reader ? R32(reader + kPos) : 0, obj, R32(obj + kObjName), cls ? R32(cls + kObjName) : 0, idx,
                   R32(exp + kSerialSize), PackageName(obj), uint32_t(g.depth), ar - 0xAC, loader});
            g.depth++;
        }
    }
    __imp__sub_0007DF51(ctx, base);
    if (seek_reader) {
        std::lock_guard l(g.m);
        auto it = gs.cursor.find(seek_reader);
        if (it != gs.cursor.end()) {
            it->second = seek_saved;
            W32(seek_reader + kPos, seek_saved);
        }
    }
    if (!loads) return;
    std::lock_guard l(g.m);
    g.depth--;
    g.FlushRun();
    reader = g.last;
    g.Put({kEnd, reader, reader ? R32(reader + kPos) : 0, obj, uint32_t(g.depth)});
    if (g.depth == 0) g.Write();
}

// void TLazyArray::Load(), thiscall, no args. In linear mode its Seek is a no-op, so the array is read from wherever
// the stream is when Load runs, outside any Preload.
X86_EXTERN_FUNC(__imp__sub_001DEEA1);
X86_FUNC(sub_001DEEA1) {
    uint32_t lazy = ctx.ecx, caller = R32(ctx.esp);
    {
        std::lock_guard l(g.m);
        if (g.On() && int32_t(R32(lazy + 8)) > 0) {
            uint32_t owner = 0, mip = 0;
            uint32_t objs = R32(kGObjObjects), n = R32(kGObjObjects + 4);
            for (uint32_t i = 0; i < n && !owner; i++) {
                uint32_t o = R32(objs + 4 * i);
                if (!o) continue;
                uint32_t data = R32(o + kMips), num = R32(o + kMips + 4);
                if (num && num < 32 && lazy >= data + kMipLazy && lazy < data + num * kMipSize &&
                    (lazy - data - kMipLazy) % kMipSize == 0) {
                    owner = o;
                    mip = (lazy - data) / kMipSize;
                }
            }
            uint32_t cls = owner ? R32(owner + kObjClass) : 0;
            if (g.depth == 0) {  // outside any Preload: log the guest call chain (EBP frames) to find the trigger
                std::string chain = StackScan(ctx.esp);
                LOGR("lin trace: lazy load outside Preload, lazy %08X owner %08X, caller %X, chain%s", lazy, owner,
                     caller, chain.c_str());
            }
            g.FlushRun();
            g.Put({kLazy, g.last, g.last ? R32(g.last + kPos) : 0, lazy, R32(lazy + 8), caller, owner,
                   owner ? R32(owner + kObjName) : 0, cls ? R32(cls + kObjName) : 0, mip, uint32_t(g.depth)});
        }
    }
    __imp__sub_001DEEA1(ctx, base);
}

// UObject* ULinkerLoad::CreateExport(int index), thiscall on the linker object, ret 4. Export map data at +0x8C
// (the FArchive part's -0x20), 0x24-byte entries with _Object at +0x1C.
X86_EXTERN_FUNC(__imp__sub_0007ED9A);
X86_FUNC(sub_0007ED9A) {
    uint32_t linker = ctx.ecx, index = R32(ctx.esp + 4);
    uint32_t entry = R32(linker + 0x8C) + index * kExportSize;
    bool fresh = R32(entry + 0x1C) == 0;
    __imp__sub_0007ED9A(ctx, base);
    uint32_t obj = ctx.eax;
    if (!fresh || !obj) return;
    std::lock_guard l(g.m);
    if (!g.On()) return;
    uint32_t cls = R32(obj + kObjClass);
    g.FlushRun();
    g.Put({kCreate, g.last, g.last ? R32(g.last + kPos) : 0, linker, index, obj, R32(obj + kObjName),
           cls ? R32(cls + kObjName) : 0, PackageName(obj), uint32_t(g.depth)});
}

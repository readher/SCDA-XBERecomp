// Package dumper: saves loaded packages through the game's own UObject::SavePackage (sub_00063E97), the call the
// retail SaveGame makes for the level (sub_001D4266: SavePackage(GLevel->Outer, GLevel, 0, file, GError, NULL)).
// Off unless <exe>/hdd/dump_packages.txt exists; it is read once in play and renamed .done. Saved files are moved
// to hdd/dumps (Z: is cleared at boot). "inspect <name> [bytes hex]" and "mem <va hex> <size hex>" write raw object
// or guest memory to hdd/mem_*.bin. Each other line names a
// package to save ("level" for the loaded map's package, "*" for every top level package), optionally followed by the
// top level flags in hex. Files go to Z:\dump_<name hash>.u (.unr for the level).
// This build keeps no name strings, so saved packages carry name hashes (game/unreal.h) in place of a name table.
#include <atomic>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "app/app.h"
#include "core/log.h"
#include "game/unreal.h"
#include "kernel/memory.h"
#include "xdk/hle.h"

using namespace kernel;

namespace {

constexpr uint32_t kSavePackage = 0x63E97;   // cdecl (outer, base, top level flags, wchar file, error, conform) BOOL
constexpr uint32_t kGError = 0x5B57E8;       // the FOutputDevice* SaveGame passes
constexpr uint32_t kPackageClass = 0x6012BC; // UPackage::StaticClass() cache
constexpr uint32_t kEngineLevel = 0x1D0;     // UGameEngine::GLevel
// UObject: +4 index, +0x18 outer, +0x1C flags, +0x20 name (hash), +0x24 class; UClass +0x2C super
constexpr uint32_t kIndex = 0x04, kOuter = 0x18, kFlags = 0x1C, kName = 0x20, kClass = 0x24, kSuper = 0x2C;
constexpr uint32_t kRfPublic = 0x4, kRfStandalone = 0x80000;
constexpr uint32_t kDataBegin = 0x5B03E0, kDataEnd = 0x6B2B58;  // default.xbe .data, where GObjObjects lives

int g_ticks = 0;
bool g_done = false;
uint32_t g_objects = 0;  // &GObjObjects (TArray<UObject*>: data, num, max)

bool Readable(uint32_t va, uint32_t size) { return mem::IsCommitted(va) && mem::IsCommitted(va + size - 1); }

// GObjObjects: the array whose live slots hold objects that know their own slot (UObject::Index)
uint32_t FindObjects() {
    for (uint32_t a = kDataBegin; a + 12 <= kDataEnd; a += 4) {
        if ((a & 0xFFF) == 0 && !Readable(a, 0x1000)) {
            a += 0xFFC;
            continue;
        }
        uint32_t data = R32(a), num = R32(a + 4), max = R32(a + 8);
        if (num < 4096 || num > max || max > 0x400000 || (data & 3) || data < 0x10000 || data >= 0x7FFF0000) continue;
        if (!Readable(data, num * 4)) continue;
        int good = 0, bad = 0;
        for (uint32_t i = 0; i < 512 && bad == 0; i++) {
            uint32_t o = R32(data + i * 4);
            if (!o) continue;
            if (Readable(o, 0x28) && R32(o + kIndex) == i) good++;
            else bad++;
        }
        if (bad == 0 && good >= 64) return a;
    }
    return 0;
}

bool IsA(uint32_t object, uint32_t cls) {
    for (uint32_t c = R32(object + kClass), depth = 0; c && depth < 64; c = R32(c + kSuper), depth++)
        if (c == cls) return true;
    return false;
}

uint32_t TopOuter(uint32_t object) {
    for (int depth = 0; depth < 64 && R32(object + kOuter); depth++) object = R32(object + kOuter);
    return object;
}

std::vector<std::string> ReadRequest(const std::filesystem::path& file) {
    std::vector<std::string> out;
    std::ifstream in(file);
    for (std::string line; std::getline(in, line);) {
        while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
        if (!line.empty() && line[0] != '#') out.push_back(line);
    }
    return out;
}

uint32_t Save(X86Context& ctx, uint32_t package, uint32_t base, uint32_t flags, const std::string& file) {
    uint32_t esp = ctx.esp;
    uint32_t buf = (esp - 0x400) & ~0xFu;
    for (size_t i = 0; i <= file.size(); i++) W16(buf + uint32_t(i) * 2, i < file.size() ? uint8_t(file[i]) : 0);
    ctx.esp = buf - 0x40;
    uint32_t ok = CallGuest(ctx, kSavePackage, {package, base, flags, buf, R32(kGError), 0});
    ctx.esp = esp;
    return ok;
}

void Dump(X86Context& ctx, uint32_t level, const std::vector<std::string>& request) {
    if (!g_objects) g_objects = FindObjects();
    if (!g_objects) {
        LOGR("package dump: GObjObjects not found");
        return;
    }
    uint32_t data = R32(g_objects), num = R32(g_objects + 4), package_class = R32(kPackageClass);
    LOGR("package dump: GObjObjects at %08X, %u slots, UPackage class %08X, level %08X", g_objects, num,
         package_class, level);
    // "<package> [top level flags hex]", "level", or "*": every top level package (the level's through "level")
    struct Item {
        std::string want;
        uint32_t package, forced;
        bool is_level;
    };
    std::vector<Item> items;
    uint32_t level_package = level ? R32(level + kOuter) : 0;
    auto add = [&](std::string want, uint32_t package, uint32_t forced, bool is_level) {
        for (const Item& it : items)
            if (it.package == package) return;
        items.push_back({std::move(want), package, forced, is_level});
    };
    auto out_dir = app::ExeDir() / "hdd";
    auto write_mem = [&](const std::string& tag, uint32_t va, uint32_t size) {
        if (!Readable(va, size)) {
            LOGR("package dump: %s %08X+%X not readable", tag.c_str(), va, size);
            return;
        }
        char file[96];
        std::snprintf(file, sizeof(file), "mem_%s_%08X.bin", tag.c_str(), va);
        std::ofstream(out_dir / file, std::ios::binary).write(reinterpret_cast<const char*>(HostPtr(va)), size);
        LOGR("package dump: wrote %s (%u bytes)", file, size);
    };
    for (const std::string& line : request) {
        std::string want = line.substr(0, line.find(' '));
        std::string rest = line.size() > want.size() ? line.substr(want.size() + 1) : "";
        // "inspect <object name> [bytes]": every object of that name, raw, with its class name hash in the log
        if (want == "inspect") {
            std::string name = rest.substr(0, rest.find(' '));
            uint32_t size = rest.size() > name.size() ? uint32_t(std::stoul(rest.substr(name.size() + 1), nullptr, 16)) : 0x200;
            for (uint32_t i = 0, h = game::unreal::Name(name); i < num; i++) {
                uint32_t o = R32(data + i * 4);
                if (!o || R32(o + kName) != h) continue;
                uint32_t cls = R32(o + kClass);
                LOGR("package dump: inspect %s = %08X class %08X (hash %08X) outer %08X", name.c_str(), o, cls,
                     cls ? R32(cls + kName) : 0, R32(o + kOuter));
                write_mem(name, o, size);
            }
            continue;
        }
        // "mem <address hex> <size hex>"
        if (want == "mem") {
            uint32_t va = uint32_t(std::stoul(rest, nullptr, 16));
            uint32_t size = uint32_t(std::stoul(rest.substr(rest.find(' ') + 1), nullptr, 16));
            write_mem("raw", va, size);
            continue;
        }
        uint32_t forced = line.size() > want.size() ? uint32_t(std::stoul(line.substr(want.size() + 1), nullptr, 16)) : 0;
        if (want == "*") {
            if (level_package) add("level", level_package, 0, true);
            for (uint32_t i = 0; i < num; i++) {
                uint32_t o = R32(data + i * 4);
                if (o && o != level_package && !R32(o + kOuter) && IsA(o, package_class)) {
                    char label[16];
                    std::snprintf(label, sizeof(label), "#%08X", R32(o + kName));
                    add(label, o, forced, false);
                }
            }
            continue;
        }
        bool is_level = want == "level";
        uint32_t package = 0;
        if (is_level) {
            package = level_package;
        } else {
            uint32_t name = game::unreal::Name(want);
            for (uint32_t i = 0; i < num && !package; i++) {
                uint32_t o = R32(data + i * 4);
                if (o && !R32(o + kOuter) && R32(o + kName) == name && IsA(o, package_class)) package = o;
            }
        }
        if (!package) {
            LOGR("package dump: %s not loaded", want.c_str());
            continue;
        }
        add(want, package, forced, is_level);
    }
    LOGR("package dump: %zu packages to save", items.size());
    for (const Item& item : items) {
        const std::string& want = item.want;
        uint32_t package = item.package, forced = item.forced;
        bool is_level = item.is_level;
        // flag histogram over the package's objects: which top level flags this build uses
        uint32_t count = 0, bits[32] = {};
        for (uint32_t i = 0; i < num; i++) {
            uint32_t o = R32(data + i * 4);
            if (!o || o == package || TopOuter(o) != package) continue;
            count++;
            for (uint32_t b = 0, f = R32(o + kFlags); b < 32; b++) bits[b] += f >> b & 1;
        }
        std::string hist;
        for (uint32_t b = 0; b < 32; b++)
            if (bits[b]) hist += " " + std::to_string(b) + ":" + std::to_string(bits[b]);
        uint32_t name = R32(package + kName);
        LOGR("package dump: %s = %08X (hash %08X), %u objects, flag bits%s", want.c_str(), package, name, count,
             hist.c_str());
        uint32_t base = 0, flags = 0;
        if (!is_level) {
            flags = forced ? forced : bits[19] ? kRfStandalone : bits[2] ? kRfPublic : 0;
            if (!flags) {
                LOGR("package dump: %s has no public or standalone objects, skipped", want.c_str());
                continue;
            }
        } else {
            base = level;
        }
        char file[64];
        std::snprintf(file, sizeof(file), "Z:\\dump_%08X.%s", name, is_level ? "unr" : "u");
        LOGR("package dump: saving %s to %s (base %08X, flags %X)", want.c_str(), file, base, flags);
        uint32_t ok = Save(ctx, package, base, flags, file);
        // Z: is the utility drive cache, which the game clears at boot: keep the file in hdd/dumps
        if (ok) {
            std::error_code ec;
            std::filesystem::create_directories(out_dir / "dumps", ec);
            std::filesystem::rename(out_dir / "Z" / (file + 3), out_dir / "dumps" / (file + 3), ec);
            if (ec) LOGR("package dump: could not move %s to hdd/dumps (%s)", file + 3, ec.message().c_str());
        }
        LOGR("package dump: %s %s", want.c_str(), ok ? "saved" : "FAILED");
    }
}

}  // namespace

namespace game {

void PackageDumpTick(X86Context& ctx, uint32_t engine, bool menu) {
    if (g_done || menu || !engine || ++g_ticks % 60) return;
    uint32_t level = R32(engine + kEngineLevel);
    if (!level) return;
    auto request = app::ExeDir() / "hdd" / "dump_packages.txt";
    std::error_code ec;
    if (!std::filesystem::exists(request, ec)) return;
    g_done = true;
    auto lines = ReadRequest(request);
    std::filesystem::rename(request, request.string() + ".done", ec);
    Dump(ctx, level, lines);
}

}  // namespace game

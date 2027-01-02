// r2recomp: translates the game's main.dol into C++ (one function per guest entry point).
//
//   r2recomp <main.dol> <config dir> <out dir> [--files N] [--region <ID> --map <addrmap.txt> [--extra <dir>]]
//
// <config dir> is the USA release's (config/GSWE64). For another release (--region GSWP64, ...)
// its addresses go through --map (config/<ID>/addrmap.txt, tools/region_match.py), and --extra
// adds that release's own hooks.txt (its own addresses). The code lands in namespace rt::<ID>.
//
// Writes <out>/funcs.h, <out>/code_NNN.cpp, <out>/table.cpp and <out>/functions.txt.
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>

#include "analysis.h"
#include "emit.h"

// --direct-mem1-only (the original Xbox build): only cached MEM1 constants are accessed directly;
// the uncached mirror and the locked cache are not part of the host block there (memory_xbox.cpp)
bool g_directMem1Only = false;
std::set<uint32_t> g_memoryOnly;  // functions of the DOL that never touch a hardware register (<extra>/memory_only.txt)

int main(int argc, char** argv) {
    if (argc < 4) {
        fprintf(stderr, "usage: r2recomp <main.dol> <config dir> <out dir> [--files N] [--region <ID> --map <file> [--extra <dir>]]\n");
        return 2;
    }
    int files = 48;
    std::string region = "GSWE64", mapPath, extraDir;
    for (int i = 4; i < argc; i++) {
        if (!strcmp(argv[i], "--files") && i + 1 < argc) files = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--region") && i + 1 < argc) region = argv[++i];
        else if (!strcmp(argv[i], "--map") && i + 1 < argc) mapPath = argv[++i];
        else if (!strcmp(argv[i], "--extra") && i + 1 < argc) extraDir = argv[++i];
        else if (!strcmp(argv[i], "--direct-mem1-only")) g_directMem1Only = true;
    }

    const auto t0 = std::chrono::steady_clock::now();
    Image img;
    if (!img.load(argv[1])) {
        fprintf(stderr, "cannot read %s\n", argv[1]);
        return 1;
    }
    Config cfg;
    cfg.region = region;
    if (region != "GSWE64" && (mapPath.empty() || !cfg.loadMap(mapPath))) {
        fprintf(stderr, "%s: needs --map <addrmap.txt> (the USA addresses translated)\n", region.c_str());
        return 1;
    }
    if (!cfg.load(argv[2], extraDir)) return 1;
    if (!extraDir.empty())
        if (FILE* f = fopen((extraDir + "/memory_only.txt").c_str(), "r")) {
            char line[256];
            while (fgets(line, sizeof line, f))
                if (line[0] != '#') g_memoryOnly.insert(uint32_t(strtoul(line, nullptr, 16)));
            fclose(f);
        }
    for (auto& n : cfg.notes) printf("  note: %s\n", n.c_str());
    for (uint32_t at : cfg.embedded) {
        if (!img.addEmbedded(at)) {
            fprintf(stderr, "no embedded image at %08X\n", at);
            return 1;
        }
    }
    for (auto& [a, v] : cfg.words)
        if (!img.setWord(a, v)) {
            fprintf(stderr, "hooks.txt: no word at %08X\n", a);
            return 1;
        }
    for (auto& s : img.sections)
        printf("  %-4s %08X-%08X %s\n", s.name.c_str(), s.addr, s.end(), s.text ? "text" : "data");
    Analysis an(img, cfg);
    an.run();
    // The register analysis sees jump tables and false entries the first pass cannot
    {
        NodeText text;
        for (int round = 0; round < 12; round++) {
            flow::Program p(img, an, cfg, text);
            std::set<uint32_t> inside;
            std::map<uint32_t, uint32_t> bases;
            p.check(inside, bases);
            if (!an.refine(bases, inside)) break;
        }
    }

    std::filesystem::create_directories(argv[3]);
    Emitter em(img, an, cfg);
    if (!em.write(argv[3], files)) return 1;
    // tools/decomp.py looks things up in the program too, and can't read disc images (in the build folder: never committed)
    if (region == "GSWE64") {
        const std::string path = std::string(argv[3]) + "/main.dol";
        std::ofstream dol(path, std::ios::binary);
        dol.write(reinterpret_cast<const char*>(img.file.data()), std::streamsize(img.file.size()));
        if (!dol.flush()) {
            fprintf(stderr, "cannot write %s\n", path.c_str());
            return 1;
        }
    }

    size_t insns = 0, tables = 0;
    for (auto& [e, f] : an.funcs) {
        insns += f.insns.size();
        tables += f.tables.size();
    }
    {
        std::ofstream lst(std::string(argv[3]) + "/functions.txt");
        for (auto& [e, f] : an.funcs) {
            char buf[128];
            snprintf(buf, sizeof buf, "%08X %6zu", e, f.insns.size());
            lst << buf;
            if (auto it = cfg.names.find(e); it != cfg.names.end()) lst << " " << it->second;
            lst << "\n";
        }
        for (auto& n : an.notes) lst << "# " << n << "\n";
        for (auto& n : em.program().notes) lst << "# " << n << "\n";
    }
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    printf("r2recomp: %zu functions, %zu instructions (with overlap), %zu jump tables, %zu notes, %.1fs\n",
           an.funcs.size(), insns, tables, an.notes.size(), secs);
    for (auto& [s, end] : an.codeLimit) printf("  code %08X-%08X\n", s, end);
    return 0;
}

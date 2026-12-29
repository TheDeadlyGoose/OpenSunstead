#pragma once
// Finds where a Block keeps its BlockLegacy pointer and where BlockLegacy keeps its name
// string, by looking at live blocks. The layout is hard-coded for 1.26.6x (Block+0x68,
// BlockLegacy+0xE8); when a game update moves it, block names cannot be read, every cell
// looks unloaded and the pathfinder reports "no path found" at once.
#include "World.h"
#include <cstdio>
#include <cstring>
#include "../../Core/Logger.h"

namespace SDK {
namespace blockprobe {

// SEH only, no C++ objects.
inline void* readPtr(const void* base, size_t off) {
    __try {
        void* p = (void*)((uintptr_t)base + off);
        if (!sdk_safe_ptr(p, sizeof(void*))) return nullptr;
        return *(void**)p;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

// True when a std::string at legacy+off holds a block-identifier-like name (a-z 0-9 _ : .).
inline bool identifierAt(void* legacy, size_t off, char* buf, size_t cap) {
    size_t len = 0;
    if (!legacy || !sdk_copy_cstr((void*)((uintptr_t)legacy + off), buf, cap, &len)) return false;
    if (len < 2 || len > 48) return false;
    bool letter = false;
    for (size_t i = 0; i < len; ++i) {
        const char c = buf[i];
        const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == ':' || c == '.';
        if (!ok) return false;
        if (c >= 'a' && c <= 'z') letter = true;
    }
    return letter;
}

// Samples: the block under the feet and a few neighbours (ground), and the two cells above
// the feet (normally air). Returns true and updates g_blockLegacyOffset / g_legacyNameOffset.
inline bool probe(BlockSource* bs, int x, int y, int z) {
    struct Sample { Block* b; bool air; };
    Sample s[6];
    int n = 0;
    const int dx[6] = { 0, 0, 0, 1, 0, -1 };
    const int dy[6] = { -1, 1, 2, -1, -2, -1 };
    for (int i = 0; i < 6; ++i) {
        Block* b = bs ? bs->getBlockRaw(BlockPos(x + dx[i], y + dy[i], z)) : nullptr;   // raw: getBlock() filters on the stale layout
        if (!b || !sdk_safe_ptr((void*)b, 0x200)) continue;
        s[n].b = b;
        s[n].air = dy[i] > 0;
        ++n;
    }
    char msg[260];
    if (n < 3) {
        std::snprintf(msg, sizeof(msg), "block layout probe: only %d readable blocks around %d,%d,%d", n, x, y, z);
        LOG_INFO(msg, "BlockProbe");
        return false;
    }

    int bestScore = -1;
    size_t bestX = 0, bestY = 0;
    char bestAir[64] = {}, bestGround[64] = {};
    for (size_t X = 0x08; X <= 0x1F8; X += 8) {
        void* L[6];
        bool okX = true;
        for (int i = 0; i < n; ++i) {
            L[i] = readPtr(s[i].b, X);
            if (!L[i] || !sdk_safe_ptr(L[i], 0x400)) { okX = false; break; }
        }
        if (!okX) continue;
        for (size_t Y = 0x08; Y <= 0x2F8; Y += 8) {
            char names[6][64];
            bool okY = true;
            for (int i = 0; i < n; ++i) {
                if (!identifierAt(L[i], Y, names[i], sizeof(names[i]))) { okY = false; break; }
            }
            if (!okY) continue;
            bool airOk = true, groundNotAir = false, plain = true, exactAir = false;
            for (int i = 0; i < n; ++i) {
                if (std::strchr(names[i], '.') || std::strchr(names[i], ':')) plain = false;
                if (s[i].air) {
                    if (!std::strstr(names[i], "air")) airOk = false;
                    if (std::strcmp(names[i], "air") == 0) exactAir = true;
                } else if (!std::strstr(names[i], "air")) {
                    groundNotAir = true;
                }
            }
            if (!airOk || !groundNotAir) continue;
            const int score = 1 + (plain ? 2 : 0) + (exactAir ? 1 : 0);
            if (score > bestScore) {
                bestScore = score;
                bestX = X;
                bestY = Y;
                for (int i = 0; i < n; ++i) {
                    if (s[i].air) std::snprintf(bestAir, sizeof(bestAir), "%s", names[i]);
                    else std::snprintf(bestGround, sizeof(bestGround), "%s", names[i]);
                }
            }
        }
    }

    if (bestScore >= 0) {
        g_blockLegacyOffset = bestX;
        g_legacyNameOffset = bestY;
        std::snprintf(msg, sizeof(msg),
                      "block layout found: legacy at Block+0x%zX, name at BlockLegacy+0x%zX (air='%s', ground='%s')",
                      bestX, bestY, bestAir, bestGround);
        LOG_INFO(msg, "BlockProbe");
        return true;
    }

    // Not found: log what each pointer slot of the ground block leads to, for offline analysis.
    std::snprintf(msg, sizeof(msg), "block layout probe FAILED at %d,%d,%d (%d samples); candidates for the ground block:", x, y, z, n);
    LOG_INFO(msg, "BlockProbe");
    int lines = 0;
    for (size_t X = 0x08; X <= 0x1F8 && lines < 12; X += 8) {
        void* L = readPtr(s[0].b, X);
        if (!L || !sdk_safe_ptr(L, 0x400)) continue;
        char buf[64];
        char line[260];
        int len = std::snprintf(line, sizeof(line), "  Block+0x%zX -> %p:", X, L);
        int hits = 0;
        for (size_t Y = 0x08; Y <= 0x2F8 && hits < 3 && len < 200; Y += 8) {
            if (identifierAt(L, Y, buf, sizeof(buf))) {
                len += std::snprintf(line + len, sizeof(line) - len, " +0x%zX='%s'", Y, buf);
                ++hits;
            }
        }
        if (hits) { LOG_INFO(line, "BlockProbe"); ++lines; }
    }
    return false;
}

} // namespace blockprobe
} // namespace SDK

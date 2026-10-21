#pragma once
// Compact replay format: the order events for one symbol, extracted from a
// NASDAQ ITCH 5.0 feed by tools/itch_extract.cpp and replayed by
// bench/bench_replay.cpp.

#include <cstdint>
#include <cstdio>
#include <vector>

namespace replay {

enum class Op : std::uint8_t {
    Add,      // A, F: new resting order
    Reduce,   // E, C: execution against a resting order; X: partial cancel
    Delete,   // D: order removed
    Replace,  // U: order removed and a new one added with a new id, price and size
};

struct Rec {
    std::uint64_t id;      // order reference number (the original one for Replace)
    std::uint64_t new_id;  // Replace only
    std::uint32_t qty;     // shares
    std::uint32_t price;   // in 1/10000 dollar, as in ITCH
    Op op;
    std::uint8_t buy;  // 1 = buy side; for Replace, the side of the original order
};

inline bool save(const char* path, const std::vector<Rec>& recs) {
    std::FILE* f = std::fopen(path, "wb");
    if (!f) return false;
    bool ok = std::fwrite(recs.data(), sizeof(Rec), recs.size(), f) == recs.size();
    return std::fclose(f) == 0 && ok;
}

inline std::vector<Rec> load(const char* path) {
    std::vector<Rec> recs;
    std::FILE* f = std::fopen(path, "rb");
    if (!f) return recs;
    Rec r;
    while (std::fread(&r, sizeof r, 1, f) == 1) recs.push_back(r);
    std::fclose(f);
    return recs;
}

}  // namespace replay

// Reads an uncompressed NASDAQ ITCH 5.0 stream on stdin and either counts
// order messages per symbol (`count`) or writes one symbol's order events in
// the compact replay format (`extract SYMBOL OUT`).
//
//   gzip -dc 20181228.PSX_ITCH_50.gz | ./build/itch_extract count | sort -k2 -n | tail
//   gzip -dc 20181228.PSX_ITCH_50.gz | ./build/itch_extract extract SPY data/replay.bin

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#include "../bench/replay.h"

static std::uint64_t be(const unsigned char* p, int n) {
    std::uint64_t v = 0;
    for (int i = 0; i < n; ++i) v = (v << 8) | p[i];
    return v;
}

int main(int argc, char** argv) {
    if (argc < 2 || (std::strcmp(argv[1], "extract") == 0 && argc < 4)) {
        std::fprintf(stderr, "usage: itch_extract count | extract SYMBOL OUT\n");
        return 2;
    }
    const bool extract = std::strcmp(argv[1], "extract") == 0;
    std::string want = extract ? argv[2] : "";
    want.resize(8, ' ');  // ITCH pads symbols with spaces to 8 bytes

    std::unordered_map<std::uint16_t, std::string> symbol;  // stock locate -> symbol
    std::unordered_map<std::uint16_t, std::uint64_t> count;
    std::unordered_map<std::uint64_t, std::uint8_t> side;  // live order -> buy?
    std::vector<replay::Rec> out;
    int target = -1;
    std::uint64_t messages = 0, bytes = 0;
    unsigned char len[2], m[64];
    while (std::fread(len, 1, 2, stdin) == 2) {
        const std::size_t n = (std::size_t{len[0]} << 8) | len[1];
        if (n > sizeof m || std::fread(m, 1, n, stdin) != n) {
            std::fprintf(stderr, "truncated or oversized message after %llu messages\n", (unsigned long long)messages);
            return 1;
        }
        ++messages, bytes += n + 2;
        const char type = static_cast<char>(m[0]);
        const auto locate = static_cast<std::uint16_t>(be(m + 1, 2));
        if (type == 'R') {
            symbol[locate] = std::string(reinterpret_cast<char*>(m + 11), 8);
            if (extract && symbol[locate] == want) target = locate;
            continue;
        }
        if (!std::strchr("AFECXDU", type)) continue;
        if (!extract) {
            ++count[locate];
            continue;
        }
        if (locate != target) continue;
        replay::Rec r{};
        r.id = be(m + 11, 8);
        switch (type) {
            case 'A':
            case 'F':
                r.op = replay::Op::Add;
                r.buy = m[19] == 'B';
                r.qty = static_cast<std::uint32_t>(be(m + 20, 4));
                r.price = static_cast<std::uint32_t>(be(m + 32, 4));
                side[r.id] = r.buy;
                break;
            case 'E':
            case 'C':
            case 'X':
                r.op = replay::Op::Reduce;
                r.qty = static_cast<std::uint32_t>(be(m + 19, 4));
                break;
            case 'D':
                r.op = replay::Op::Delete;
                side.erase(r.id);
                break;
            case 'U':
                r.op = replay::Op::Replace;
                r.new_id = be(m + 19, 8);
                r.qty = static_cast<std::uint32_t>(be(m + 27, 4));
                r.price = static_cast<std::uint32_t>(be(m + 31, 4));
                r.buy = side.count(r.id) ? side[r.id] : 0;
                side[r.new_id] = r.buy;
                side.erase(r.id);
                break;
        }
        out.push_back(r);
    }
    if (!extract) {
        for (auto& [loc, c] : count) std::printf("%s %llu\n", symbol[loc].c_str(), (unsigned long long)c);
        std::fprintf(stderr, "%llu messages, %llu bytes\n", (unsigned long long)messages, (unsigned long long)bytes);
        return 0;
    }
    if (target < 0) {
        std::fprintf(stderr, "symbol not found in stock directory\n");
        return 1;
    }
    if (!replay::save(argv[3], out)) {
        std::perror(argv[3]);
        return 1;
    }
    std::fprintf(stderr, "%llu messages read (%llu bytes); %zu order events for %s written to %s\n",
                 (unsigned long long)messages, (unsigned long long)bytes, out.size(), argv[2], argv[3]);
    return 0;
}

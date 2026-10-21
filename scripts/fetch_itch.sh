#!/bin/sh
# Downloads NASDAQ's public ITCH 5.0 sample for the PSX exchange, 2018-12-28
# (849 MB gzip, from https://emi.nasdaq.com/ITCH/), and extracts SPY's order
# events to data/replay.bin. The feed file is not committed to the repo.
set -e
cd "$(dirname "$0")/.."
FILE=data/20181228.PSX_ITCH_50.gz
SIZE=848675534
mkdir -p data
if [ ! -f "$FILE" ] || [ "$(wc -c < "$FILE" | tr -d ' ')" != "$SIZE" ]; then
    curl -sSfL -o "$FILE" "https://emi.nasdaq.com/ITCH/Nasdaq%20PSX%20ITCH/20181228.PSX_ITCH_50.gz"
fi
[ "$(wc -c < "$FILE" | tr -d ' ')" = "$SIZE" ] || { echo "unexpected size for $FILE" >&2; exit 1; }
[ -f data/replay.bin ] || gzip -dc "$FILE" | ./build/itch_extract extract SPY data/replay.bin

#!/usr/bin/env bash
# Downloads one NASDAQ ITCH day, checks it, keeps only the feature rows, and
# deletes the raw file.
#
#   tools/process_day.sh 2019-01-30 01302019.NASDAQ_ITCH50.gz            # train / validation day
#   tools/process_day.sh 2019-12-30 12302019.NASDAQ_ITCH50.gz --predict  # test day
#
# Writes data/<day>/<SYMBOL>.rows and data/<day>/*.log. A day is kept only if
# the download is complete, it decodes cleanly and has zero violations.
# --predict (needs trained weights in cpp/features/model_weights.hpp) also
# saves the C++ predictions, times them, and requires the top-of-book file to
# be the same with prediction on and off. The timed pass runs on its own so the
# other passes don't disturb it.
set -euo pipefail
cd "$(dirname "$0")/.."

day=$1 file=$2 predict=${3:-}
base=${ITCH_URL:-https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH}
symbols=AAPL,MSFT,AMD,QQQ
out=data/$day
raw=data/raw/$file

make -s build/itch_stats build/itch_replay build/itch_features
if [[ -e $out/OK ]]; then echo "$day: already processed"; exit 0; fi
rm -rf "$out.partial"
mkdir -p "$out.partial" data/raw
[[ -e $raw ]] || { curl -fsS --retry 8 --retry-all-errors -C - -o "$raw.part" "$base/$file"; mv "$raw.part" "$raw"; }

# Each pass decompresses for itself; pipefail also turns a corrupt .gz into a failure.
gzip -dc "$raw" | build/itch_stats - > "$out.partial/stats.log" & a=$!
gzip -dc "$raw" | build/itch_replay --symbols $symbols --tob "$out.partial/tob-off.csv" - > "$out.partial/replay.log" & b=$!
gzip -dc "$raw" | build/itch_features --symbols $symbols --out "$out.partial" - > "$out.partial/features.log" & c=$!
ok=1
for p in $a $b $c; do wait "$p" || ok=0; done
if [[ $ok == 0 ]]; then
    echo "$day: FAILED a check; see $out.partial/*.log. Raw file kept at $raw" >&2
    exit 1
fi

if [[ $predict == --predict ]]; then
    gzip -dc "$raw" | build/itch_replay --symbols $symbols --predict --predictions "$out.partial" \
        --tob "$out.partial/tob-on.csv" - > "$out.partial/predict.log"
    cmp "$out.partial/tob-off.csv" "$out.partial/tob-on.csv"
    echo "top-of-book files identical with prediction on and off: $(wc -l < "$out.partial/tob-on.csv") lines" \
        >> "$out.partial/predict.log"
    gzip -dc "$raw" | build/itch_replay --symbols $symbols --predict --latency - > "$out.partial/latency.log"
fi
rm -f "$out.partial"/tob-*.csv
touch "$out.partial/OK"
rm -rf "$out"
mv "$out.partial" "$out"
rm "$raw"
echo "$day: ok"
cat "$out/features.log"

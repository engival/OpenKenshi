#!/bin/bash
# roadedit (kenshi-ix9r, step 2 kenshi-wsm5: edit, save, undo / redo, the sim loader reads the saved file): run.sh OUT. A headless `--fly --debug --at Hub` client, the overlay on, `roads next`: the dumped suspect must be the Hub spike
# (road 1542 (424-Newwworld) marker 3, at -51032.7 1539.6 2782.9, the top of desktop-findings/roads_export/audit/road_suspects.tsv), and the second `roads next`
# then `roads prev` must come back to it. Step yd3e: the normalized network, its counts and rows; shots of 1886/1601 and 837/532 raw, normalized, ghost. Shots in OUT. No server. Prints "roadedit: PASS" or exits 1.
. "$(dirname "${BASH_SOURCE[0]}")/../../tools/help.sh"; help_flag "$@"
set -u
. "$(dirname "${BASH_SOURCE[0]}")/../need_data.sh"
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
tree=$(cd "$here/../../.." && pwd)
# the audit table is a findings file, not in the repo: $ROAD_SUSPECTS, else the desktop's findings, else ds's read-only mount of them; absent: its checks are skipped
audit=${ROAD_SUSPECTS:-}
for f in "$HOME/git/kenshi/kenshi-inspect/findings/roads_export/audit/road_suspects.tsv" "$HOME/git/kenshi/desktop-findings/roads_export/audit/road_suspects.tsv"
do
	[ -z "$audit" ] && [ -f "$f" ] && audit=$f
done
[ -n "$audit" ] || echo "roadedit: SKIP the audit checks (no road_suspects.tsv; set ROAD_SUSPECTS)"
out=$(mkdir -p "${1:?out dir}" && cd "$1" && pwd)
sed "s#OUTDIR#$out#g" "$here/roads.txt" > "$out/script.txt"
cd "$tree" && nice -n 10 timeout 300 client/tools/headless.sh -- stdbuf -oL "$tree/client/build/kclient" --fly --debug --at Hub --road-fixups "$out/roads_test.tsv" --set "debug.road_suspects=$audit" --script "$out/script.txt" > "$out/client.log" 2>&1
rc=$?
grep -E "^(roads)" "$out/client.log"
echo "sg errors: $(grep -c '\[sg\]\[error\]' "$out/client.log")"
dumps=$(grep -E "^roads suspect " "$out/client.log")
first=$(echo "$dumps" | sed -n 1p)
fail=0
case "$first" in *"marker 3/"*"(-51032."*", 1539."*", 2782."*) ;; *) echo "roadedit: the first suspect is not the Hub spike: $first"; fail=1 ;; esac
[ "$(echo "$dumps" | grep -c .)" -ge 6 ] || { echo "roadedit: missing dump lines"; fail=1; }
# 6 lines: each next / prev prints once itself and once for the dump; the 1st and the 5th (after prev) describe the same marker
[ "$(echo "$dumps" | sed -n 1p)" = "$(echo "$dumps" | sed -n 5p)" ] || { echo "roadedit: next, next, prev did not come back to the first suspect"; fail=1; }
# step 1b (kenshi-tqtd): the list row, the marks, the scripted click, the kinds (item 8), the click on empty ground
all=$(grep -E "^roads" "$out/client.log")
echo "$all" | grep -qE "^roads suspect 1/.*road 424-Newwworld \(#1542 .*marker 3/.*kind reversal mark BAD" || { echo "roadedit: row 0 / mark bad: the Hub spike is not the marked top reversal"; fail=1; }
echo "$all" | grep -qE "^roads mark 424-Newwworld \(#1542 .* marker 3: BAD" || { echo "roadedit: the marks dump lacks the spike as BAD"; fail=1; }
echo "$all" | grep -qE "^roads marker: road 424-Newwworld \(#1542 .*marker 2/" || { echo "roadedit: the scripted click on 1542 marker 2 did not select it"; fail=1; }
echo "$all" | grep -qE "^roads mark 424-Newwworld \(#1542 .* marker 2: UNSURE" || { echo "roadedit: the marks dump lacks marker 2 as UNSURE"; fail=1; }
echo "$all" | grep -E "^roads suspect " | grep -E "road .* \(#1022 .*marker 3/" | grep -q "kind overlap" || { echo "roadedit: 1886-Newwworld #3 (index 1022) is not kind overlap"; fail=1; }
echo "$all" | grep -E "^roads suspect " | grep -E "road .* \(#1932 .*marker 5/" | grep -q "kind T-junction" || { echo "roadedit: 837-Newwworld #5 (index 1932) is not kind T-junction"; fail=1; }
# kenshi-yd3e: the same data after normalization (the sim's network). Raw suspects 19 = 17 bent + the overlap and T-junction ones; normalized has no overlap / T-junction suspect, the Hub spike stays the top reversal
echo "$all" | grep -E "^roads (suspects (raw|normalized)|counts|normalization|generated)"
echo "$all" | grep -qE "^roads suspects raw: 19 .*1 overlap" || { echo "roadedit: the raw suspects are not 19 with the overlap one"; fail=1; }
echo "$all" | grep -E "^roads suspects normalized:" | grep -qE "overlap|T-junction" && { echo "roadedit: the normalized network still has overlap / T-junction suspects"; fail=1; }
echo "$all" | grep -qE "^roads suspects normalized: [0-9]+ " || { echo "roadedit: no normalized suspect count"; fail=1; }
echo "$all" | grep -qE "^roads counts: view normalized; suspects raw 19 .*normalized [0-9]+ \([0-9]+ reversal\); .*T-split; .*overlap-merged; .*repeat-merged" || { echo "roadedit: roads counts lacks the before / after and the kinds"; fail=1; }
echo "$all" | grep -E "^roads suspect 1/[0-9]+: " | grep -q "(-51032\.[0-9], 1539\.[0-9], 2782\.[0-9]) .*kind reversal" || { echo "roadedit: the Hub spike is not the normalized top reversal"; fail=1; }
echo "$all" | grep -E "^roads marker: .*change overlap-merged at" | grep -q "1601-Newwworld" || { echo "roadedit: 1601 is not listed as an overlap-merged row"; fail=1; }
echo "$all" | grep -E "^roads marker: .*change overlap-merged at" | grep -q "1886-Newww Fixes" || { echo "roadedit: 1886 is not listed as an overlap-merged row"; fail=1; }
echo "$all" | grep -E "^roads marker: .*change T-split at" | grep -q "837-Newwworld" || { echo "roadedit: 837/532 is not listed as a T-split row"; fail=1; }
echo "$all" | grep -E "^roads marker: .*change overlap-merged at" | grep -q "837-Newwworld" || { echo "roadedit: 837/532 is not listed as an overlap-merged row"; fail=1; }
echo "$all" | grep -qE "^roads change [0-9]+/[0-9]+: T-split" || { echo "roadedit: the list has no T-split row"; fail=1; }
echo "$all" | grep -E "^roads (marker|suspect)" | grep -q "origin generated line" || { echo "roadedit: no marker carries its generated-row origin"; fail=1; }
[ "$(echo "$all" | grep -E "^roads: none selected" | wc -l)" -ge 1 ] || { echo "roadedit: a click on empty ground did not clear the selection"; fail=1; }
# kenshi-wsm5 (step 2): the move of 424-Newwworld #3 onto (-51268, ground, 826), the save, the sim's loader on the saved file, undo, redo, insert, delete, mark, a pointer drag, the audit rows
echo "$all" | grep -E "^roads (table|length|verify|saved|undo|redo|drag|audit:)" | grep -v "^roads audit row"
tab=$(echo "$all" | grep -E "^roads table: ")
echo "$tab" | sed -n 1p | grep -qE "^roads table: 0 rows" || { echo "roadedit: the table does not start empty"; fail=1; }
echo "$tab" | sed -n 2p | grep -qE "^roads table: 1 rows, 1 applied, 0 skipped, unsaved" || { echo "roadedit: after the move the table is not one applied row"; fail=1; }
echo "$all" | grep -qE "^roads table 1/1: move 424-Newwworld #3 -> \(-51268\.00, [0-9.-]+, 826\.00\): applied, road length" || { echo "roadedit: the move row is not 424-Newwworld #3 -> (-51268, ground, 826)"; fail=1; }
saved="$out/roads_saved.tsv"
[ -s "$saved" ] || { echo "roadedit: no saved file"; fail=1; }
rows=$(grep -vE '^(#|road	)' "$saved" | grep -c .)
[ "$rows" = 1 ] && grep -vE '^(#|road	)' "$saved" | grep -qP '^424-Newwworld\tmove\t3\t-51268\.00\t[0-9.-]+\t826\.00\t-51032\.7[0-9]\t2782\.9[0-9]\tok' || { echo "roadedit: the saved file is not a single move row for 424-Newwworld #3 ($rows rows)"; fail=1; }
echo "$all" | grep -E "^roads verify " | grep -qE "sim loader [0-9]+ roads \([0-9]+ patched\), editor [0-9]+ patched, [0-9]+ compared, max length diff 0\.0000, SAME" || { echo "roadedit: the sim's loader does not read the saved file as the editor shows it"; fail=1; }
len=$(echo "$all" | grep -E "^roads length 424-Newwworld" )
st=$(echo "$len" | sed -n 2p | sed -E 's/.*stretch markers 2\.\.4: ([0-9.]+).*/\1/')
awk -v s="$st" 'BEGIN{exit !(s>600 && s<780)}' || { echo "roadedit: the patched stretch 2..4 is $st u, not about 690"; fail=1; }
echo "stretch markers 2..4 after the move: $st u (the user's 690)"
echo "$tab" | sed -n 3p | grep -qE "^roads table: 0 rows" || { echo "roadedit: undo did not empty the table"; fail=1; }
echo "$tab" | sed -n 4p | grep -qE "^roads table: 1 rows, 1 applied" || { echo "roadedit: redo did not bring the row back"; fail=1; }
[ "$(echo "$len" | sed -n 2p)" = "$(echo "$len" | sed -n 4p)" ] || { echo "roadedit: the road after redo is not the road after the move"; fail=1; }
[ "$(echo "$len" | sed -n 1p | sed -E 's/.*(stored [0-9.]+).*/\1/')" = "$(echo "$len" | sed -n 3p | sed -E 's/.*(stored [0-9.]+).*/\1/')" ] || { echo "roadedit: undo did not bring the original road length back"; fail=1; }
echo "$all" | grep -qE "^roads table [0-9]/[0-9]: insert 424-Newwworld #5 -> .*: applied" || { echo "roadedit: no insert row after marker 5"; fail=1; }
echo "$all" | grep -qE "^roads marker: road 424-Newwworld \(#[0-9]+ .*marker 6/21 .*patched" || { echo "roadedit: the inserted marker is not marker 6/21 of the patched road"; fail=1; }
echo "$all" | grep -qE "^roads table [0-9]/[0-9]: mark 424-Newwworld #5 ok: applied" || { echo "roadedit: no mark row for marker 5"; fail=1; }
echo "$all" | grep -qE "^roads table [0-9]/[0-9]: move 424-Newwworld #8 -> " || { echo "roadedit: the pointer drag made no move row for marker 8"; fail=1; }
[ -z "$audit" ] || echo "$all" | grep -qE "^roads audit: [0-9]+ rows .*road_suspects.tsv\), [0-9]+ matched" || { echo "roadedit: the audit table did not load"; fail=1; }
[ -z "$audit" ] || echo "$all" | grep -qE "^roads audit row [0-9]+/[0-9]+: 424-Newwworld #3 reversal_spike .* matched" || { echo "roadedit: the audit row of the Hub spike did not match"; fail=1; }
[ -z "$audit" ] || echo "$all" | grep -qE "^roads (marker|suspect).*424-Newwworld .*marker 3/.* audit reversal_spike size 3075 u fix: drop marker 3" || { echo "roadedit: the Hub spike's line lacks its audit kind, size and fix"; fail=1; }
echo "$all" | grep -qE "^roads suspect 1/.*width 80 " || { echo "roadedit: the road width is not shown"; fail=1; }
for f in roads_edit_before roads_edit_after roads_edit_wide roads_edit_panel; do [ -s "$out/$f.png" ] || [ -s "$out/$f.webp" ] || { echo "roadedit: no shot $f"; fail=1; }; done
for f in roads_spike roads_second roads_panel roads_off roads_1601_normalized roads_1601_raw roads_1601_ghost roads_1886_normalized roads_1886_raw roads_837_split_normalized roads_837_normalized roads_837_raw roads_837_ghost roads_panel_normalized; do [ -s "$out/$f.png" ] || [ -s "$out/$f.webp" ] || { echo "roadedit: no shot $f"; fail=1; }; done
# kenshi-1toy (step 5): the route preview. The far-order route past the Hub between 424-Newwworld's ends, by RoadNetwork::route over the live network and over the generated-only one
rl=$(echo "$all" | grep -E "^roads route")
echo "$rl" | grep -E "^roads route( \(|:| check)" | cut -c1-260
wpe() { echo "$1" | grep -E "^roads route waypoints edited:" | sed -n "$2p" | sed 's/^[^:]*://'; }
wpo() { echo "$1" | grep -E "^roads route waypoints original:" | sed -n "$2p" | sed 's/^[^:]*://'; }
near() { echo "$1" | tr ' ' '\n' | awk -F, -v x=-51032.7 -v z=2782.9 'NF==2{d=sqrt(($1-x)^2+($2-z)^2); if(m==""||d<m)m=d} END{print (m==""?999999:m)}'; }
[ -n "$(wpo "$rl" 1)" ] || { echo "roadedit: no original route before the move"; fail=1; }
[ "$(wpe "$rl" 1)" = "$(wpo "$rl" 1)" ] || { echo "roadedit: with an empty table the edited route differs from the original"; fail=1; }
no=$(near "$(wpo "$rl" 1)")
echo "original route closest waypoint to the Hub spike: $no u"
awk -v d="$no" 'BEGIN{exit !(d<300)}' || { echo "roadedit: the original route does not pass the Hub spike (nearest $no u)"; fail=1; }
[ -n "$(wpe "$rl" 2)" ] || { echo "roadedit: no edited route after the move"; fail=1; }
ne=$(near "$(wpe "$rl" 2)")
echo "edited route closest waypoint to the Hub spike after the move: $ne u"
awk -v d="$ne" 'BEGIN{exit !(d>1000)}' || { echo "roadedit: the edited route still enters the town at the spike (nearest $ne u)"; fail=1; }
echo "$rl" | grep -E "^roads route \(-50300, 1300\)" | sed -n 2p | grep -qE "edited [0-9]+ u \([0-9]+ waypoints, \+[0-9]+ u legs, 0 reversals\) \| original [0-9]+ u \([0-9]+ waypoints, \+[0-9]+ u legs, [1-9][0-9]* reversals\)" || { echo "roadedit: after the move the edited route must have 0 reversals and the original its spike's"; fail=1; }
le=$(echo "$rl" | grep -E "^roads route \(-50300, 1300\)" | sed -n 2p | sed -E 's/.*edited ([0-9]+) u.*/\1/'); lo=$(echo "$rl" | grep -E "^roads route \(-50300, 1300\)" | sed -n 2p | sed -E 's/.*original ([0-9]+) u.*/\1/')
awk -v e="$le" -v o="$lo" 'BEGIN{exit !(e>0 && e+2000<o)}' || { echo "roadedit: the edited route ($le u) is not shorter than the original ($lo u) by the spike's detour"; fail=1; }
echo "route length edited $le u, original $lo u"
echo "$rl" | grep -qE "^roads route check .*roads_saved.tsv: sim loader route [0-9]+ waypoints, .*SAME" || { echo "roadedit: the sim's loader on the saved table does not give the editor's route"; fail=1; }
[ "$(echo "$rl" | grep -cE "^roads route click \(([0-9]+), ([0-9]+)\) -> ground .*, back on screen \(([0-9]+)\.[0-9], ([0-9]+)\.[0-9]\)$")" -ge 2 ] && echo "$rl" | grep "^roads route click" | awk '{gsub(/[(),]/,""); if ($4-$(NF-1)>1||$(NF-1)-$4>1||$5-$NF>1||$NF-$5>1) bad=1} END{exit bad}' || { echo "roadedit: a pointer click is not picked back onto the same pixel"; fail=1; }
[ "$(echo "$rl" | grep -cE "^roads route: (From|To) ")" -ge 6 ] || { echo "roadedit: the two pointer clicks did not set From and To"; fail=1; }
for f in roads_route roads_route_short; do [ -s "$out/$f.png" ] || [ -s "$out/$f.webp" ] || { echo "roadedit: no shot $f"; fail=1; }; done
[ "$rc" -eq 0 ] || { echo "roadedit: client rc $rc"; fail=1; }
[ "$fail" -eq 0 ] || { echo "roadedit: FAIL"; exit 1; }
echo "roadedit: PASS"

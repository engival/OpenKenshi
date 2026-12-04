# kenshi-3ulu6: resolve interactable (thing) ids by kind, name and place at run time: a scenario's ids move when the sim gains or loses a building or item (the Hub ids went stale with ksim b73304a7e), so a script names the thing, not its number.
# Source it after charids.sh (probe_char_ids already leaves the client's `dump things` in idprobe.log beside the ids file), then:
#   thing_table IDPROBE_LOG OUTFILE   writes "KIND<TAB>ID<TAB>NAME<TAB>X<TAB>Z" lines (the `thing` lines of the log, id order, one per id).
#   thing_id TABLE KIND [NAME] [X,Z] [N]   prints the id of the Nth (default 1st) thing of that kind (1 door, 2 item, 3 container, 4 producer, 5 bed,
#                                       12 machine, B a player's building) with that name (NAME empty: any), nearest to X,Z when given, else lowest id; non-zero plus a message when none.
#   thingids_fill SCRIPT TABLE OUTFILE   writes SCRIPT to OUTFILE with every @T:KIND:NAME~X,Z#N@ resolved (NAME, ~X,Z and #N each optional;
#                                       e.g. @T:2:Grog~-50560,-1200#2@, @T:1:~-50616,-1157@ for a door); non-zero (a message per placeholder) when one is absent.
#                                       Comment lines (leading #) are left alone. Run it before charids_fill: that one reads every other @..@ as a character.
. "$(dirname "${BASH_SOURCE[0]}")/../tools/help.sh"; help_flag "$@"
thing_table() {
	# (a player's building comes from the log's `dump playerbuildings` as kind B, its name the record's sid: @T:B:4092-TwoStorey.mod@)
	{
		sed -n 's/^thing \([0-9][0-9]*\) kind \([0-9][0-9]*\) record [0-9]* "\([^"]*\)" at \(-\{0,1\}[0-9.]*\) [-0-9.]* \(-\{0,1\}[0-9.]*\) .*/\2\t\1\t\3\t\4\t\5/p' "$1"
		sed -n 's/^pbuilding \([0-9][0-9]*\) "\([^"]*\)" .* at \(-\{0,1\}[0-9.]*\) [-0-9.]* \(-\{0,1\}[0-9.]*\) drawn .*/B\t\1\t\2\t\3\t\4/p' "$1"
	} | sort -t$'\t' -k2,2n -u > "$2"
	[ -s "$2" ]
}
thing_id() {
	local id
	id=$(awk -F'\t' -v k="$2" -v name="${3:-}" -v pt="${4:-}" -v want="${5:-1}" '
		BEGIN { if (pt != "") { split(pt, p, ","); } }
		$1 == k && (name == "" || $3 == name) { n++; id[n] = $2; d[n] = pt == "" ? n : ($4 - p[1]) ^ 2 + ($5 - p[2]) ^ 2 }
		END { for (i = 1; i <= n; i++) { r = 1; for (j = 1; j <= n; j++) { if (d[j] < d[i] || (d[j] == d[i] && j < i)) { r++ } } if (r == want) { print id[i]; exit } } }' "$1")
	[ -n "$id" ] || { echo "thingids: no thing of kind $2 named '${3:-}'${4:+ near $4}${5:+ (#$5)} in $1" >&2; return 1; }
	echo "$id"
}
thingids_fill() {
	local script=$1 table=$2 out=$3 ph kind rest name pt occ tid
	local -a sedargs=()
	while IFS= read -r ph
	do
		kind=${ph%%:*} rest=${ph#*:} occ=1 pt=
		case $rest in *'#'*) occ=${rest##*#} rest=${rest%#*} ;; esac
		case $rest in *'~'*) pt=${rest##*~} rest=${rest%~*} ;; esac
		name=$rest
		tid=$(thing_id "$table" "$kind" "$name" "$pt" "$occ") || return 1
		sedargs+=(-e "s|@T:$ph@|$tid|g")
	done < <(grep -o '@T:[^@]*@' < <(grep -v '^[[:space:]]*#' "$script") | sed 's/^@T://; s/@$//' | sort -u)
	if [ ${#sedargs[@]} -eq 0 ]; then cp "$script" "$out"; else sed "${sedargs[@]}" "$script" > "$out"; fi
}

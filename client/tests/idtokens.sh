# kenshi-k16.2.585: ids in a test are the client's run-time tokens (@char:NAME@, @thing:[KIND:]NAME[~X,Z][#k]@, @building:SID@, README "Id tokens"), resolved when the
# script line runs; the runners fill nothing in. Only an EXPECTED file (the lines a check diffs the log against) holds ids the runner cannot know before the run: it
# may name the same tokens, and these two functions turn them into the run's ids. Source it, then:
#   idtok_script SCRIPT EXPECTED OUT   writes SCRIPT to OUT with, in front, one `1 echo idtokN=<token>` per distinct token of EXPECTED (the script clock holds on frame 1
#                                      until the wire resolves it); EXPECTED may be absent or hold no token.
#   idtok_expected EXPECTED LOG OUT    writes EXPECTED to OUT with each token replaced by the id the run echoed into LOG (`script echo: idtokN=<id>`); non-zero (a message) when one was
#                                      not echoed (the run ended before the token resolved). A `<<NAME>>` in EXPECTED is the id the script itself echoed
#                                      (`<f> echo NAME=<token>`) at the frame its click runs, for a token whose answer moves during the run (a picked-up item).
. "$(dirname "${BASH_SOURCE[0]}")/../tools/help.sh"; help_flag "$@"
idtok_tokens() { [ -f "$1" ] && grep -o '@\(char\|thing\|building\):[^@]*@' "$1" | sort -u; }
idtok_script() {
	{
		local n=0 tok
		while IFS= read -r tok; do n=$((n+1)); printf '1 echo idtok%d=%s\n' "$n" "$tok"; done < <(idtok_tokens "$2")
		cat "$1"
	} > "$3"
}
idtok_expected() {
	local n=0 tok id map=$3.map rc=0
	: > "$map"
	while IFS= read -r tok
	do
		n=$((n+1))
		id=$(sed -n "s/^script echo: idtok$n=//p" "$2" | head -1)
		[ -n "$id" ] || { echo "idtokens: no id echoed for $tok (see $2)" >&2; rc=1; continue; }
		printf '%s\t%s\n' "$tok" "$id" >> "$map"
	done < <(idtok_tokens "$1")
	awk -F'\t' 'FILENAME == ARGV[1] { id[$1] = $2; next } { for (t in id) { while ((i = index($0, t)) > 0) { $0 = substr($0, 1, i - 1) id[t] substr($0, i + length(t)) } } print }' "$map" "$1" > "$3"
	local nm
	for nm in $(grep -o '<<[A-Za-z0-9_]*>>' "$1" | sort -u | tr -d '<>')
	do
		id=$(sed -n "s/^script echo: $nm=//p" "$2" | head -1)
		[ -n "$id" ] || { echo "idtokens: no id echoed for <<$nm>> (see $2)" >&2; rc=1; continue; }
		awk -v n="<<$nm>>" -v id="$id" '{ while ((i = index($0, n)) > 0) { $0 = substr($0, 1, i - 1) id substr($0, i + length(n)) } print }' "$3" > "$3.tmp" && mv "$3.tmp" "$3"
	done
	return $rc
}

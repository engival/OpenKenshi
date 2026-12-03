# Sourced by every client script (kenshi-veb4t, user 2026-12-03: "Every single utility in our repo should support --help"): after the
# script's header comment it has `. "$(dirname "${BASH_SOURCE[0]}")/<path to>/tools/help.sh"; help_flag "$@"`. With --help or -h as the
# first argument, help_flag prints the script's own leading comment block (its usage) on stdout and exits 0 before any work. A script that
# is sourced (a library) is left alone: it answers only when run directly (`bash ports.sh --help`). tools/help_check.sh runs every script.
help_flag()
{
	case "${1:-}" in -h|--help) ;; *) return 0 ;; esac
	local src="${BASH_SOURCE[1]}"
	[ "$src" = "$0" ] || return 0	# sourced by another script: that script's own help_flag answers
	awk 'NR == 1 && /^#!/ { next } /^#/ { sub(/^# ?/, ""); print; next } { exit }' "$src"
	exit 0
}
if [ "${BASH_SOURCE[0]}" = "$0" ]; then	# run directly: its own help
	case "${1:-}" in -h|--help) awk '/^#/ { sub(/^# ?/, ""); print; next } { exit }' "$0"; exit 0 ;; esac
fi

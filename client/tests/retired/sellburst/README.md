# Retired: sellburst menu3 / windows (kenshi-k16.2.588)

Both scripts open a box while trading, expecting three item windows at once: the character, the box and the trader's stock.
The original never shows that. Every window open goes through a hide-all first, including a trade with a living character,
so a box open closes the trade and a trade closes the box (kenshi-rwh.168, kenshi-inspect findings/rwh168_container_windows_live.md).
The client does the same since kenshi-k16.2.304.2, so these two could never pass. Kept for their badge and menu steps, if a
reachable layout for them comes back.

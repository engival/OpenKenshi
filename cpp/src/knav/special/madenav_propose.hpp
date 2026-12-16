#pragma once
// The made-navmesh layout proposer (kenshi-k16.7.662): the user's Storm House rules (storm_house_3384/entry.cpp) applied to any building with an
// interior mask, from the building's own data. Headless; nothing in the bake reads it. Spec: docs/reference/GROUND_NAVGEN.md "Made navmesh proposer".
#include "special.hpp"

#include "kdata/gamedata.hpp"
#include "kworld/collision.hpp"

#include <string>
#include <vector>

namespace knav
{

struct Proposal
{
	std::string building;	// record id
	MadeNav nav;	// polygons in the building frame, the interior volume; the base: the collision shapes under the floor
	std::vector<std::string> polyNote;	// per polygon: "" or why it is UNSURE
	std::vector<std::string> unsure;	// building level UNSURE reasons
	// the shapes the polygons came from, per polygon (index in the gathered list), -1: none
	std::vector<int> polyShape;
	// the base solids (nav.base), per solid: "" or why it is UNSURE
	std::vector<std::string> baseNote;
};

// Proposes the made navmesh of the building record `placed` names (any placement: it is laid at the identity pose, its scale kept).
// `gameData`, when given, lets the door notes name the building's `doors` records.
Proposal proposeMadeNav(kworld::CollisionLibrary& library, const kworld::PlacedInstance& placed, const kdata::GameData* gameData = nullptr);

// The proposal as TSV lines (format in the doc): header, volume, one `poly` row per polygon, `link` rows, `unsure` rows.
std::string formatProposal(const Proposal& proposal, const std::string& name);

} // namespace knav

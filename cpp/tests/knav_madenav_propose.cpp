// knav_madenav_propose: the made-navmesh proposer (kenshi-k16.7.662) reproduces the Storm House's hand layout (storm_house_3384/entry.cpp) from the
// building's data alone: every polygon of the entry has a proposed polygon of the same kind, side, floor and hotspot tag whose corners are within
// 0.5 u of its own (corners in line with their neighbours are not corners), no proposed polygon is left over, and the interior volume matches.
#include "special/madenav_propose.hpp"
#include "kdata/gamedata.hpp"
#include "kworld/coords.hpp"
#include "kworld/gamedata.hpp"
#include "test_util.hpp"

#include <cmath>
#include <iostream>

namespace
{

using V3 = std::array<double, 3>;

std::vector<V3> trimmed(const std::vector<V3>& in)
{
	std::vector<V3> out;
	for (std::size_t i = 0; i < in.size(); ++i)
	{
		const V3& a = in[(i + in.size() - 1) % in.size()];
		const V3& b = in[i];
		const V3& c = in[(i + 1) % in.size()];
		const double cross = (b[0] - a[0]) * (c[2] - a[2]) - (b[2] - a[2]) * (c[0] - a[0]);
		if (std::fabs(cross) > 0.05 * std::hypot(c[0] - a[0], c[2] - a[2]))
			out.push_back(b);
	}
	return out;
}

double worst(const std::vector<V3>& a, const std::vector<V3>& b)	// the largest corner distance over the best rotation; huge when the counts differ
{
	if (a.size() != b.size())
		return 1e9;
	double best = 1e9;
	for (std::size_t r = 0; r < a.size(); ++r)
	{
		double w = 0;
		for (std::size_t i = 0; i < a.size(); ++i)
		{
			const V3& p = a[i];
			const V3& q = b[(i + r) % b.size()];
			w = std::max(w, std::hypot(p[0] - q[0], p[1] - q[1], p[2] - q[2]));
		}
		best = std::min(best, w);
	}
	return best;
}

}

int main()
{
	try
	{
		const std::string dataDir = KENSHI_DATA;
		const kdata::GameData gd = kworld::loadMergedGameData(dataDir);
		kworld::CollisionLibrary library(dataDir, gd);
		kworld::PlacedInstance placed;
		placed.instanceID = "propose-storm";
		placed.buildingID = "3384-TwoStorey.mod";
		placed.scale = 1.0f;
		placed.hasScale = true;
		const knav::Proposal p = knav::proposeMadeNav(library, placed);
		const knav::MadeNav* want = knav::specialMadeNav(placed.buildingID);
		test::require(want != nullptr, "the Storm House has its hand-made navmesh");
		std::cout << knav::formatProposal(p, "storm house");
		test::require(p.nav.polys.size() == want->polys.size(), "the proposer makes " + std::to_string(want->polys.size()) + " polygons, not " + std::to_string(p.nav.polys.size()));
		std::vector<bool> used(p.nav.polys.size(), false);
		for (std::size_t w = 0; w < want->polys.size(); ++w)
		{
			const knav::MadeNavPoly& e = want->polys[w];
			double best = 1e9;
			std::size_t at = 0;
			for (std::size_t i = 0; i < p.nav.polys.size(); ++i)
			{
				const knav::MadeNavPoly& g = p.nav.polys[i];
				if (used[i] || g.kind != e.kind || g.interior != e.interior || g.floor != e.floor || g.stairTop != e.stairTop)
					continue;
				const double d = worst(trimmed(e.corners), trimmed(g.corners));
				if (d < best)
				{
					best = d;
					at = i;
				}
			}
			test::require(best <= 0.5, "polygon " + std::to_string(w) + " of the hand layout is proposed within 0.5 u (nearest: " + std::to_string(best) + ")");
			used[at] = true;
		}
		for (std::size_t i = 0; i < 4; ++i)
		{
			test::require(std::hypot(p.nav.bottom[i][0] - want->bottom[i][0], p.nav.bottom[i][1] - want->bottom[i][1], p.nav.bottom[i][2] - want->bottom[i][2]) <= 0.5, "volume floor corner " + std::to_string(i));
			test::require(std::hypot(p.nav.top[i][0] - want->top[i][0], p.nav.top[i][1] - want->top[i][1], p.nav.top[i][2] - want->top[i][2]) <= 0.5, "volume top corner " + std::to_string(i));
		}
		test::require(knav::madeNavLinks(p.nav).size() >= knav::madeNavLinks(*want).size(), "the proposed polygons meet edge for edge as the hand layout's do");
		std::cout << "knav_madenav_propose ok\n";
		return 0;
	} catch (const std::exception& e) {
		std::cerr << "knav_madenav_propose: " << e.what() << "\n";
		return 1;
	}
}

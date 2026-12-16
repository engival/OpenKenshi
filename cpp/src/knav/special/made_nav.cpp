// The made navmesh action (special.hpp MadeNav, kenshi-ffmi.140): a building's walkable surface, interior volume and base (kenshi-ffmi.141) given
// as data.
#include "special.hpp"

#include <cmath>

namespace knav
{

namespace
{

using V3 = std::array<double, 3>;

bool same(const V3& a, const V3& b) { return std::fabs(a[0] - b[0]) < 1e-6 && std::fabs(a[1] - b[1]) < 1e-6 && std::fabs(a[2] - b[2]) < 1e-6; }

}

const MadeNav* specialMadeNav(const std::string& buildingID)
{
	const SpecialBuilding* special = findSpecial(buildingID);
	return special != nullptr ? special->nav : nullptr;
}

std::vector<solid::Solid> madeNavInteriorSolids(const MadeNav& nav)
{
	// six faces: the floor, the top, and the four walls (floor edge i -> i + 1 and the top corners over it)
	std::vector<solid::Solid> out = { solid::between({ nav.bottom.begin(), nav.bottom.end() }, { nav.top.begin(), nav.top.end() }) };
	for (const MadeVolume& v : nav.volumes)
		out.push_back(solid::between({ v.bottom.begin(), v.bottom.end() }, { v.top.begin(), v.top.end() }));
	return out;
}

std::vector<solid::Solid> madeNavBaseSolids(const MadeNav& nav)
{
	std::vector<solid::Solid> out;
	for (const MadeSolid& m : nav.base)
	{
		out.push_back(solid::between(m.a, m.b));
		if (m.floor > -1e299)
			solid::floorAt(out.back(), m.floor);
	}
	return out;
}

std::vector<solid::Poly> madeSolidFaces(const MadeSolid& s)
{
	// the two rings and the sides, then each cut at the floor (the part above it)
	std::vector<solid::Poly> faces = { s.a, s.b };
	for (std::size_t i = 0; i < s.a.size(); ++i)
	{
		const std::size_t j = (i + 1) % s.a.size();
		faces.push_back({ s.a[i], s.a[j], s.b[j], s.b[i] });
	}
	if (s.floor < -1e299)
		return faces;
	solid::Solid below;
	below.planes = { { { 0, 1, 0 }, s.floor } };
	below.min = { -1e300, -1e300, -1e300 };
	below.max = { 1e300, s.floor, 1e300 };
	std::vector<solid::Poly> kept;
	for (const solid::Poly& f : faces)
		for (solid::Poly& piece : solid::clip({ below }, f))
			kept.push_back(std::move(piece));
	return kept;
}

bool madeNavInterior(const MadeNav& nav, const std::array<double, 3>& local)
{
	return solid::inside(madeNavInteriorSolids(nav), local);
}

std::vector<MadeNavLink> madeNavLinks(const MadeNav& nav)
{
	std::vector<MadeNavLink> links;
	for (std::size_t a = 0; a < nav.polys.size(); ++a)
		for (std::size_t b = a + 1; b < nav.polys.size(); ++b)
		{
			const auto& pa = nav.polys[a].corners;
			const auto& pb = nav.polys[b].corners;
			for (std::size_t i = 0; i < pa.size(); ++i)
				for (std::size_t j = 0; j < pb.size(); ++j)
					if (same(pa[i], pb[(j + 1) % pb.size()]) && same(pa[(i + 1) % pa.size()], pb[j]))
						links.push_back({ a, i, b, j });
		}
	return links;
}

} // namespace knav

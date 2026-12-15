// The zone bake's floor label (docs/formats/NAVMESH_CACHE.md "Floor label"): entry labelFloors (zone_floors.hpp), called by bakeZone after the doors.
#include "zone_floors.hpp"

#include "mesh_edit.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <memory>

namespace knav
{
namespace
{

constexpr double kStairFlip = 0.7; // of the stairs part's box height (exe 140801630)
constexpr double kRayUp = 10; // u: the ray starts this far over the point (exe: character + 10)
constexpr double kCutTol = 0.05; // u: a corner this near a 70 % line lies on it (no sliver)
constexpr double kInsideTol = 0.01; // u: a centre this far past a mask plane is still inside

using P3 = std::array<double, 3>;
using Tri = std::array<P3, 3>;
using Volume = std::vector<std::array<double, 4>>; // inside: n . p <= d

struct Part
{
	std::size_t building = 0; // index in AreaGeometry::buildings
	int floor = 0;
	bool stairs = false;
	P3 mn{ 1e30, 1e30, 1e30 }, mx{ -1e30, -1e30, -1e30 };
	std::vector<Tri> tris;
	// the building's interior volume: one convex plane set per interior-mask shape, boxes and convex meshes alike (the Snailhouse's dome is a mesh;
	// WorldShape::carveTerrain holds the boxes only); null: no mask, every face on the part is indoors
	std::shared_ptr<const std::vector<Volume>> inside;
	double flip() const { return mn[1] + kStairFlip * (mx[1] - mn[1]); }
};

// the mask shapes' own triangle planes, each turned to face away from the shape's centre (a closed convex shape)
std::shared_ptr<const std::vector<Volume>> maskVolume(const kworld::AreaBuilding& b)
{
	if (!b.mask || b.mask->empty())
		return nullptr;
	auto volume = std::make_shared<std::vector<Volume>>();
	for (const kworld::WorldShape& m : *b.mask)
	{
		const std::size_t n = m.vertices.size() / 3;
		if (n < 4 || m.indices.size() < 12)
			continue;
		P3 mid{};
		for (std::size_t i = 0; i < n; ++i)
			for (int a = 0; a < 3; ++a)
				mid[a] += m.vertices[i * 3 + a] / static_cast<double>(n);
		Volume planes;
		for (std::size_t t = 0; t + 2 < m.indices.size(); t += 3)
		{
			const float* p0 = &m.vertices[m.indices[t] * 3];
			const float* p1 = &m.vertices[m.indices[t + 1] * 3];
			const float* p2 = &m.vertices[m.indices[t + 2] * 3];
			const P3 u{ p1[0] - p0[0], p1[1] - p0[1], p1[2] - p0[2] }, w{ p2[0] - p0[0], p2[1] - p0[1], p2[2] - p0[2] };
			P3 nrm{ u[1] * w[2] - u[2] * w[1], u[2] * w[0] - u[0] * w[2], u[0] * w[1] - u[1] * w[0] };
			const double len = std::sqrt(nrm[0] * nrm[0] + nrm[1] * nrm[1] + nrm[2] * nrm[2]);
			if (len < 1e-9)
				continue;
			for (double& x : nrm)
				x /= len;
			double d = nrm[0] * p0[0] + nrm[1] * p0[1] + nrm[2] * p0[2];
			if (nrm[0] * mid[0] + nrm[1] * mid[1] + nrm[2] * mid[2] > d)
			{
				for (double& x : nrm)
					x = -x;
				d = -d;
			}
			planes.push_back({ nrm[0], nrm[1], nrm[2], d });
		}
		if (!planes.empty())
			volume->push_back(std::move(planes));
	}
	if (volume->empty())
		return nullptr;
	return volume;
}

std::vector<Part> gatherParts(const kworld::AreaGeometry& area, std::size_t& culled)
{
	std::vector<Part> parts;
	for (std::size_t bi = 0; bi < area.buildings.size(); ++bi)
	{
		const kworld::AreaBuilding& b = area.buildings[bi];
		if (!b.shapes)
			continue;
		const std::shared_ptr<const std::vector<Volume>> volume = maskVolume(b);
		std::map<int, std::size_t> byPart;
		for (const kworld::WorldShape& s : *b.shapes)
		{
			if (s.floor < 0 || s.partIndex < 0 || s.use == kworld::NavUse::Door) // furniture carries floor -1
				continue;
			auto found = byPart.find(s.partIndex);
			if (found == byPart.end())
			{
				found = byPart.emplace(s.partIndex, parts.size()).first;
				parts.push_back({});
				parts.back().building = bi;
				parts.back().floor = s.floor;
				parts.back().stairs = s.stairPart;
				parts.back().inside = volume;
			}
			Part& p = parts[found->second];
			for (std::size_t t = 0; t + 2 < s.indices.size(); t += 3)
			{
				Tri tri;
				for (int k = 0; k < 3; ++k)
				{
					const float* w = &s.vertices[s.indices[t + k] * 3];
					tri[k] = { w[0], w[1], w[2] };
					for (int a = 0; a < 3; ++a)
					{
						p.mn[a] = std::min(p.mn[a], tri[k][a]);
						p.mx[a] = std::max(p.mx[a], tri[k][a]);
					}
				}
				p.tris.push_back(tri);
			}
		}
	}
	// The interior cull (MADE_WALL.md "Interiors: nothing from outside exists inside a building"; user 2026-12-08: "Any outside building that tries to
	// exist inside 'interrior space', should get chopped up and culled. No navmesh, no art."), the bake's one test (kworld::interiorMaskVolumes, as
	// ground.cpp cuttersOfArea): another building's part triangles inside a building's interior space are cut away, so no face there takes its floor
	// (the Hub's wall 20,33/66 in the Watchtower's first flight, kenshi-k16.7.651). Every facing, not only the tops: the ray hits an underside too, and
	// nothing here needs a closed solid. A part keeps its box (its 70 % line is the exe's, from the whole part); a part cut away whole is dropped.
	struct Space
	{
		std::size_t building = 0;
		P3 mn{ 1e30, 1e30, 1e30 }, mx{ -1e30, -1e30, -1e30 };
		kworld::InteriorMaskVolumes volumes;
	};
	std::vector<Space> spaces;
	for (std::size_t bi = 0; bi < area.buildings.size(); ++bi)
	{
		const kworld::AreaBuilding& b = area.buildings[bi];
		if (!b.mask || b.mask->empty() || b.nav.wallGate)
			continue;
		Space sp;
		sp.building = bi;
		for (const kworld::WorldShape& s : *b.mask)
			for (int a = 0; a < 3; ++a)
			{
				sp.mn[a] = std::min(sp.mn[a], (double)s.min[a]);
				sp.mx[a] = std::max(sp.mx[a], (double)s.max[a]);
			}
		sp.volumes = kworld::interiorMaskVolumes(*b.mask, b.maskMesh.get());
		spaces.push_back(std::move(sp));
	}
	for (Part& p : parts)
		for (const Space& sp : spaces)
		{
			if (sp.building == p.building || p.mx[0] < sp.mn[0] || p.mn[0] > sp.mx[0] || p.mx[1] < sp.mn[1] || p.mn[1] > sp.mx[1] || p.mx[2] < sp.mn[2] || p.mn[2] > sp.mx[2])
				continue;
			std::vector<Tri> kept;
			std::vector<P3> outside;
			for (const Tri& t : p.tris)
			{
				outside.clear();
				if (!kworld::cutTriangleOutsideInteriorMask(sp.volumes, t, outside))
				{
					kept.push_back(t);
					continue;
				}
				++culled;
				for (std::size_t k = 0; k + 2 < outside.size(); k += 3)
					kept.push_back({ outside[k], outside[k + 1], outside[k + 2] });
			}
			p.tris.swap(kept);
		}
	std::erase_if(parts, [](const Part& p) { return p.tris.empty(); });
	return parts;
}

// the down-ray: the part with the highest surface at or under y + kRayUp at x, z; -1 when none
int ray(const std::vector<const Part*>& parts, const P3& c)
{
	int best = -1;
	double hitY = -1e30;
	const double top = c[1] + kRayUp;
	for (std::size_t i = 0; i < parts.size(); ++i)
	{
		const Part& p = *parts[i];
		if (c[0] < p.mn[0] || c[0] > p.mx[0] || c[2] < p.mn[2] || c[2] > p.mx[2] || p.mn[1] > top)
			continue;
		for (const Tri& t : p.tris)
		{
			const double d = (t[1][0] - t[0][0]) * (t[2][2] - t[0][2]) - (t[2][0] - t[0][0]) * (t[1][2] - t[0][2]);
			if (std::fabs(d) < 1e-9)
				continue;
			const double u = ((c[0] - t[0][0]) * (t[2][2] - t[0][2]) - (t[2][0] - t[0][0]) * (c[2] - t[0][2])) / d;
			const double v = ((t[1][0] - t[0][0]) * (c[2] - t[0][2]) - (c[0] - t[0][0]) * (t[1][2] - t[0][2])) / d;
			if (u < -1e-6 || v < -1e-6 || u + v > 1 + 1e-6)
				continue;
			const double h = t[0][1] + u * (t[1][1] - t[0][1]) + v * (t[2][1] - t[0][1]);
			if (h <= top && h > hitY)
			{
				hitY = h;
				best = static_cast<int>(i);
			}
		}
	}
	return best;
}

bool indoors(const Part& p, const P3& c)
{
	if (p.inside == nullptr)
		return true;
	for (const Volume& volume : *p.inside)
	{
		bool in = true;
		for (const auto& n : volume)
			in = in && n[0] * c[0] + n[1] * c[1] + n[2] * c[2] <= n[3] + kInsideTol;
		if (in)
			return true;
	}
	return false;
}

int splitAtLevel(mesh_edit::Session& s, const mesh_edit::Piece& p, double level, mesh_edit::Piece& above, mesh_edit::Piece& below)
{
	const std::size_t n = p.verts.size();
	std::vector<int> c(n);
	bool up = false, down = false;
	for (std::size_t i = 0; i < n; ++i)
	{
		const double dy = s.vertex(p.verts[i])[1] - level;
		c[i] = dy > kCutTol ? 1 : dy < -kCutTol ? -1 : 0;
		up = up || c[i] > 0;
		down = down || c[i] < 0;
	}
	if (!up || !down)
		return 0;
	std::vector<int> signs;
	for (std::size_t i = 0; i < n; ++i)
	{
		if (c[i] != 0)
			signs.push_back(c[i]);
		if (c[i] == 0 && c[(i + 1) % n] == 0)
			return -1;
	}
	int changes = 0;
	for (std::size_t i = 0; i < signs.size(); ++i)
		changes += signs[i] != signs[(i + 1) % signs.size()];
	if (changes > 2)
		return -1;
	above = {};
	below = {};
	for (std::size_t i = 0; i < n; ++i)
	{
		const std::size_t j = (i + 1) % n;
		const mesh_edit::Src& src = p.src[i];
		std::uint32_t x = 0;
		double tx = 0;
		if (c[i] * c[j] < 0)
		{
			if (src.edge < 0)
				return -1; // a cut line of another level crossed: not expected (its corners lie on that level)
			const native::Edge& edge = s.mesh().edges[static_cast<std::size_t>(src.edge)];
			const double ya = s.vertex(edge.a)[1], yb = s.vertex(edge.b)[1];
			tx = std::clamp((level - ya) / (yb - ya), src.t0, src.t1);
			x = s.vertexOnEdge(static_cast<std::uint32_t>(src.edge), tx);
		}
		for (int side = 0; side < 2; ++side)
		{
			const int sg = side == 0 ? 1 : -1;
			const int ci = c[i] * sg, cj = c[j] * sg;
			mesh_edit::Piece& pc = side == 0 ? above : below;
			if (ci >= 0)
			{
				pc.verts.push_back(p.verts[i]);
				if (ci > 0 && cj < 0)
				{
					pc.src.push_back({ src.edge, src.t0, tx });
					pc.verts.push_back(x);
					pc.src.push_back({ -1, 0, 0 });
				} else {
					pc.src.push_back(ci > 0 || cj >= 0 ? src : mesh_edit::Src{ -1, 0, 0 });
				}
			} else if (cj > 0) {
				pc.verts.push_back(x);
				pc.src.push_back({ src.edge, tx, src.t1 });
			}
		}
	}
	for (const mesh_edit::Piece& pc : { above, below })
	{
		double ar = 0;
		for (std::size_t i = 0; pc.verts.size() >= 3 && i < pc.verts.size(); ++i)
		{
			const P3 &a = s.vertex(pc.verts[i]), &b = s.vertex(pc.verts[(i + 1) % pc.verts.size()]);
			ar += (a[2] + b[2]) * (a[0] - b[0]);
		}
		if (pc.verts.size() < 3 || std::fabs(ar) <= 1e-3)
			return -1;
	}
	return 1;
}

// Cuts the mesh's candidate faces (an interior's every face, the world mesh's tops; never a door face: one door is one face) at every stairs part's
// 70 % line whose part box meets the face's in xz, in one mesh_edit session: the links are carried by name, nothing pairs by position.
void cutAtLevels(native::Mesh& m, const std::vector<const Part*>& parts, FloorLabelStats& stats)
{
	mesh_edit::Session s(m);
	for (std::size_t f = 0; f < m.faces.size(); ++f)
	{
		const native::Face& face = m.faces[f];
		if ((!m.interior() && !face.top) || face.data == 4 || face.data == 5 || face.door != 0 || face.numEdges < 3)
			continue;
		P3 lo{ 1e30, 1e30, 1e30 }, hi{ -1e30, -1e30, -1e30 };
		mesh_edit::Piece whole;
		for (std::uint32_t k = 0; k < face.numEdges; ++k)
		{
			const std::uint32_t v = m.edges[face.startEdge + k].a;
			whole.verts.push_back(v);
			whole.src.push_back({ static_cast<std::int32_t>(face.startEdge + k), 0.0, 1.0 });
			for (int a = 0; a < 3; ++a)
			{
				lo[a] = std::min(lo[a], m.vertices[v][a]);
				hi[a] = std::max(hi[a], m.vertices[v][a]);
			}
		}
		std::vector<mesh_edit::Piece> pieces{ whole };
		bool cut = false, refused = false;
		for (const Part* each : parts)
		{
			const Part& part = *each;
			const double level = part.flip();
			if (!part.stairs || hi[0] < part.mn[0] || lo[0] > part.mx[0] || hi[2] < part.mn[2] || lo[2] > part.mx[2] || lo[1] >= level - kCutTol || hi[1] <= level + kCutTol)
				continue;
			std::vector<mesh_edit::Piece> next;
			for (const mesh_edit::Piece& p : pieces)
			{
				mesh_edit::Piece above, below;
				const int r = splitAtLevel(s, p, level, above, below);
				if (r == 1)
				{
					next.push_back(std::move(above));
					next.push_back(std::move(below));
					cut = true;
				} else {
					refused = refused || r < 0;
					next.push_back(p);
				}
			}
			pieces = std::move(next);
		}
		stats.facesUncut += refused;
		if (cut)
			s.replaceFace(f, std::move(pieces));
	}
	if (!s.anyReplaced())
		return;
	stats.facesCut += s.replacedCount();
	const mesh_edit::Stats made = s.commit();
	stats.facesTouched += made.facesTouched;
	stats.pairsLost += made.pairsLost;
	stats.partsUnpaired += made.partsUnpaired + made.cutLinesUnpaired;
	stats.linkedSplit += made.linkedSplit;
	stats.asymmetry += made.asymmetry;
	stats.componentsLost += made.componentsAfter > made.componentsBefore ? made.componentsAfter - made.componentsBefore : 0;
}

void label(native::Mesh& m, const std::vector<const Part*>& parts, FloorLabelStats& stats)
{
	for (native::Face& face : m.faces)
	{
		face.floor = -1;
		face.stairTop = false;
		if (face.numEdges < 3)
			continue;
		P3 c{};
		for (std::uint32_t k = 0; k < face.numEdges; ++k)
			for (int a = 0; a < 3; ++a)
				c[a] += m.vertices[m.edges[face.startEdge + k].a][a] / face.numEdges;
		const int hit = ray(parts, c);
		if (hit >= 0 && !indoors(*parts[static_cast<std::size_t>(hit)], c))
			++stats.outdoorsOnPart;
		else if (hit >= 0)
		{
			const Part& p = *parts[static_cast<std::size_t>(hit)];
			face.stairTop = p.stairs && c[1] >= p.flip();
			face.floor = static_cast<std::int8_t>(p.floor + (face.stairTop ? 1 : 0));
			stats.stairTops += face.stairTop;
		}
		++stats.byFloor[face.floor + 1];
	}
}

} // namespace

FloorLabelStats labelFloors(native::Mesh& world, const std::vector<native::Mesh*>& interiors, const kworld::AreaGeometry& area)
{
	FloorLabelStats stats;
	const std::vector<Part> parts = gatherParts(area, stats.partTrisCulled);
	stats.parts = parts.size();
	std::vector<const Part*> all;
	for (const Part& p : parts)
		all.push_back(&p);
	cutAtLevels(world, all, stats);
	label(world, all, stats);
	for (native::Mesh* m : interiors)
	{
		cutAtLevels(*m, all, stats);
		label(*m, all, stats);
	}
	for (const Part& p : parts)
		stats.stairsParts += p.stairs;
	return stats;
}

} // namespace knav

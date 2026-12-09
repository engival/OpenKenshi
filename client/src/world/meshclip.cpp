#include "world/meshclip.hpp"

#include <cmath>
#include <cstring>

namespace
{
using Vertex = std::vector<float>;

float side(const std::array<float, 4>& pl, const Vertex& v) { return pl[0] * v[0] + pl[1] * v[1] + pl[2] * v[2] - pl[3]; }

// a + (b - a) * t, attribute by attribute: the packed colour word blends per byte, the normal and the tangent are renormalised
Vertex blend(const Vertex& a, const Vertex& b, float t)
{
	Vertex r(a.size());
	for (size_t k = 0; k < a.size(); k++) { r[k] = a[k] + (b[k] - a[k]) * t; }
	if (a.size() > 8)
	{
		uint8_t ca[4], cb[4], cr[4];
		memcpy(ca, &a[8], 4);
		memcpy(cb, &b[8], 4);
		for (int k = 0; k < 4; k++) { cr[k] = (uint8_t)std::lround(ca[k] + (cb[k] - ca[k]) * t); }
		memcpy(&r[8], cr, 4);
	}
	for (const size_t at : { (size_t)3, (size_t)9 })
	{
		if (a.size() < at + 3) { continue; }
		const float len = std::sqrt(r[at] * r[at] + r[at + 1] * r[at + 1] + r[at + 2] * r[at + 2]);
		if (len > 1e-9f) { for (int k = 0; k < 3; k++) { r[at + k] /= len; } }
	}
	return r;
}

using Polygon = std::vector<Vertex>;

// The part of `poly` outside the hull goes to `out` (as polygons), the rest is dropped: the polygon is cut by plane after plane, the side outside the
// plane is kept and the inside carried on to the next plane.
void outsideOf(const std::vector<std::array<float, 4>>& planes, Polygon poly, std::vector<Polygon>& out)
{
	for (const std::array<float, 4>& pl : planes)
	{
		if (poly.size() < 3) { return; }
		Polygon keep, rest;
		const size_t n = poly.size();
		std::vector<float> s(n);
		bool anyOut = false, anyIn = false;
		for (size_t i = 0; i < n; i++) { s[i] = side(pl, poly[i]); anyOut = anyOut || s[i] > 0; anyIn = anyIn || s[i] < 0; }
		if (!anyIn) { out.push_back(std::move(poly)); return; }	// wholly outside this plane: outside the hull
		if (!anyOut) { continue; }	// wholly inside: the next plane decides
		for (size_t i = 0; i < n; i++)
		{
			const size_t j = (i + 1) % n;
			const bool outA = s[i] > 0, outB = s[j] > 0;
			if (outA) { keep.push_back(poly[i]); } else { rest.push_back(poly[i]); }
			if ((s[i] > 0) != (s[j] > 0) && s[i] != 0 && s[j] != 0)
			{
				const Vertex cut = blend(poly[i], poly[j], s[i] / (s[i] - s[j]));
				keep.push_back(cut);
				rest.push_back(cut);
			}
			(void)outB;
		}
		if (keep.size() >= 3) { out.push_back(std::move(keep)); }
		poly = std::move(rest);
	}
}
}

size_t clipTriangles(const MeshClip& clip, int stride, std::vector<float>& verts, std::vector<uint32_t>& tris)
{
	size_t touched = 0;
	std::vector<uint32_t> kept;
	kept.reserve(tris.size());
	const auto at = [&](uint32_t i) { return Vertex(verts.begin() + (ptrdiff_t)i * stride, verts.begin() + (ptrdiff_t)(i + 1) * stride); };
	for (size_t t = 0; t + 2 < tris.size(); t += 3)
	{
		Polygon first = { at(tris[t]), at(tris[t + 1]), at(tris[t + 2]) };
		std::vector<Polygon> pieces;
		pieces.push_back(first);
		bool cut = false;
		for (const std::vector<std::array<float, 4>>& hull : clip.hulls)
		{
			std::vector<Polygon> next;
			for (Polygon& p : pieces)
			{
				// outside any one plane for all three corners: the polygon does not reach the hull (the common case)
				bool apart = false;
				for (const std::array<float, 4>& pl : hull)
				{
					bool all = true;
					for (const Vertex& v : p) { all = all && side(pl, v) > 0; }
					if (all) { apart = true; break; }
				}
				if (apart) { next.push_back(std::move(p)); continue; }
				cut = true;
				outsideOf(hull, std::move(p), next);
			}
			pieces = std::move(next);
		}
		if (!cut) { kept.insert(kept.end(), tris.begin() + (ptrdiff_t)t, tris.begin() + (ptrdiff_t)t + 3); continue; }
		touched++;
		for (const Polygon& p : pieces)
		{
			const uint32_t base = (uint32_t)(verts.size() / (size_t)stride);
			for (const Vertex& v : p) { verts.insert(verts.end(), v.begin(), v.end()); }
			for (size_t k = 1; k + 1 < p.size(); k++) { kept.push_back(base); kept.push_back(base + (uint32_t)k); kept.push_back(base + (uint32_t)k + 1); }
		}
	}
	tris = std::move(kept);
	return touched;
}

#include <cstdlib>

bool clipDisabled()
{
#ifdef KCLIENT_DEV_TOOLS
	static const bool v = std::getenv("KCLIENT_NO_INTERIOR_CLIP") != nullptr;
	return v;
#else
	return false;
#endif
}

bool clipLog()
{
#ifdef KCLIENT_DEV_TOOLS
	static const bool v = std::getenv("KCLIENT_CLIP_LOG") != nullptr;
	return v;
#else
	return false;
#endif
}

bool clipRebuild()	// dev-only: ignore the cached pair list and rebuild it (the cache file is rewritten)
{
#ifdef KCLIENT_DEV_TOOLS
	static const bool v = std::getenv("KCLIENT_CLIP_REBUILD") != nullptr;
	return v;
#else
	return false;
#endif
}

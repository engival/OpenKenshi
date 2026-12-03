// nav_mem_census (dev tool, kenshi-k16.7.376): the resident navmesh's bytes by part over a whole baked cache tree
// (zone_X_Z_*.knav), and the original's regenerated mesh (the KNRP reference pack) for comparison. Measures only.
//   nav_mem_census TREE [REF.knrp] [THREADS]
// Prints sections: Detour bytes and counts by part, histograms (polys per tile, verts per poly, links per poly), detail
// meshes that add nothing, coordinate precision, a proposed compact layout with its estimated size, the pack's totals.
#include "knav/native.hpp"
#include <DetourNavMesh.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "../../../tools/tool_args.hpp"

namespace
{
constexpr int kBuckets = 24;

std::size_t align4(std::size_t n) { return (n + 3) & ~static_cast<std::size_t>(3); }

int log2Bucket(std::uint64_t v)
{
	int b = 0;
	while (v > 1 && b < kBuckets - 1) { v >>= 1; ++b; }
	return b;
}

struct Stats
{
	std::uint64_t files = 0, tiles = 0, fileBytes = 0, blobBytes = 0, sizeMismatch = 0, doors = 0;
	std::uint64_t polys = 0, verts = 0, links = 0, detailMeshes = 0, detailVerts = 0, detailTris = 0, bv = 0, offMesh = 0;
	std::uint64_t bHeader = 0, bVerts = 0, bPolys = 0, bLinks = 0, bDm = 0, bDv = 0, bDt = 0, bBv = 0, bOff = 0;
	std::uint64_t polyTiles[kBuckets] = {}; // tiles by log2(poly count)
	std::uint64_t vcHist[8] = {}; // polys by vertCount
	std::uint64_t usedLinks = 0, wallEdges = 0, inEdges = 0, portalEdges = 0;
	std::uint64_t linksPerPoly[16] = {}; // polys by (non-wall edges), capped
	std::uint64_t dmNothing = 0, dmFlat = 0, dmOther = 0, dmTriMismatch = 0; // detail meshes by class
	std::uint64_t dmOtherVerts = 0, dmFlatVerts = 0; // extra detail verts held by those
	std::uint64_t polysFlat = 0;
	// precision
	double maxAbsX = 0, maxAbsY = 0, maxAbsZ = 0, minY = 1e30, maxY = -1e30;
	std::uint64_t coord = 0, xzOn8 = 0, xzOn64 = 0, xzOn128 = 0, yOn8 = 0, yOn64 = 0, yOn128 = 0, yCoord = 0;
	std::uint64_t gapHist[kBuckets] = {}; // tiles by log2(min gap * 1024)
	double minGap = 1e30;
	std::uint64_t yspanOver1024 = 0, yspanOver512 = 0, localOutside = 0, tilesChecked = 0;
	double maxYSpan = 0;
	float tileSize = 0;

	void merge(const Stats& o)
	{
		files += o.files; tiles += o.tiles; fileBytes += o.fileBytes; blobBytes += o.blobBytes; sizeMismatch += o.sizeMismatch; doors += o.doors;
		polys += o.polys; verts += o.verts; links += o.links; detailMeshes += o.detailMeshes; detailVerts += o.detailVerts; detailTris += o.detailTris; bv += o.bv; offMesh += o.offMesh;
		bHeader += o.bHeader; bVerts += o.bVerts; bPolys += o.bPolys; bLinks += o.bLinks; bDm += o.bDm; bDv += o.bDv; bDt += o.bDt; bBv += o.bBv; bOff += o.bOff;
		for (int i = 0; i < kBuckets; ++i) { polyTiles[i] += o.polyTiles[i]; gapHist[i] += o.gapHist[i]; }
		for (int i = 0; i < 8; ++i) vcHist[i] += o.vcHist[i];
		for (int i = 0; i < 16; ++i) linksPerPoly[i] += o.linksPerPoly[i];
		usedLinks += o.usedLinks; wallEdges += o.wallEdges; inEdges += o.inEdges; portalEdges += o.portalEdges;
		dmNothing += o.dmNothing; dmFlat += o.dmFlat; dmOther += o.dmOther; dmTriMismatch += o.dmTriMismatch; dmOtherVerts += o.dmOtherVerts; dmFlatVerts += o.dmFlatVerts; polysFlat += o.polysFlat;
		maxAbsX = std::max(maxAbsX, o.maxAbsX); maxAbsY = std::max(maxAbsY, o.maxAbsY); maxAbsZ = std::max(maxAbsZ, o.maxAbsZ);
		minY = std::min(minY, o.minY); maxY = std::max(maxY, o.maxY);
		coord += o.coord; xzOn8 += o.xzOn8; xzOn64 += o.xzOn64; xzOn128 += o.xzOn128; yOn8 += o.yOn8; yOn64 += o.yOn64; yOn128 += o.yOn128; yCoord += o.yCoord;
		minGap = std::min(minGap, o.minGap); yspanOver1024 += o.yspanOver1024; yspanOver512 += o.yspanOver512; localOutside += o.localOutside; tilesChecked += o.tilesChecked;
		maxYSpan = std::max(maxYSpan, o.maxYSpan);
		if (o.tileSize > 0) tileSize = o.tileSize;
	}
};

template <class T> T rd(const unsigned char* p) { T v; std::memcpy(&v, p, sizeof v); return v; }

bool onGrid(float v, double k) { const double s = static_cast<double>(v) * k; return std::fabs(s - std::round(s)) < 1e-6 * std::max(1.0, std::fabs(s)); }

double minGapOf(std::vector<float>& a)
{
	std::sort(a.begin(), a.end());
	double g = 1e30;
	for (std::size_t i = 1; i < a.size(); ++i)
		if (a[i] > a[i - 1]) g = std::min(g, static_cast<double>(a[i]) - a[i - 1]);
	return g;
}

void tileStats(Stats& s, const unsigned char* d, std::size_t size)
{
	const dtMeshHeader h = rd<dtMeshHeader>(d);
	++s.tiles; s.blobBytes += size;
	const std::size_t hs = align4(sizeof(dtMeshHeader)), vs = align4(12 * static_cast<std::size_t>(h.vertCount)), ps = align4(sizeof(dtPoly) * h.polyCount),
		ls = align4(sizeof(dtLink) * static_cast<std::size_t>(h.maxLinkCount)), dms = align4(sizeof(dtPolyDetail) * h.detailMeshCount),
		dvs = align4(12 * static_cast<std::size_t>(h.detailVertCount)), dts = align4(4 * static_cast<std::size_t>(h.detailTriCount)),
		bs = align4(sizeof(dtBVNode) * h.bvNodeCount), os = align4(sizeof(dtOffMeshConnection) * h.offMeshConCount);
	if (hs + vs + ps + ls + dms + dvs + dts + bs + os != size) ++s.sizeMismatch;
	s.bHeader += hs; s.bVerts += vs; s.bPolys += ps; s.bLinks += ls; s.bDm += dms; s.bDv += dvs; s.bDt += dts; s.bBv += bs; s.bOff += os;
	s.polys += h.polyCount; s.verts += h.vertCount; s.links += h.maxLinkCount; s.detailMeshes += h.detailMeshCount; s.detailVerts += h.detailVertCount;
	s.detailTris += h.detailTriCount; s.bv += h.bvNodeCount; s.offMesh += h.offMeshConCount;
	++s.polyTiles[log2Bucket(static_cast<std::uint64_t>(std::max(h.polyCount, 1)))];

	const unsigned char* p = d + hs;
	const float* verts = reinterpret_cast<const float*>(p); p += vs;
	const dtPoly* polys = reinterpret_cast<const dtPoly*>(p); p += ps + ls;
	const dtPolyDetail* dm = reinterpret_cast<const dtPolyDetail*>(p); p += dms;
	const float* dv = reinterpret_cast<const float*>(p); p += dvs;
	const unsigned char* dt = p;

	for (int i = 0; i < h.polyCount; ++i)
	{
		const dtPoly& q = polys[i];
		++s.vcHist[std::min<int>(q.vertCount, 7)];
		int nonWall = 0;
		for (int e = 0; e < q.vertCount; ++e)
		{
			if (q.neis[e] == 0) ++s.wallEdges;
			else if (q.neis[e] & 0x8000) { ++s.portalEdges; ++nonWall; } // a link to a neighbouring tile: at least one
			else { ++s.inEdges; ++nonWall; }
		}
		s.linksPerPoly[std::min(nonWall, 15)] += 1;
		s.usedLinks += nonWall; // lower bound: portal edges can hold several links
		if (i >= h.detailMeshCount) continue;
		const dtPolyDetail& m = dm[i];
		const int nv = q.vertCount;
		if (m.triCount != nv - 2) { ++s.dmTriMismatch; ++s.dmOther; s.dmOtherVerts += m.vertCount; continue; }
		if (m.vertCount == 0) { ++s.dmNothing; continue; }
		// extra detail verts: do they lie on the polygon's plane (Newell normal through the corners' centroid)?
		double nx = 0, ny = 0, nz = 0, cx = 0, cy = 0, cz = 0;
		for (int a = 0; a < nv; ++a)
		{
			const float* u = verts + 3 * q.verts[a]; const float* w = verts + 3 * q.verts[(a + 1) % nv];
			nx += (u[1] - w[1]) * (u[2] + w[2]); ny += (u[2] - w[2]) * (u[0] + w[0]); nz += (u[0] - w[0]) * (u[1] + w[1]);
			cx += u[0]; cy += u[1]; cz += u[2];
		}
		cx /= nv; cy /= nv; cz /= nv;
		const double len = std::sqrt(nx * nx + ny * ny + nz * nz);
		bool flat = len > 1e-9;
		for (int a = 0; flat && a < nv; ++a) // the corners themselves must be planar too
		{
			const float* u = verts + 3 * q.verts[a];
			flat = std::fabs(((u[0] - cx) * nx + (u[1] - cy) * ny + (u[2] - cz) * nz) / len) < 0.02;
		}
		for (int a = 0; flat && a < m.vertCount; ++a)
		{
			const float* u = dv + 3 * (m.vertBase + a);
			flat = std::fabs(((u[0] - cx) * nx + (u[1] - cy) * ny + (u[2] - cz) * nz) / len) < 0.02;
		}
		if (flat) { ++s.dmFlat; s.dmFlatVerts += m.vertCount; } else { ++s.dmOther; s.dmOtherVerts += m.vertCount; }
		(void)dt;
	}

	// precision
	std::vector<float> xs, zs;
	for (int i = 0; i < h.vertCount; ++i)
	{
		const float* u = verts + 3 * i;
		xs.push_back(u[0]); zs.push_back(u[2]);
		s.maxAbsX = std::max<double>(s.maxAbsX, std::fabs(u[0])); s.maxAbsY = std::max<double>(s.maxAbsY, std::fabs(u[1])); s.maxAbsZ = std::max<double>(s.maxAbsZ, std::fabs(u[2]));
		s.minY = std::min<double>(s.minY, u[1]); s.maxY = std::max<double>(s.maxY, u[1]);
		for (int c : { 0, 2 })
		{
			++s.coord;
			s.xzOn8 += onGrid(u[c], 8); s.xzOn64 += onGrid(u[c], 64); s.xzOn128 += onGrid(u[c], 128);
		}
		++s.yCoord; s.yOn8 += onGrid(u[1], 8); s.yOn64 += onGrid(u[1], 64); s.yOn128 += onGrid(u[1], 128);
		if (u[0] < h.bmin[0] - 1e-3 || u[0] > h.bmax[0] + 1e-3 || u[2] < h.bmin[2] - 1e-3 || u[2] > h.bmax[2] + 1e-3) ++s.localOutside;
	}
	if (h.vertCount > 1)
	{
		const double g = std::min(minGapOf(xs), minGapOf(zs));
		if (g < 1e29) { s.minGap = std::min(s.minGap, g); ++s.gapHist[log2Bucket(static_cast<std::uint64_t>(g * 1024) + 1)]; }
	}
	++s.tilesChecked;
	const double span = h.bmax[1] - h.bmin[1];
	float ymin = 1e30f, ymax = -1e30f;
	for (int i = 0; i < h.vertCount; ++i) { ymin = std::min(ymin, verts[3 * i + 1]); ymax = std::max(ymax, verts[3 * i + 1]); }
	for (int i = 0; i < h.detailVertCount; ++i) { ymin = std::min(ymin, dv[3 * i + 1]); ymax = std::max(ymax, dv[3 * i + 1]); }
	(void)span;
	const double vspan = ymax - ymin;
	s.maxYSpan = std::max(s.maxYSpan, vspan);
	s.yspanOver1024 += vspan > 1024; s.yspanOver512 += vspan > 512;
}

void fileStats(Stats& s, const std::string& path)
{
	std::ifstream in(path, std::ios::binary);
	std::vector<unsigned char> b{ std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>() };
	if (b.size() < 96 || std::memcmp(b.data(), "KNAV", 4) != 0) { std::cerr << "bad file " << path << "\n"; return; }
	++s.files; s.fileBytes += b.size();
	const std::uint32_t version = rd<std::uint32_t>(&b[4]);
	s.tileSize = rd<float>(&b[12 + 24]);
	std::uint32_t n = rd<std::uint32_t>(&b[92]);
	std::size_t at = 96;
	for (std::uint32_t t = 0; t < n; ++t)
	{
		const std::uint32_t size = rd<std::uint32_t>(&b[at + 8]);
		at += 12;
		tileStats(s, &b[at], size);
		at += size;
		if (version >= 4) { const std::uint32_t dc = rd<std::uint32_t>(&b[at]); at += 4 + 10ull * dc; s.doors += dc; }
	}
}

double mb(std::uint64_t v) { return static_cast<double>(v) / 1048576.0; }
void row(const char* name, std::uint64_t count, std::uint64_t bytes, std::uint64_t total, std::uint64_t polys)
{
	std::printf("  %-34s %14llu %12.1f MB %6.1f %% %8.2f B/poly\n", name, static_cast<unsigned long long>(count), mb(bytes), 100.0 * static_cast<double>(bytes) / static_cast<double>(total), static_cast<double>(bytes) / static_cast<double>(polys));
}
} // namespace

int main(int argc, char** argv)
{
	tool_args(argc, argv, "nav_mem_census TREE [REF.knrp] [THREADS]");
	if (argc < 2) { std::cerr << "usage: nav_mem_census TREE [REF.knrp] [THREADS]\n"; return 2; }
	namespace fs = std::filesystem;
	std::vector<std::string> files;
	for (const fs::directory_entry& e : fs::directory_iterator(argv[1]))
		if (e.path().extension() == ".knav") files.push_back(e.path().string());
	std::sort(files.begin(), files.end());
	const int nthreads = argc > 3 ? std::atoi(argv[3]) : 4;
	Stats total;
	std::mutex mu;
	std::atomic<std::size_t> next{ 0 };
	std::vector<std::thread> pool;
	for (int t = 0; t < nthreads; ++t)
		pool.emplace_back([&] {
			Stats mine;
			for (std::size_t i; (i = next++) < files.size();) fileStats(mine, files[i]);
			std::lock_guard<std::mutex> lock(mu);
			total.merge(mine);
		});
	for (std::thread& t : pool) t.join();
	const Stats& s = total;
	const std::uint64_t P = s.polys;
	std::printf("tree %s: %llu files, %llu tiles, %llu polys, %llu verts, tile blob bytes %.1f MB (file bytes %.1f MB), blob size != section sum: %llu, tile size %.1f u\n",
		argv[1], (unsigned long long)s.files, (unsigned long long)s.tiles, (unsigned long long)P, (unsigned long long)s.verts, mb(s.blobBytes), mb(s.fileBytes), (unsigned long long)s.sizeMismatch, s.tileSize);
	std::printf("sizeof: dtMeshHeader %zu dtPoly %zu dtLink %zu dtPolyDetail %zu dtBVNode %zu dtMeshTile %zu dtPolyRef %zu\n", sizeof(dtMeshHeader), sizeof(dtPoly), sizeof(dtLink), sizeof(dtPolyDetail), sizeof(dtBVNode), sizeof(dtMeshTile), sizeof(dtPolyRef));
	std::puts("\nBYTES BY PART (blob)");
	row("headers", s.tiles, s.bHeader, s.blobBytes, P);
	row("verts (3 x f32)", s.verts, s.bVerts, s.blobBytes, P);
	row("polys (dtPoly)", P, s.bPolys, s.blobBytes, P);
	row("links (allocated slots)", s.links, s.bLinks, s.blobBytes, P);
	row("detail meshes", s.detailMeshes, s.bDm, s.blobBytes, P);
	row("detail verts", s.detailVerts, s.bDv, s.blobBytes, P);
	row("detail tris", s.detailTris, s.bDt, s.blobBytes, P);
	row("BV nodes", s.bv, s.bBv, s.blobBytes, P);
	row("off-mesh", s.offMesh, s.bOff, s.blobBytes, P);
	std::printf("  dtMeshTile table: %llu tiles x %zu B = %.1f MB used; maxTiles 2^21 -> %.1f MB allocated\n", (unsigned long long)s.tiles, sizeof(dtMeshTile), mb(s.tiles * sizeof(dtMeshTile)), mb((1ull << 21) * sizeof(dtMeshTile)));
	std::printf("  per tile: %.1f polys, %.1f verts, %.1f link slots, %.1f detail verts, %.1f detail tris, %.1f BV nodes; doors %llu\n", double(P) / s.tiles, double(s.verts) / s.tiles, double(s.links) / s.tiles,
		double(s.detailVerts) / s.tiles, double(s.detailTris) / s.tiles, double(s.bv) / s.tiles, (unsigned long long)s.doors);
	std::puts("\nPOLYS PER TILE (tiles by floor(log2 polys))");
	for (int i = 0; i < kBuckets; ++i) if (s.polyTiles[i]) std::printf("  %7d..%-7d %llu\n", 1 << i, (2 << i) - 1, (unsigned long long)s.polyTiles[i]);
	std::puts("\nVERTS PER POLY");
	double sumVc = 0;
	for (int i = 0; i < 8; ++i) { if (s.vcHist[i]) std::printf("  %d: %llu (%.1f %%)\n", i, (unsigned long long)s.vcHist[i], 100.0 * s.vcHist[i] / P); sumVc += double(i) * s.vcHist[i]; }
	std::printf("  mean %.3f\n", sumVc / P);
	std::puts("\nLINKS PER POLY (edges with a neighbour; portal edges counted as 1, so a lower bound)");
	for (int i = 0; i < 16; ++i) if (s.linksPerPoly[i]) std::printf("  %2d: %llu (%.1f %%)\n", i, (unsigned long long)s.linksPerPoly[i], 100.0 * s.linksPerPoly[i] / P);
	std::printf("  edges: wall %llu, internal %llu, portal %llu; link slots %llu vs used >= %llu (%.1f %% of slots)\n", (unsigned long long)s.wallEdges, (unsigned long long)s.inEdges, (unsigned long long)s.portalEdges,
		(unsigned long long)s.links, (unsigned long long)s.usedLinks, 100.0 * s.usedLinks / std::max<std::uint64_t>(s.links, 1));
	std::puts("\nDETAIL MESHES (one per poly)");
	std::printf("  adds nothing (tris = verts-2, no extra verts): %llu (%.1f %%)\n", (unsigned long long)s.dmNothing, 100.0 * s.dmNothing / std::max<std::uint64_t>(s.detailMeshes, 1));
	std::printf("  tris = verts-2, extra verts all on the poly plane (<0.02 u): %llu (%.1f %%), %llu extra verts\n", (unsigned long long)s.dmFlat, 100.0 * s.dmFlat / std::max<std::uint64_t>(s.detailMeshes, 1), (unsigned long long)s.dmFlatVerts);
	std::printf("  real relief: %llu (%.1f %%), %llu extra verts (tri-count mismatch %llu)\n", (unsigned long long)s.dmOther, 100.0 * s.dmOther / std::max<std::uint64_t>(s.detailMeshes, 1), (unsigned long long)s.dmOtherVerts, (unsigned long long)s.dmTriMismatch);
	std::puts("\nPRECISION");
	std::printf("  world range: |x| <= %.1f, |z| <= %.1f, y in [%.2f, %.2f]\n", s.maxAbsX, s.maxAbsZ, s.minY, s.maxY);
	auto ulp = [](double v) { return std::nextafter(static_cast<float>(v), 1e30f) - static_cast<float>(v); };
	std::printf("  float32 ulp at max |x| %.6g, at max |z| %.6g, at max |y| %.6g\n", ulp(s.maxAbsX), ulp(s.maxAbsZ), ulp(s.maxAbsY));
	std::printf("  x,z on 1/8 u: %.2f %%, on 1/64 u: %.2f %%, on 1/128 u: %.2f %% (of %llu)\n", 100.0 * s.xzOn8 / s.coord, 100.0 * s.xzOn64 / s.coord, 100.0 * s.xzOn128 / s.coord, (unsigned long long)s.coord);
	std::printf("  y   on 1/8 u: %.2f %%, on 1/64 u: %.2f %%, on 1/128 u: %.2f %%\n", 100.0 * s.yOn8 / s.yCoord, 100.0 * s.yOn64 / s.yCoord, 100.0 * s.yOn128 / s.yCoord);
	std::printf("  smallest distinct x or z gap inside one tile: %.6g u; tiles by log2(min gap x 1024):\n", s.minGap);
	for (int i = 0; i < kBuckets; ++i) if (s.gapHist[i]) std::printf("    %.5f..%.5f u: %llu\n", double(1 << i) / 1024 - 1.0 / 1024, double(2 << i) / 1024 - 1.0 / 1024, (unsigned long long)s.gapHist[i]);
	std::printf("  verts outside their tile's xz box (1e-3): %llu; tiles with vertical span > 512 u: %llu, > 1024 u: %llu; max span %.1f u\n", (unsigned long long)s.localOutside, (unsigned long long)s.yspanOver512, (unsigned long long)s.yspanOver1024, s.maxYSpan);

	// proposed compact layout: u16 x,z at 1/64 u in the tile (14 bits over 256 u), u16 y at 1/64 u from the tile's min (1024 u span), polys as
	// [flags/area u8][count u8][verts u16 x n][neis u16 x n], real-relief detail only (6 B mesh + 12 B... as x,z,y u16 = 6 B vert + 4 B tri), links 8 B x used,
	// no BV tree (a linear scan over ~16 polys), a 32 B tile header, the tile table dense over the 1152 x 1152 grid, 8 B a pointer.
	const double meanVc = sumVc / P;
	const std::uint64_t cHeader = 32 * s.tiles, cVerts = 6 * s.verts, cPolys = static_cast<std::uint64_t>(P * (2 + 4 * meanVc)),
		cLinks = 8 * s.usedLinks + 8 * (s.portalEdges / 2), cDetail = s.dmOther * 2 /* index+count */ + s.dmOtherVerts * 6 + (s.detailTris * s.dmOther / std::max<std::uint64_t>(s.detailMeshes, 1)) * 4,
		cTable = 8ull * 1152 * 1152;
	const std::uint64_t cAll = cHeader + cVerts + cPolys + cLinks + cDetail + cTable;
	std::puts("\nPROPOSED COMPACT LAYOUT (estimate)");
	std::printf("  headers %.1f MB, verts %.1f MB, polys %.1f MB, links %.1f MB, detail (relief only) %.1f MB, tile table %.1f MB\n", mb(cHeader), mb(cVerts), mb(cPolys), mb(cLinks), mb(cDetail), mb(cTable));
	std::printf("  total %.1f MB (%.1f B/poly) against %.1f MB now + %.1f MB table = %.1f %%\n", mb(cAll), double(cAll) / P, mb(s.blobBytes), mb((1ull << 21) * sizeof(dtMeshTile)), 100.0 * cAll / (s.blobBytes + (1ull << 21) * sizeof(dtMeshTile)));

	if (argc > 2 && std::strlen(argv[2]))
	{
		std::ifstream in(argv[2], std::ios::binary);
		std::vector<char> idx(12 + 4096 * 16);
		in.read(idx.data(), static_cast<std::streamsize>(idx.size()));
		std::uint64_t packBytes = 0, zones = 0, meshes = 0, interiors = 0, faces = 0, verts = 0, edges = 0, wFaces = 0, wVerts = 0, iFaces = 0, iVerts = 0, edgeCorners = 0;
		std::uint64_t fvc[8] = {};
		for (int z = 0; z < 64; ++z)
			for (int x = 0; x < 64; ++x)
			{
				const std::uint64_t size = rd<std::uint64_t>(reinterpret_cast<const unsigned char*>(&idx[12 + (z * 64 + x) * 16 + 8]));
				if (!size) continue;
				packBytes += size; ++zones;
				for (const knav::native::Mesh& m : knav::native::loadRefPackZone(argv[2], x, z))
				{
					++meshes; faces += m.faces.size(); verts += m.vertices.size(); edges += m.edges.size();
					(m.interior() ? iFaces : wFaces) += m.faces.size(); (m.interior() ? iVerts : wVerts) += m.vertices.size(); interiors += m.interior();
					for (const knav::native::Face& f : m.faces) { ++fvc[std::min<int>(f.numEdges, 7)]; edgeCorners += f.numEdges; }
				}
			}
		std::puts("\nORIGINAL'S HARVESTED MESH (KNRP pack)");
		std::printf("  %llu zones, %llu meshes (%llu interiors), pack %.1f MB\n  faces %llu (world %llu, interior %llu), verts %llu (world %llu, interior %llu), half-edges %llu\n",
			(unsigned long long)zones, (unsigned long long)meshes, (unsigned long long)interiors, mb(packBytes), (unsigned long long)faces, (unsigned long long)wFaces, (unsigned long long)iFaces,
			(unsigned long long)verts, (unsigned long long)wVerts, (unsigned long long)iVerts, (unsigned long long)edges);
		std::printf("  KNM1 bytes: %.1f B/face, %.1f B/vert; mean edges per face %.2f; faces vs ours %.3f, verts vs ours %.3f, bytes vs ours (blob) %.3f\n", double(packBytes) / faces, double(packBytes) / verts, double(edgeCorners) / faces,
			double(faces) / P, double(verts) / s.verts, double(packBytes) / s.blobBytes);
		for (int i = 0; i < 8; ++i) if (fvc[i]) std::printf("    faces with %d edges: %llu\n", i, (unsigned long long)fvc[i]);
	}
	return 0;
}

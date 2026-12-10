#include "world/madewalldraw.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>

#include "app/userdirs.hpp"
#include "assets/ogremesh.hpp"
#include "kwall/madewall.hpp"
#include "kworld/made_wall.hpp"
#include "kworld/zones.hpp"

#ifndef KCLIENT_KWALL_HASH
#define KCLIENT_KWALL_HASH "unknown"
#endif

namespace madewall {

namespace {

constexpr uint32_t kFormat = 1;	// the cache file layout; part of the key

uint64_t fnv(uint64_t h, const void* data, size_t n)
{
	const uint8_t* p = static_cast<const uint8_t*>(data);
	for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; }
	return h;
}

int64_t packCell(int gx, int gz) { return ((int64_t)(gx + 100000) << 32) | (uint32_t)(gz + 100000); }

uint64_t blockKey(const std::string& record, double x, double z)
{
	const int64_t ix = (int64_t)std::llround(x), iz = (int64_t)std::llround(z);
	uint64_t h = fnv(14695981039346656037ull, record.data(), record.size());
	h = fnv(h, &ix, sizeof ix);
	return fnv(h, &iz, sizeof iz);
}

double nowMs() { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(); }

}

bool disabled()
{
#ifdef KCLIENT_DEV_TOOLS
	static const bool v = std::getenv("KCLIENT_NO_MADE_WALL") != nullptr;
	return v;
#else
	return false;
#endif
}

std::string Store::cacheDir() { return plat::userCacheDir() + "/kclient/madewall"; }
std::string Store::pathOf(size_t site, size_t tile, size_t group) { return "madewall:" + std::to_string(site) + ":" + std::to_string(tile) + ":" + std::to_string(group); }

std::string Store::texKey(const std::string& file)
{
	std::string n = file;
	for (char& c : n) { c = c == '\\' ? '/' : (char)std::tolower((unsigned char)c); }
	const size_t slash = n.find_last_of('/');
	return slash == std::string::npos ? n : n.substr(slash + 1);
}

bool Store::parse(const std::string& path, size_t& site, size_t& tile, size_t& group)
{
	if (path.compare(0, 9, "madewall:") != 0) { return false; }
	const size_t colon = path.find(':', 9);
	if (colon == std::string::npos) { return false; }
	site = (size_t)std::strtoull(path.c_str() + 9, nullptr, 10);
	tile = (size_t)std::strtoull(path.c_str() + colon + 1, nullptr, 10);
	const size_t colon2 = path.find(':', colon + 1);
	group = colon2 == std::string::npos ? 0 : (size_t)std::strtoull(path.c_str() + colon2 + 1, nullptr, 10);
	return true;
}

Store::Store(const kdata::GameData& gd, const std::vector<kworld::PlacedInstance>& placed, const std::string& dataDir, unsigned threads)
{
	const double t0 = nowMs();
	walls_ = std::make_unique<kworld::MadeWalls>(gd, placed, dataDir);
	std::filesystem::path data{ dataDir };
	if (data.filename().empty()) { data = data.parent_path(); }
	root_ = data.parent_path().string();
	const size_t n = walls_->sites().size();
	std::vector<size_t> all(n);
	for (size_t i = 0; i < n; i++) { all[i] = i; }
	walls_->prepare(all, threads);
	tiles_.resize(n);
	mounts_.resize(n);
	groups_.resize(n);
	turretsMoved_.assign(n, 0);
	tileAt_.resize(n);
	for (size_t i = 0; i < n; i++) { siteLock_.push_back(std::make_unique<std::mutex>()); }
	for (size_t i = 0; i < n; i++)
	{
		const std::shared_ptr<const kworld::MadeWall> made = walls_->wall(i);
		if (!made) { wallsFailed++; continue; }
		wallsMade++;
		const kwall::Wall& w = made->wall;
		for (const kwall::Wall::Replaced& r : w.replaced) { replaced_[blockKey(r.record, r.at[0], r.at[2])].push_back({ r.at[0], r.at[2], (double)i }); blocksReplaced++; }
		std::vector<std::pair<int, int>> cells;
		const auto note = [&](const std::array<double, 3>& p) { cells.emplace_back((int)std::floor(p[0] / kTile), (int)std::floor(p[2] / kTile)); };
		for (const kwall::Wall::Station& s : w.stations) { note(s.inner); note(s.outer); }
		for (const kwall::Wall::Patch& p : w.patches) { for (const auto& q : p.at) { note(q); } }
		for (const auto& box : w.boxes) { for (const auto& q : box) { note(q); } }
		std::sort(cells.begin(), cells.end());
		cells.erase(std::unique(cells.begin(), cells.end()), cells.end());
		const double oy = walls_->sites()[i].origin[1];
		for (const kwall::Wall::Mount& m : w.mounts)
		{
			Mount k;
			k.kind = m.kind; k.yaw = m.yaw; k.fromGame = m.fromGame;
			k.at = m.at; k.was = m.was;	// MadeWalls gives mounts, strip and boxes in world coordinates (made_wall.cpp); only the art is site-local
			if (k.kind == "turret" && k.fromGame)
			{
				turretCells_[packCell((int)std::floor(k.was[0]), (int)std::floor(k.was[2]))].push_back(turretRefs_.size());
				turretRefs_.push_back({ i, mounts_[i].size() });
			}
			mounts_[i].push_back(std::move(k));
		}
#ifdef KCLIENT_DEV_TOOLS
		if (std::getenv("KCLIENT_MADE_WALL_LOG")) { std::fprintf(stderr, "made-wall: site %zu %s origin %.0f %.0f %.0f box %.0f %.0f %.0f - %.0f %.0f %.0f, %zu replaced, %zu tiles, deck %.0f %.0f %.0f / %.0f %.0f %.0f\n", i, walls_->sites()[i].name.c_str(), walls_->sites()[i].origin[0], walls_->sites()[i].origin[1], walls_->sites()[i].origin[2], made->min[0], made->min[1], made->min[2], made->max[0], made->max[1], made->max[2], w.replaced.size(), cells.size(), (w.stations[0].inner[0] + w.stations[0].outer[0]) / 2, (w.stations[0].inner[1] + w.stations[0].outer[1]) / 2, (w.stations[0].inner[2] + w.stations[0].outer[2]) / 2, (w.stations[w.stations.size() / 2].inner[0] + w.stations[w.stations.size() / 2].outer[0]) / 2, (w.stations[w.stations.size() / 2].inner[1] + w.stations[w.stations.size() / 2].outer[1]) / 2, (w.stations[w.stations.size() / 2].inner[2] + w.stations[w.stations.size() / 2].outer[2]) / 2); }
#endif
		for (const auto& [gx, gz] : cells)
		{
			Tile t;
			t.gx = gx; t.gz = gz;
			t.centre = { (gx + 0.5) * kTile, oy, (gz + 0.5) * kTile };
			tileAt_[i][packCell(gx, gz)] = (uint32_t)tiles_[i].size();
			tiles_[i].push_back(t);
		}
	}
	prepareMs = nowMs() - t0;
}

Store::~Store() = default;

int Store::replaced(const kworld::PlacedInstance& p) const
{
	if (replaced_.empty()) { return -1; }
	const int64_t ix = (int64_t)std::llround(p.x), iz = (int64_t)std::llround(p.z);
	for (int dx = -1; dx <= 1; dx++)
	{
		for (int dz = -1; dz <= 1; dz++)
		{
			const auto it = replaced_.find(blockKey(p.buildingID, (double)(ix + dx), (double)(iz + dz)));
			if (it == replaced_.end()) { continue; }
			for (const std::array<double, 3>& at : it->second)	// AreaGeometry::replacedByMadeWall's test: the record and the position within 0.5 u
			{
				if (std::fabs(at[0] - p.x) < 0.5 && std::fabs(at[1] - p.z) < 0.5) { return (int)at[2]; }
			}
		}
	}
	return -1;
}

void Store::noteReplaced(size_t site, const std::vector<BuildingPartDef>& parts, const std::vector<uint32_t>& chosen)
{
	for (const uint32_t id : chosen)
	{
		const BuildingPartDef& d = parts[id];
		if (d.kind != 0) { continue; }
		if (!d.texture.empty())
		{
			const std::string key = texKey(d.texture);
			if (std::none_of(groups_[site].begin(), groups_[site].end(), [&](const Group& g) { return g.texture == key; })) { groups_[site].push_back({ key, d }); }
		}
	}
}

const Store::Mount* Store::turretAt(double x, double z) const
{
	if (turretRefs_.empty()) { return nullptr; }
	const int gx = (int)std::floor(x), gz = (int)std::floor(z);
	for (int dx = -1; dx <= 1; dx++)
	{
		for (int dz = -1; dz <= 1; dz++)
		{
			const auto it = turretCells_.find(packCell(gx + dx, gz + dz));
			if (it == turretCells_.end()) { continue; }
			for (const size_t r : it->second)
			{
				const Mount& m = mounts_[turretRefs_[r].first][turretRefs_[r].second];
				if (std::hypot(m.was[0] - x, m.was[2] - z) < 1.0) { turretsMoved_[turretRefs_[r].first]++; return &m; }
			}
		}
	}
	return nullptr;
}

size_t Store::siteCount() const { return tiles_.size(); }
const std::string& Store::siteName(size_t site) const { return walls_->sites()[site].name; }
const std::array<double, 3>& Store::origin(size_t site) const { return walls_->sites()[site].origin; }
const std::vector<Tile>& Store::tiles(size_t site) const { return tiles_[site]; }

std::string Store::report() const
{
	char b[256];
	std::snprintf(b, sizeof b, "made walls: %zu sites, %zu drawn, %zu failed (their blocks stay), %zu placed blocks replaced, made in %.0f ms", tiles_.size(), wallsMade, wallsFailed, blocksReplaced, prepareMs);
	return b;
}

uint64_t Store::keyOf(size_t site) const
{
	uint64_t h = 14695981039346656037ull;
	const std::string& text = walls_->sites()[site].text;
	h = fnv(h, text.data(), text.size());
	const char* gen = KCLIENT_KWALL_HASH;
	h = fnv(h, gen, std::strlen(gen));
	h = fnv(h, &kFormat, sizeof kFormat);
	return h;
}

std::string Store::cachePath(size_t site) const
{
	char b[32];
	std::snprintf(b, sizeof b, "-%016llx.mwa", (unsigned long long)keyOf(site));
	return cacheDir() + "/" + walls_->sites()[site].name + b;
}

bool Store::readCache(const std::string& file, uint64_t key, kwall::Wall& out)
{
	std::ifstream f(file, std::ios::binary);
	if (!f) { return false; }
	char magic[8];
	uint64_t k = 0;
	uint32_t count = 0;
	f.read(magic, 8);
	f.read(reinterpret_cast<char*>(&k), 8);
	f.read(reinterpret_cast<char*>(&count), 4);
	if (!f || std::memcmp(magic, "KMWART01", 8) != 0 || k != key || count > 64) { return false; }
	for (uint32_t i = 0; i < count; i++)
	{
		kwall::Wall::Art a;
		uint32_t tl = 0;
		uint64_t nv = 0, ni = 0;
		f.read(reinterpret_cast<char*>(&tl), 4);
		if (!f || tl > 4096) { return false; }
		a.texture.resize(tl);
		f.read(a.texture.data(), tl);
		f.read(reinterpret_cast<char*>(&nv), 8);
		f.read(reinterpret_cast<char*>(&ni), 8);
		if (!f || nv > (1ull << 31) || ni > (1ull << 31)) { return false; }
		a.vtx.resize(nv);
		a.idx.resize(ni);
		f.read(reinterpret_cast<char*>(a.vtx.data()), (std::streamsize)(nv * 4));
		f.read(reinterpret_cast<char*>(a.idx.data()), (std::streamsize)(ni * 4));
		if (!f) { return false; }
		out.art.push_back(std::move(a));
	}
	char end[4];
	f.read(end, 4);	// the END marker: a partial file never carries it (the writer renames a finished temp file, this is the second guard)
	if (!f || std::memcmp(end, "END.", 4) != 0) { out.art.clear(); return false; }
	return true;
}

void Store::writeCache(size_t site, const std::string& file, uint64_t key, const kwall::Wall& w)
{
	std::error_code ec;
	const std::filesystem::path path{ file };
	std::filesystem::create_directories(path.parent_path(), ec);
	const std::string prefix = walls_->sites()[site].name + "-";
	for (const auto& e : std::filesystem::directory_iterator(path.parent_path(), ec))	// the wall's older keys (a kwall or site change) go
	{
		const std::string n = e.path().filename().string();
		if (n.compare(0, prefix.size(), prefix) == 0 && e.path() != path && n.size() > 4 && n.compare(n.size() - 4, 4, ".mwa") == 0) { std::filesystem::remove(e.path(), ec); }
	}
	const std::string tmp = file + ".tmp" + std::to_string((unsigned long long)(uintptr_t)this ^ (unsigned long long)site);
	{
		std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
		f.write("KMWART01", 8);
		f.write(reinterpret_cast<const char*>(&key), 8);
		const uint32_t count = (uint32_t)w.art.size();
		f.write(reinterpret_cast<const char*>(&count), 4);
		for (const kwall::Wall::Art& a : w.art)
		{
			const uint32_t tl = (uint32_t)a.texture.size();
			const uint64_t nv = a.vtx.size(), ni = a.idx.size();
			f.write(reinterpret_cast<const char*>(&tl), 4);
			f.write(a.texture.data(), tl);
			f.write(reinterpret_cast<const char*>(&nv), 8);
			f.write(reinterpret_cast<const char*>(&ni), 8);
			f.write(reinterpret_cast<const char*>(a.vtx.data()), (std::streamsize)(nv * 4));
			f.write(reinterpret_cast<const char*>(a.idx.data()), (std::streamsize)(ni * 4));
		}
		f.write("END.", 4);
		if (!f) { std::filesystem::remove(tmp, ec); return; }
	}
	std::filesystem::rename(tmp, path, ec);
	if (!ec) { stats.cacheBytesWritten += std::filesystem::file_size(path, ec); }
}

std::shared_ptr<const kwall::Wall> Store::art(size_t site)
{
	if (site >= tiles_.size()) { return nullptr; }
	const auto find = [&]() -> std::shared_ptr<const kwall::Wall>
	{
		const std::lock_guard<std::mutex> lock(lruLock_);
		for (auto it = lru_.begin(); it != lru_.end(); ++it)
		{
			if (it->first != site) { continue; }
			lru_.splice(lru_.begin(), lru_, it);
			return lru_.front().second;
		}
		return nullptr;
	};
	if (auto hit = find()) { return hit; }
	const std::lock_guard<std::mutex> one(*siteLock_[site]);	// one thread makes a wall; the others wait for it, then read the LRU
	if (auto hit = find()) { return hit; }
	auto made = std::make_shared<kwall::Wall>();
	const uint64_t key = keyOf(site);
	const std::string file = cachePath(site);
	const double t0 = nowMs();
	const bool hit = readCache(file, key, *made);
	if (hit)
	{
		stats.cacheHits++;
		stats.loadUs += (uint64_t)((nowMs() - t0) * 1000);
		std::error_code ec;
		stats.cacheBytesRead += std::filesystem::file_size(file, ec);
	}
	else
	{
		const kworld::WallSite& s = walls_->sites()[site];
		std::string err;
		if (!kwall::generate(s.text, s.name, root_, true, *made, err))
		{
			std::fprintf(stderr, "made wall %s: art: %s; its placed blocks were left out\n", s.name.c_str(), err.c_str());
			return nullptr;
		}
		const double t1 = nowMs();
		stats.generated++;
		stats.generateUs += (uint64_t)((t1 - t0) * 1000);
		*made = [&] { kwall::Wall keep; keep.art = std::move(made->art); return keep; }();	// only the art is kept
		writeCache(site, file, key, *made);
	}
#ifdef KCLIENT_DEV_TOOLS
	if (std::getenv("KCLIENT_MADE_WALL_LOG"))
	{
		size_t tris = 0;
		for (const kwall::Wall::Art& a : made->art) { tris += a.idx.size() / 3; }
		std::fprintf(stderr, "made-wall: art %s %zu triangles, %s in %.0f ms\n", walls_->sites()[site].name.c_str(), tris, hit ? "read from the cache" : "generated", nowMs() - t0);
	}
#endif
	{
		const std::lock_guard<std::mutex> lock(lruLock_);
		lru_.emplace_front(site, made);
		while (lru_.size() > 3) { lru_.pop_back(); }
	}
	return made;
}

size_t Store::triangles(size_t site)
{
	const auto w = art(site);
	size_t n = 0;
	if (w) { for (const kwall::Wall::Art& a : w->art) { n += a.idx.size() / 3; } }
	return n;
}

size_t Store::tileOf(size_t site, double wx, double wz) const
{
	const auto& at = tileAt_[site];
	const auto it = at.find(packCell((int)std::floor(wx / kTile), (int)std::floor(wz / kTile)));
	if (it != at.end()) { return it->second; }
	size_t best = 0;
	double bd = 1e300;
	const std::vector<Tile>& t = tiles_[site];
	for (size_t k = 0; k < t.size(); k++)
	{
		const double d = (t[k].centre[0] - wx) * (t[k].centre[0] - wx) + (t[k].centre[2] - wz) * (t[k].centre[2] - wz);
		if (d < bd) { bd = d; best = k; }
	}
	return best;
}

bool Store::decode(size_t site, size_t tile, size_t group, ogre::Mesh& out)
{
	if (site >= tiles_.size() || tile >= tiles_[site].size()) { return false; }
	const auto w = art(site);
	if (!w) { return false; }
	const double t0 = nowMs();
	const std::array<double, 3>& o = walls_->sites()[site].origin;
	const Tile& t = tiles_[site][tile];
	const float dx = (float)(o[0] - t.centre[0]), dy = (float)(o[1] - t.centre[1]), dz = (float)(o[2] - t.centre[2]);
	const std::vector<Group>& groups = groups_[site];
	for (const kwall::Wall::Art& a : w->art)
	{
		const std::string key = texKey(a.texture);
		size_t artGroup = groups.size();	// the art's group: the block part that used its texture, else the default one past them
		for (size_t k = 0; k < groups.size(); k++) { if (groups[k].texture == key) { artGroup = k; break; } }
		if (artGroup != group) { continue; }
		std::vector<int32_t> remap(a.vtx.size() / 8, -1);
		ogre::Submesh sm;
		sm.material = a.texture;
		sm.shared = false;
		ogre::Geometry& g = sm.geometry;
		for (size_t i = 0; i + 2 < a.idx.size(); i += 3)
		{
			const float* p0 = &a.vtx[(size_t)a.idx[i] * 8], *p1 = &a.vtx[(size_t)a.idx[i + 1] * 8], *p2 = &a.vtx[(size_t)a.idx[i + 2] * 8];
			const double cx = ((double)p0[0] + p1[0] + p2[0]) / 3 + o[0], cz = ((double)p0[2] + p1[2] + p2[2]) / 3 + o[2];
			if (tileOf(site, cx, cz) != tile) { continue; }
			for (int k = 0; k < 3; k++)
			{
				const uint32_t v = a.idx[i + (size_t)k];
				if (remap[v] < 0)
				{
					const float* p = &a.vtx[(size_t)v * 8];
					remap[v] = (int32_t)g.count++;
					g.pos.insert(g.pos.end(), { p[0] + dx, p[1] + dy, p[2] + dz });
					g.normal.insert(g.normal.end(), { p[3], p[4], p[5] });
					g.uv.insert(g.uv.end(), { p[6], p[7] });
				}
				sm.indices.push_back((uint32_t)remap[v]);
			}
		}
		if (!sm.indices.empty()) { out.submeshes.push_back(std::move(sm)); }
	}
	stats.decodes++;
	stats.decodeUs += (uint64_t)((nowMs() - t0) * 1000);
	return !out.submeshes.empty();
}

}
